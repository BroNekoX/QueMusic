// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "PlaybackHistory.h"

#include "AppSettings.h"
#include "daemon/ProcessMode.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "proxy/QueueModelRemote.h"

#include <QCborArray>
#include <QCborValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace {
const auto kHistoryStateFile = QStringLiteral("playback-history.json");
}

PlaybackHistory::PlaybackHistory(QObject *parent)
    : QAbstractListModel(parent)
{
    if (isUiClient())
        m_remote = new PlaybackHistoryRemote(this, this);
}

int PlaybackHistory::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_entries.size());
}

QVariant PlaybackHistory::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const HistoryEntry &entry = m_entries.at(index.row());
    switch (role) {
    case TitleRole:    return entry.title;
    case ArtistRole:   return entry.artist;
    case PathRole:     return entry.path;
    case SourceRole:   return entry.source;
    case CoverRole:    return entry.cover;
    case DurationRole: return entry.duration;
    case TimeRole:     return entry.time;
    default:           return {};
    }
}

QHash<int, QByteArray> PlaybackHistory::roleNames() const
{
    return {
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {PathRole, "path"},
        {SourceRole, "source"},
        {CoverRole, "cover"},
        {DurationRole, "duration"},
        {TimeRole, "time"}
    };
}

QVariantMap PlaybackHistory::get(int index) const
{
    if (index < 0 || index >= m_entries.size())
        return {};
    const HistoryEntry &entry = m_entries.at(index);
    return {
        {QStringLiteral("title"), entry.title},
        {QStringLiteral("artist"), entry.artist},
        {QStringLiteral("path"), entry.path},
        {QStringLiteral("source"), entry.source},
        {QStringLiteral("cover"), entry.cover},
        {QStringLiteral("duration"), entry.duration},
        {QStringLiteral("time"), entry.time}
    };
}

void PlaybackHistory::add(const HistoryEntry &entry)
{
    if (isUiClient())
        return;
    applyRemoteAdd(entry);
}

void PlaybackHistory::remove(int index, int count)
{
    if (index < 0 || count <= 0 || index >= m_entries.size())
        return;
    count = qMin(count, int(m_entries.size()) - index);
    applyRemoteRemove(index, count);
    if (isUiClient()) {
        if (m_remote)
            m_remote->noteOptimisticRemove(index, count);
        IpcClient::instance()->notify(IpcMethod::HistoryRemove, {
            {QStringLiteral("index"), index},
            {QStringLiteral("count"), count}
        });
        return;
    }
    save();
}

void PlaybackHistory::clear()
{
    if (isUiClient()) {
        if (!m_entries.isEmpty()) {
            applyRemoteClear();
            if (m_remote)
                m_remote->noteOptimisticClear();
        }
        IpcClient::instance()->notify(IpcMethod::HistoryClear);
        return;
    }
    if (m_entries.isEmpty())
        return;
    applyRemoteClear();
    save();
}

void PlaybackHistory::load()
{
    if (isUiClient())
        return;

    QJsonDocument document = AppSettings::loadPlaybackState(kHistoryStateFile);
    if (!document.isArray()) {
        const auto legacy = AppSettings::value(QStringLiteral("Options"), QStringLiteral("playHistory"));
        document = QJsonDocument::fromJson(legacy.toString().toUtf8());
    }
    const QJsonArray array = document.array();

    QVector<HistoryEntry> entries;
    entries.reserve(array.size());
    for (const QJsonValue &value : array) {
        const QJsonObject object = value.toObject();
        HistoryEntry entry;
        entry.title = object.value(QStringLiteral("title")).toString();
        entry.artist = object.value(QStringLiteral("artist")).toString();
        entry.path = object.value(QStringLiteral("path")).toString();
        entry.cover = object.value(QStringLiteral("cover")).toString();
        entry.source = object.value(QStringLiteral("source")).toInt(-1);
        entry.duration = object.value(QStringLiteral("duration")).toInt();
        entry.time = qint64(object.value(QStringLiteral("time")).toDouble());
        if (!entry.path.isEmpty())
            entries.append(entry);
    }

    if (entries.size() > m_limit)
        entries.resize(m_limit);
    beginResetModel();
    m_entries = entries;
    endResetModel();
    emit countChanged();
}

