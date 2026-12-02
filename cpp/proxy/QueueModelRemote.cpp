// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "proxy/QueueModelRemote.h"

#include "QueueModel.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "playback/PlaybackHistory.h"

#include <QCborArray>
#include <QCborValue>
#include <QVector>

namespace {

constexpr std::size_t kMaxPendingOps = 128;

QVector<QueueTrack> parseTracks(const QCborArray &array)
{
    QVector<QueueTrack> tracks;
    tracks.reserve(array.size());
    for (const QCborValue &value : array) {
        if (value.isMap())
            tracks.append(QueueModel::itemFromCbor(value.toMap()));
    }
    return tracks;
}

QVector<HistoryEntry> parseHistoryEntries(const QCborArray &array)
{
    QVector<HistoryEntry> entries;
    entries.reserve(array.size());
    for (const QCborValue &value : array) {
        if (!value.isMap())
            continue;
        HistoryEntry entry = PlaybackHistory::entryFromCbor(value.toMap());
        if (!entry.path.isEmpty())
            entries.append(entry);
    }
    return entries;
}

} // namespace

QueueModelRemote::QueueModelRemote(QueueModel *model, QObject *parent)
    : QObject(parent)
    , m_model(model)
{
    IpcClient *client = IpcClient::instance();
    connect(client, &IpcClient::connected, this, &QueueModelRemote::onConnected);
    connect(client, &IpcClient::eventReceived, this, &QueueModelRemote::onEventReceived);
}

void QueueModelRemote::noteOptimisticAppend(const QString &path)
{
    PendingOp op;
    op.type = PendingOp::Append;
    op.path1 = path;
    pushPendingOp(std::move(op));
}

void QueueModelRemote::noteOptimisticAppendBatch(int count, const QString &firstPath,
                                                 const QString &lastPath)
{
    PendingOp op;
    op.type = PendingOp::AppendBatch;
    op.arg1 = count;
    op.path1 = firstPath;
    op.path2 = lastPath;
    pushPendingOp(std::move(op));
}

void QueueModelRemote::noteOptimisticInsert(int index, const QString &path)
{
    PendingOp op;
    op.type = PendingOp::Insert;
    op.arg1 = index;
    op.path1 = path;
    pushPendingOp(std::move(op));
}

void QueueModelRemote::noteOptimisticMove(int from, int to)
{
    PendingOp op;
    op.type = PendingOp::Move;
    op.arg1 = from;
    op.arg2 = to;
    pushPendingOp(std::move(op));
}

void QueueModelRemote::noteOptimisticRemove(int index, int count)
{
    PendingOp op;
    op.type = PendingOp::Remove;
    op.arg1 = index;
    op.arg2 = count;
    pushPendingOp(std::move(op));
}

void QueueModelRemote::noteOptimisticClear()
{
    PendingOp op;
    op.type = PendingOp::Clear;
    pushPendingOp(std::move(op));
}

void QueueModelRemote::pushPendingOp(PendingOp op)
{
    if (m_pendingOps.size() >= kMaxPendingOps)
        m_pendingOps.pop_front();
    m_pendingOps.push_back(std::move(op));
}

void QueueModelRemote::onConnected()
{
    m_lastRev = 0;
    m_pendingOps.clear();
}

void QueueModelRemote::onEventReceived(const QString &event, const QCborMap &payload)
{
    if (!m_model)
        return;

    if (event == IpcEvent::QueueSnapshot) {
        handleSnapshot(payload);
    } else if (event == IpcEvent::QueueChanged) {
        handleChanged(payload);
    } else if (event == IpcEvent::QueuePlaylistResult) {
        handlePlaylistResult(payload);
    }
}

void QueueModelRemote::applySavedPlaylistsIfPresent(const QCborMap &payload)
{
    if (!payload.contains(QStringLiteral("savedPlaylists")))
        return;
    const QCborValue val = payload.value(QStringLiteral("savedPlaylists"));
    if (!val.isArray() || !m_model->savedPlaylists())
        return;
    m_model->savedPlaylists()->applyRemoteRows(SavedPlaylistsModel::fromCborArray(val.toArray()));
}

