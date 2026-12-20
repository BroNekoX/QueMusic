// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
// UiClient 侧队列与播放历史远程同步代理：订阅 Daemon 广播并协调乐观本地更新。
#pragma once

#include "TrackKey.h"

#include <QCborMap>
#include <QObject>
#include <QPointer>
#include <QString>

#include <deque>

struct QueueTrack;
class QueueModel;
class PlaybackHistory;

class QueueModelRemote : public QObject
{
    Q_OBJECT

public:
    explicit QueueModelRemote(QueueModel *model, QObject *parent = nullptr);

    void noteOptimisticAppend(const TrackKey &key);
    void noteOptimisticAppendBatch(const QVector<QueueTrack> &tracks);
    void noteOptimisticInsert(int index, const TrackKey &key);
    void noteOptimisticMove(int from, int to);
    void noteOptimisticRemove(int index, int count);
    void noteOptimisticClear();

private:
    struct PendingOp {
        enum Type {
            Append,
            AppendBatch,
            Insert,
            Move,
            Remove,
            Clear
        };

        Type type = Clear;
        int arg1 = 0;
        int arg2 = 0;
        TrackKey track;
        QVector<TrackKey> batch;
    };

    void onConnected();
    void onEventReceived(const QString &event, const QCborMap &payload);
    void handleSnapshot(const QCborMap &payload);
    void handleChanged(const QCborMap &payload);
    void handlePlaylistResult(const QCborMap &payload);
    void applySavedPlaylistsIfPresent(const QCborMap &payload);
    void applyPreviewMap(const QCborMap &preview);
    void pushPendingOp(PendingOp op);

    QPointer<QueueModel> m_model;
    qint64 m_lastRev = 0;
    std::deque<PendingOp> m_pendingOps;
};

class PlaybackHistoryRemote : public QObject
{
    Q_OBJECT

public:
    explicit PlaybackHistoryRemote(PlaybackHistory *history, QObject *parent = nullptr);

    void noteOptimisticRemove(int index, int count);
    void noteOptimisticClear();

private:
    struct PendingOp {
        enum Type {
            Remove,
            Clear
        };

        Type type = Clear;
        int index = 0;
        int count = 0;
    };

    void onConnected();
    void onEventReceived(const QString &event, const QCborMap &payload);
    void handleSnapshot(const QCborMap &payload);
    void handleChanged(const QCborMap &payload);
    void pushPendingOp(PendingOp op);

    QPointer<PlaybackHistory> m_history;
    qint64 m_lastRev = 0;
    std::deque<PendingOp> m_pendingOps;
};