void PlaybackHistory::save()
{
    if (isUiClient())
        return;

    QJsonArray array;
    for (const HistoryEntry &entry : std::as_const(m_entries)) {
        array.append(QJsonObject{
            {QStringLiteral("title"), entry.title},
            {QStringLiteral("artist"), entry.artist},
            {QStringLiteral("path"), entry.path},
            {QStringLiteral("source"), entry.source},
            {QStringLiteral("cover"), entry.cover},
            {QStringLiteral("duration"), entry.duration},
            {QStringLiteral("time"), entry.time}
        });
    }
    if (!AppSettings::savePlaybackState(kHistoryStateFile, QJsonDocument(array))) {
        qWarning() << "[playback] 无法保存播放历史";
        return;
    }

    const auto options = QStringLiteral("Options");
    const auto legacyHistory = QStringLiteral("playHistory");
    if (AppSettings::value(options, legacyHistory).isValid()) {
        AppSettings::remove(options, legacyHistory);
        AppSettings::sync();
    }
}

void PlaybackHistory::trim()
{
    if (m_entries.size() <= m_limit)
        return;
    beginRemoveRows(QModelIndex(), m_limit, int(m_entries.size()) - 1);
    m_entries.resize(m_limit);
    endRemoveRows();
    emit countChanged();
}

QCborMap PlaybackHistory::entryToCbor(const HistoryEntry &entry)
{
    return {
        {QStringLiteral("title"), entry.title},
        {QStringLiteral("artist"), entry.artist},
        {QStringLiteral("path"), entry.path},
        {QStringLiteral("cover"), entry.cover},
        {QStringLiteral("source"), entry.source},
        {QStringLiteral("duration"), entry.duration},
        {QStringLiteral("time"), entry.time}
    };
}

HistoryEntry PlaybackHistory::entryFromCbor(const QCborMap &map)
{
    HistoryEntry entry;
    entry.title = map.value(QStringLiteral("title")).toString();
    entry.artist = map.value(QStringLiteral("artist")).toString();
    entry.path = map.value(QStringLiteral("path")).toString();
    entry.cover = map.value(QStringLiteral("cover")).toString();
    entry.source = int(map.value(QStringLiteral("source")).toInteger(-1));
    entry.duration = int(map.value(QStringLiteral("duration")).toInteger(0));
    entry.time = map.value(QStringLiteral("time")).toInteger(0);
    return entry;
}

QCborMap PlaybackHistory::buildSnapshot() const
{
    QCborArray entries;
    for (const HistoryEntry &entry : m_entries)
        entries.append(entryToCbor(entry));
    return {
        {QStringLiteral("entries"), entries},
        {QStringLiteral("limit"), m_limit}
    };
}

void PlaybackHistory::applyRemoteReset(const QVector<HistoryEntry> &entries, int limit)
{
    if (limit >= 20)
        m_limit = limit;
    QVector<HistoryEntry> bounded = entries;
    if (bounded.size() > m_limit)
        bounded.resize(m_limit);
    if (m_entries == bounded)
        return;
    const int previousCount = int(m_entries.size());
    beginResetModel();
    m_entries = std::move(bounded);
    endResetModel();
    if (previousCount != int(m_entries.size()))
        emit countChanged();
}

void PlaybackHistory::applyRemoteAdd(const HistoryEntry &entry)
{
    if (entry.path.isEmpty())
        return;
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries.at(i).path != entry.path || m_entries.at(i).source != entry.source)
            continue;
        if (i == 0) {
            m_entries[0] = entry;
            emit dataChanged(index(0), index(0));
            return;
        }
        beginRemoveRows(QModelIndex(), i, i);
        m_entries.removeAt(i);
        endRemoveRows();
        break;
    }
    beginInsertRows(QModelIndex(), 0, 0);
    m_entries.prepend(entry);
    endInsertRows();
    trim();
    emit countChanged();
}

void PlaybackHistory::applyRemoteRemove(int index, int count)
{
    if (index < 0 || count <= 0 || index >= m_entries.size())
        return;
    count = qMin(count, int(m_entries.size()) - index);
    beginRemoveRows(QModelIndex(), index, index + count - 1);
    m_entries.remove(index, count);
    endRemoveRows();
    emit countChanged();
}

void PlaybackHistory::applyRemoteClear()
{
    if (m_entries.isEmpty())
        return;
    beginResetModel();
    m_entries.clear();
    endResetModel();
    emit countChanged();
}
