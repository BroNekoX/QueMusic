// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 跨进程无锁频谱共享内存环：Daemon 音频线程单生产，UI 进程单消费。
#pragma once

#include "IpcProtocol.h"

#include <QSharedMemory>
#include <QString>
#include <atomic>
#include <cstdint>
#include <type_traits>

class SpectrumShm
{
public:
    static constexpr uint32_t kMagic = 0x514D5350u; // "QMSP"
    static constexpr uint32_t kVersion = 1u;
    static constexpr int kCapacity = 16384;
    static constexpr uint64_t kMask = static_cast<uint64_t>(kCapacity - 1);

    struct alignas(64) Layout
    {
        uint32_t magic;
        uint32_t version;
        std::atomic<uint32_t> subscribers;
        std::atomic<uint32_t> sampleRate;
        std::atomic<uint64_t> writePos;
        float samples[kCapacity];
    };

    static_assert((kCapacity & (kCapacity - 1)) == 0, "SpectrumShm::kCapacity must be a power of 2");
    static_assert(std::is_standard_layout_v<Layout>, "SpectrumShm::Layout must be standard-layout");
    static_assert(std::atomic<uint32_t>::is_always_lock_free, "std::atomic<uint32_t> must be lock-free");
    static_assert(std::atomic<uint64_t>::is_always_lock_free, "std::atomic<uint64_t> must be lock-free");

    SpectrumShm() = default;
    ~SpectrumShm();

    SpectrumShm(const SpectrumShm &) = delete;
    SpectrumShm &operator=(const SpectrumShm &) = delete;

    // Daemon 端（生产方）
    bool create(const QString &key = spectrumShmKey());
    void destroy();
    void resetSubscribers();
    bool hasSubscribers() const;
    // 实时音频线程安全：无锁、无内存分配、release 写 writePos
    void writeMono(const float *mono, int frames, int sampleRate);

    // UI 端（消费方）
    bool attach(const QString &key = spectrumShmKey());
    void detach();
    void setSubscribed(bool on);
    int readLatest(float *dst, int count, int *outSampleRate = nullptr) const;

    bool isAttached() const { return m_layout != nullptr; }
    bool isSubscribed() const { return m_subscribed; }
    uint64_t writePosition() const;
    QString key() const { return m_shm.key(); }

private:
    QSharedMemory m_shm;
    Layout *m_layout = nullptr;
    bool m_isCreator = false;
    bool m_subscribed = false;
};