void QueueModelRemote::applyPreviewMap(const QCborMap &preview)
{
    if (!m_model->playlistPreview())
        return;
    const int playlistId = int(preview.value(QStringLiteral("playlistId")).toInteger(-1));
    const QString name = preview.value(QStringLiteral("name")).toString();
    const QVector<QueueTrack> songs = parseTracks(preview.value(QStringLiteral("songs")).toArray());
    m_model->playlistPreview()->applyRemoteSongs(playlistId, name, songs);
}

void QueueModelRemote::handleSnapshot(const QCborMap &payload)
{
    m_lastRev = payload.value(QStringLiteral("rev")).toInteger(0);
    m_pendingOps.clear();

    const QVector<QueueTrack> tracks = parseTracks(payload.value(QStringLiteral("items")).toArray());
    const bool hasIndex = payload.contains(QStringLiteral("playListIndex"));
    const int playListIndex = int(payload.value(QStringLiteral("playListIndex")).toInteger(-1));
    m_model->applyRemoteReset(tracks, playListIndex, hasIndex);

    applySavedPlaylistsIfPresent(payload);
    if (payload.contains(QStringLiteral("preview"))) {
        const QCborValue val = payload.value(QStringLiteral("preview"));
        if (val.isMap())
            applyPreviewMap(val.toMap());
    }
}

