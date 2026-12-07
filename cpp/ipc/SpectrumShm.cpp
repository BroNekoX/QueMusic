// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "SpectrumShm.h"

#include <QDebug>
#include <algorithm>
#include <cstring>
#include <new>

SpectrumShm::~SpectrumShm()
{
    detach();
}

bool SpectrumShm::create(const QString &key)
{
    destroy();

    if (key.isEmpty()) {
        qWarning() << "[SpectrumShm] Empty shared memory key";
        return false;
    }

    m_shm.setKey(key);
    const qsizetype bytes = static_cast<qsizetype>(sizeof(Layout));

    bool created = m_shm.create(bytes, QSharedMemory::ReadWrite);
    if (!created && m_shm.error() == QSharedMemory::AlreadyExists) {
        // Unix 进程异常退出会残留 shm 段：attach + detach 触发内核回收后重试创建
        if (m_shm.attach(QSharedMemory::ReadWrite))
            m_shm.detach();
        created = m_shm.create(bytes, QSharedMemory::ReadWrite);
    }

    bool reusedExisting = false;
    if (!created && m_shm.error() == QSharedMemory::AlreadyExists) {
        // 仍有旧消费端挂着时，复用该段并重置音频头
        if (m_shm.attach(QSharedMemory::ReadWrite) && m_shm.size() >= bytes)
            reusedExisting = true;
    }

    if (!created && !reusedExisting) {
        qWarning() << "[SpectrumShm] Failed to create shared memory" << key << ":" << m_shm.errorString();
        if (m_shm.isAttached())
            m_shm.detach();
        return false;
    }

    void *raw = m_shm.data();
    if (!raw || m_shm.size() < bytes) {
        qWarning() << "[SpectrumShm] Invalid shared memory mapping for" << key;
        m_shm.detach();
        return false;
    }

    if (created) {
        std::memset(raw, 0, sizeof(Layout));
        auto *layout = new (raw) Layout();
        layout->magic = kMagic;
        layout->version = kVersion;
        layout->subscribers.store(0u, std::memory_order_relaxed);
        layout->sampleRate.store(48000u, std::memory_order_relaxed);
        layout->writePos.store(0u, std::memory_order_release);
        m_layout = layout;
    } else {
        auto *layout = static_cast<Layout *>(raw);
        if (layout->magic != kMagic || layout->version != kVersion) {
            std::memset(raw, 0, sizeof(Layout));
            layout = new (raw) Layout();
            layout->magic = kMagic;
            layout->version = kVersion;
            layout->subscribers.store(0u, std::memory_order_relaxed);
        }
        layout->sampleRate.store(48000u, std::memory_order_relaxed);
        layout->writePos.store(0u, std::memory_order_release);
        m_layout = layout;
    }

    m_isCreator = true;
    return true;
}

void SpectrumShm::destroy()
{
    detach();
}

void SpectrumShm::resetSubscribers()
{
    if (m_layout)
        m_layout->subscribers.store(0u, std::memory_order_release);
}

bool SpectrumShm::hasSubscribers() const
{
    return m_layout != nullptr
        && m_layout->subscribers.load(std::memory_order_acquire) > 0u;
}

void SpectrumShm::writeMono(const float *mono, int frames, int sampleRate)
{
    if (!m_layout || !mono || frames <= 0)
        return;

    if (frames > kCapacity) {
        mono += (frames - kCapacity);
        frames = kCapacity;
    }

    const uint64_t pos = m_layout->writePos.load(std::memory_order_relaxed);
    const uint32_t start = static_cast<uint32_t>(pos & kMask);
    const uint32_t n = static_cast<uint32_t>(frames);
    const uint32_t first = std::min<uint32_t>(n, static_cast<uint32_t>(kCapacity) - start);

    std::memcpy(m_layout->samples + start, mono, static_cast<size_t>(first) * sizeof(float));
    if (n > first)
        std::memcpy(m_layout->samples, mono + first, static_cast<size_t>(n - first) * sizeof(float));

    if (sampleRate > 0)
        m_layout->sampleRate.store(static_cast<uint32_t>(sampleRate), std::memory_order_relaxed);

    m_layout->writePos.store(pos + static_cast<uint64_t>(n), std::memory_order_release);
}

bool SpectrumShm::attach(const QString &key)
{
    detach();

    if (key.isEmpty()) {
        qWarning() << "[SpectrumShm] Empty shared memory key";
        return false;
    }

    m_shm.setKey(key);
    // 消费端需要原子修改 subscribers 计数，故以 ReadWrite 挂载
    if (!m_shm.attach(QSharedMemory::ReadWrite))
        return false;

    const qsizetype bytes = static_cast<qsizetype>(sizeof(Layout));
    if (m_shm.size() < bytes || !m_shm.data()) {
        qWarning() << "[SpectrumShm] Attached shared memory has unexpected size:" << m_shm.size();
        m_shm.detach();
        return false;
    }

    auto *layout = static_cast<Layout *>(m_shm.data());
    if (layout->magic != kMagic || layout->version != kVersion) {
        qWarning() << "[SpectrumShm] Shared memory header mismatch";
        m_shm.detach();
        return false;
    }

    m_layout = layout;
    m_isCreator = false;
    return true;
}

void SpectrumShm::detach()
{
    setSubscribed(false);
    m_layout = nullptr;
    m_isCreator = false;
    if (m_shm.isAttached())
        m_shm.detach();
}

void SpectrumShm::setSubscribed(bool on)
{
    if (!m_layout || m_subscribed == on)
        return;

    if (on) {
        m_layout->subscribers.fetch_add(1u, std::memory_order_acq_rel);
        m_subscribed = true;
    } else {
        // 防下溢：即使 Daemon 调用过 resetSubscribers() 也不会把 uint32 减成极大值
        uint32_t cur = m_layout->subscribers.load(std::memory_order_acquire);
        while (cur > 0u
               && !m_layout->subscribers.compare_exchange_weak(
                   cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
        m_subscribed = false;
    }
}

int SpectrumShm::readLatest(float *dst, int count, int *outSampleRate) const
{
    if (!m_layout || !dst || count <= 0)
        return 0;

    const int want = std::min(count, kCapacity);

    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint64_t pos1 = m_layout->writePos.load(std::memory_order_acquire);
        if (pos1 == 0u)
            return 0;

        const uint64_t avail = std::min<uint64_t>(pos1, static_cast<uint64_t>(want));
        const uint64_t readStart = pos1 - avail;
        const uint32_t startIdx = static_cast<uint32_t>(readStart & kMask);
        const uint32_t n = static_cast<uint32_t>(avail);
        const uint32_t first = std::min<uint32_t>(n, static_cast<uint32_t>(kCapacity) - startIdx);

        std::memcpy(dst, m_layout->samples + startIdx, static_cast<size_t>(first) * sizeof(float));
        if (n > first)
            std::memcpy(dst + first, m_layout->samples, static_cast<size_t>(n - first) * sizeof(float));

        const uint32_t sr = m_layout->sampleRate.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t pos2 = m_layout->writePos.load(std::memory_order_acquire);

        // 校验写指针在拷贝期间没有追圈覆盖 [readStart, pos1)
        if (pos2 >= pos1 && (pos2 - readStart) <= static_cast<uint64_t>(kCapacity)) {
            if (outSampleRate)
                *outSampleRate = static_cast<int>(sr);
            return static_cast<int>(n);
        }
    }

    return 0;
}

uint64_t SpectrumShm::writePosition() const
{
    return m_layout ? m_layout->writePos.load(std::memory_order_acquire) : 0u;
}
