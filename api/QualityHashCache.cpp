// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "QualityHashCache.h"

#include "ApiActions.h"
#include "ApiCommon.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>

#include <algorithm>

namespace {
constexpr int kMaxEntries = 5000;
constexpr int kSaveDelayMs = 1500;
}

QualityHashCache::QualityHashCache(QObject *parent)
    : QObject(parent)
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(kSaveDelayMs);
    connect(&m_saveTimer, &QTimer::timeout, this, &QualityHashCache::save);
    load();
}

QualityHashCache::~QualityHashCache()
{
    if (m_dirty)
        save();
}

QString QualityHashCache::cachePath()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
                        + "/BroNekoX";
    QDir().mkpath(dir);
    return dir + "/QueMusicQuality.json";
}

void QualityHashCache::load()
{
    QFile file(cachePath());
    if (!file.open(QIODevice::ReadOnly))
        return;

    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    const auto loadSection = [this](const QJsonObject &section, bool hq) {
        for (auto it = section.constBegin(); it != section.constEnd(); ++it) {
            const QString base = it.key();
            const QString alt = it.value().toString();
            if (base.isEmpty() || alt.isEmpty() || alt == base) continue;
            Alternates &alternates = m_alternates[base];
            (hq ? alternates.hq : alternates.sq) = alt;
            alternates.lastSeen = ++m_lastSeen;
        }
    };
    loadSection(root.value("hq").toObject(), true);
    loadSection(root.value("sq").toObject(), false);
    for (const QJsonValue &value : root.value("order").toArray()) {
        const auto it = m_alternates.find(value.toString());
        if (it != m_alternates.end())
            it->lastSeen = ++m_lastSeen;
    }
    pruneIfNeeded();
    rebuildReverseIndex();
}

void QualityHashCache::remember(const QVariantList &items)
{
    bool changed = false;
    for (const QVariant &value : items) {
        const QVariantMap item = value.toMap();
        const QString base = item.value(ApiCommon::kHash).toString();
        if (base.isEmpty()) continue;

        const QString hq = item.value(ApiCommon::kHashHq).toString();
        const QString sq = item.value(ApiCommon::kHashSq).toString();
        Alternates alternates = m_alternates.value(base);
        if (!hq.isEmpty() && hq != base)
            alternates.hq = hq;
        if (!sq.isEmpty() && sq != base)
            alternates.sq = sq;
        if (alternates.hq.isEmpty() && alternates.sq.isEmpty())
            continue;
        alternates.lastSeen = ++m_lastSeen;
        m_alternates.insert(base, alternates);
        changed = true;
    }

    if (changed) {
        pruneIfNeeded();
        rebuildReverseIndex();
        scheduleSave();
    }
}

QString QualityHashCache::resolve(const QString &hash, int quality) const
{
    const QString base = m_baseOf.value(hash, hash);
    const Alternates alternates = m_alternates.value(base);
    if (quality >= 2 && !alternates.sq.isEmpty())
        return alternates.sq;
    if (quality == 1 && !alternates.hq.isEmpty())
        return alternates.hq;
    return base;
}

QString QualityHashCache::baseOf(const QString &hash, int source) const
{
    return source == ApiSource::Kugou ? m_baseOf.value(hash, hash) : hash;
}

QStringList QualityHashCache::oldestFirst() const
{
    auto keys = m_alternates.keys();
    std::sort(keys.begin(), keys.end(), [this](const QString &lhs, const QString &rhs) {
        return m_alternates.constFind(lhs)->lastSeen < m_alternates.constFind(rhs)->lastSeen;
    });
    return keys;
}

void QualityHashCache::pruneIfNeeded()
{
    const auto excess = m_alternates.size() - kMaxEntries;
    if (excess <= 0)
        return;
    const auto keys = oldestFirst();
    for (qsizetype i = 0; i < excess; ++i)
        m_alternates.remove(keys.at(i));
}

void QualityHashCache::rebuildReverseIndex()
{
    m_baseOf.clear();
    m_baseOf.reserve(m_alternates.size() * 2);
    for (auto it = m_alternates.constBegin(); it != m_alternates.constEnd(); ++it) {
        if (!it.value().hq.isEmpty())
            m_baseOf.insert(it.value().hq, it.key());
        if (!it.value().sq.isEmpty())
            m_baseOf.insert(it.value().sq, it.key());
    }
}

void QualityHashCache::scheduleSave()
{
    m_dirty = true;
    m_saveTimer.start();
}

void QualityHashCache::save()
{
    QJsonObject hq;
    QJsonObject sq;
    for (auto it = m_alternates.constBegin(); it != m_alternates.constEnd(); ++it) {
        if (!it.value().hq.isEmpty())
            hq.insert(it.key(), it.value().hq);
        if (!it.value().sq.isEmpty())
            sq.insert(it.key(), it.value().sq);
    }

    QJsonObject root;
    root.insert("hq", hq);
    root.insert("sq", sq);
    root.insert("order", QJsonArray::fromStringList(oldestFirst()));

    QSaveFile file(cachePath());
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    if (file.commit())
        m_dirty = false;
}