void QueueModelRemote::handleChanged(const QCborMap &payload)
{
    const qint64 rev = payload.value(QStringLiteral("rev")).toInteger(0);
    if (rev > 0 && m_lastRev > 0 && rev <= m_lastRev)
        return;
    if (rev > 0)
        m_lastRev = rev;

    const QString op = payload.value(QStringLiteral("op")).toString();
    const bool hasPlayListIndex = payload.contains(QStringLiteral("playListIndex"));
    const int playListIndex = int(payload.value(QStringLiteral("playListIndex")).toInteger(-1));

    applySavedPlaylistsIfPresent(payload);
    if (payload.contains(QStringLiteral("preview"))) {
        const QCborValue val = payload.value(QStringLiteral("preview"));
        if (val.isMap())
            applyPreviewMap(val.toMap());
    }

    if (op == QLatin1String("savedPlaylists")) {
        return;
    }

    if (op == QLatin1String("preview")) {
        if (!payload.contains(QStringLiteral("preview")))
            applyPreviewMap(payload);
        return;
    }

    if (op == QLatin1String("index")) {
        const int idx = hasPlayListIndex
                            ? playListIndex
                            : int(payload.value(QStringLiteral("index")).toInteger(-1));
        m_model->applyRemotePlayListIndex(idx);
        return;
    }

    if (op == QLatin1String("reset")
        || (op.isEmpty() && payload.contains(QStringLiteral("items")))) {
        m_pendingOps.clear();
        const QVector<QueueTrack> tracks = parseTracks(payload.value(QStringLiteral("items")).toArray());
        m_model->applyRemoteReset(tracks, playListIndex, hasPlayListIndex);
        return;
    }

    if (op == QLatin1String("append")) {
        const QueueTrack track = QueueModel::itemFromCbor(payload.value(QStringLiteral("item")).toMap());
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::Append
            && m_pendingOps.front().path1 == track.path) {
            m_pendingOps.pop_front();
        } else {
            m_model->applyRemoteAppend(track);
        }
        if (hasPlayListIndex)
            m_model->applyRemotePlayListIndex(playListIndex);
        return;
    }

    if (op == QLatin1String("appendBatch")) {
        const QVector<QueueTrack> tracks = parseTracks(payload.value(QStringLiteral("items")).toArray());
        const bool skipExisting = payload.value(QStringLiteral("skipExisting")).toBool(true);
        const QString firstPath = tracks.isEmpty() ? QString() : tracks.first().path;
        const QString lastPath = tracks.isEmpty() ? QString() : tracks.last().path;
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::AppendBatch
            && m_pendingOps.front().arg1 == int(tracks.size())
            && m_pendingOps.front().path1 == firstPath
            && m_pendingOps.front().path2 == lastPath) {
            m_pendingOps.pop_front();
        } else {
            m_model->applyRemoteAppendBatch(tracks, skipExisting);
        }
        if (hasPlayListIndex)
            m_model->applyRemotePlayListIndex(playListIndex);
        return;
    }

    if (op == QLatin1String("insert")) {
        const int index = int(payload.value(QStringLiteral("index")).toInteger(-1));
        const QueueTrack track = QueueModel::itemFromCbor(payload.value(QStringLiteral("item")).toMap());
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::Insert
            && m_pendingOps.front().arg1 == index
            && m_pendingOps.front().path1 == track.path) {
            m_pendingOps.pop_front();
        } else if (index >= 0) {
            m_model->applyRemoteInsert(index, track);
        }
        if (hasPlayListIndex)
            m_model->applyRemotePlayListIndex(playListIndex);
        return;
    }

    if (op == QLatin1String("move")) {
        const int from = int(payload.value(QStringLiteral("from")).toInteger(-1));
        const int to = int(payload.value(QStringLiteral("to")).toInteger(-1));
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::Move
            && m_pendingOps.front().arg1 == from
            && m_pendingOps.front().arg2 == to) {
            m_pendingOps.pop_front();
        } else {
            m_model->applyRemoteMoveTo(from, to);
        }
        if (hasPlayListIndex)
            m_model->applyRemotePlayListIndex(playListIndex);
        return;
    }

    if (op == QLatin1String("remove")) {
        const int index = int(payload.value(QStringLiteral("index")).toInteger(-1));
        const int count = int(payload.value(QStringLiteral("count")).toInteger(1));
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::Remove
            && m_pendingOps.front().arg1 == index
            && m_pendingOps.front().arg2 == count) {
            m_pendingOps.pop_front();
        } else {
            m_model->applyRemoteRemove(index, count);
        }
        if (hasPlayListIndex)
            m_model->applyRemotePlayListIndex(playListIndex);
        return;
    }

    if (op == QLatin1String("clear")) {
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::Clear) {
            m_pendingOps.pop_front();
        } else {
            m_model->applyRemoteClear();
        }
        return;
    }

    if (hasPlayListIndex)
        m_model->applyRemotePlayListIndex(playListIndex);
}

void QueueModelRemote::handlePlaylistResult(const QCborMap &payload)
{
    applySavedPlaylistsIfPresent(payload);

    const QString action = payload.value(QStringLiteral("action")).toString();
    const int id = int(payload.value(QStringLiteral("id")).toInteger(-1));
    const QString name = payload.value(QStringLiteral("name")).toString();
    const int count = int(payload.value(QStringLiteral("count")).toInteger(0));

    if (action == QLatin1String("saved")) {
        emit m_model->playlistSaved(id, name, count);
    } else if (action == QLatin1String("loaded")) {
        if (payload.contains(QStringLiteral("items"))) {
            m_pendingOps.clear();
            const QVector<QueueTrack> tracks = parseTracks(payload.value(QStringLiteral("items")).toArray());
            m_model->applyRemoteReset(tracks, -1, true);
        }
        emit m_model->playlistLoaded(id, name, count);
    } else if (action == QLatin1String("renamed")) {
        emit m_model->playlistRenamed(id, name);
    } else if (action == QLatin1String("removed")) {
        if (m_model->playlistPreview() && m_model->playlistPreview()->playlistId() == id)
            m_model->playlistPreview()->clear();
        emit m_model->playlistRemoved(id);
    } else if (action == QLatin1String("error")) {
        emit m_model->playlistError(payload.value(QStringLiteral("message")).toString());
    }
}

PlaybackHistoryRemote::PlaybackHistoryRemote(PlaybackHistory *history, QObject *parent)
    : QObject(parent)
    , m_history(history)
{
    IpcClient *client = IpcClient::instance();
    connect(client, &IpcClient::connected, this, &PlaybackHistoryRemote::onConnected);
    connect(client, &IpcClient::eventReceived, this, &PlaybackHistoryRemote::onEventReceived);
}

void PlaybackHistoryRemote::noteOptimisticRemove(int index, int count)
{
    PendingOp op;
    op.type = PendingOp::Remove;
    op.index = index;
    op.count = count;
    pushPendingOp(op);
}

void PlaybackHistoryRemote::noteOptimisticClear()
{
    PendingOp op;
    op.type = PendingOp::Clear;
    pushPendingOp(op);
}

void PlaybackHistoryRemote::pushPendingOp(PendingOp op)
{
    if (m_pendingOps.size() >= kMaxPendingOps)
        m_pendingOps.pop_front();
    m_pendingOps.push_back(op);
}

void PlaybackHistoryRemote::onConnected()
{
    m_lastRev = 0;
    m_pendingOps.clear();
}

void PlaybackHistoryRemote::onEventReceived(const QString &event, const QCborMap &payload)
{
    if (!m_history)
        return;

    if (event == IpcEvent::HistorySnapshot) {
        handleSnapshot(payload);
    } else if (event == IpcEvent::HistoryChanged) {
        handleChanged(payload);
    }
}

void PlaybackHistoryRemote::handleSnapshot(const QCborMap &payload)
{
    m_lastRev = payload.value(QStringLiteral("rev")).toInteger(0);
    m_pendingOps.clear();

    const QVector<HistoryEntry> entries = parseHistoryEntries(payload.value(QStringLiteral("entries")).toArray());
    const int limit = payload.contains(QStringLiteral("limit"))
                          ? int(payload.value(QStringLiteral("limit")).toInteger(-1))
                          : -1;
    m_history->applyRemoteReset(entries, limit);
}

void PlaybackHistoryRemote::handleChanged(const QCborMap &payload)
{
    const qint64 rev = payload.value(QStringLiteral("rev")).toInteger(0);
    if (rev > 0 && m_lastRev > 0 && rev <= m_lastRev)
        return;
    if (rev > 0)
        m_lastRev = rev;

    const QString op = payload.value(QStringLiteral("op")).toString();
    if (op == QLatin1String("reset")
        || (op.isEmpty() && payload.contains(QStringLiteral("entries")))) {
        m_pendingOps.clear();
        const QVector<HistoryEntry> entries = parseHistoryEntries(payload.value(QStringLiteral("entries")).toArray());
        const int limit = payload.contains(QStringLiteral("limit"))
                              ? int(payload.value(QStringLiteral("limit")).toInteger(-1))
                              : -1;
        m_history->applyRemoteReset(entries, limit);
        return;
    }

    if (op == QLatin1String("add")) {
        const HistoryEntry entry = PlaybackHistory::entryFromCbor(payload.value(QStringLiteral("entry")).toMap());
        m_history->applyRemoteAdd(entry);
        return;
    }

    if (op == QLatin1String("remove")) {
        const int index = int(payload.value(QStringLiteral("index")).toInteger(-1));
        const int count = int(payload.value(QStringLiteral("count")).toInteger(1));
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::Remove
            && m_pendingOps.front().index == index
            && m_pendingOps.front().count == count) {
            m_pendingOps.pop_front();
        } else {
            m_history->applyRemoteRemove(index, count);
        }
        return;
    }

    if (op == QLatin1String("clear")) {
        if (!m_pendingOps.empty() && m_pendingOps.front().type == PendingOp::Clear) {
            m_pendingOps.pop_front();
        } else {
            m_history->applyRemoteClear();
        }
    }
}
