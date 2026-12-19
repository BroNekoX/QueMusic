// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// Daemon 侧播放/音频/队列/历史/频谱 RPC 分发与状态广播处理器。
#pragma once

#include <QCborMap>
#include <QElapsedTimer>
#include <QHash>
#include <QModelIndex>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <memory>

class AudioEngine;
class IpcServer;
class Playback;
class PlaybackHistory;
class QLocalSocket;
class QueueModel;
class ShmSpectrumSink;
class SpectrumShm;

class PlaybackRpcHandler : public QObject
{
    Q_OBJECT
public:
    explicit PlaybackRpcHandler(Playback *playback,
                                AudioEngine *engine,
                                IpcServer *server,
                                SpectrumShm *shm = nullptr,
                                QObject *parent = nullptr);
    ~PlaybackRpcHandler() override;

    // 主动卸载频谱音频渲染线程并停止节流定时器（在停止/析构 AudioEngine 之前调用）
    void shutdown();
    // 清理全部客户端频谱订阅并卸载共享内存回调
    void resetSpectrumSubscribers();
    // 收到 AppHello 握手后向指定 UI 客户端推送全量初始快照（避免连接瞬间事件丢失竞态）
    void sendSnapshots(QLocalSocket *client);

private:
    enum AudioDirtyFlag {
        AudioStateDirty = 1 << 0,
        AudioMetadataDirty = 1 << 1,
        AudioDevicesDirty = 1 << 2,
        AudioDspDirty = 1 << 3,
    };

    void wirePlaybackSignals();
    void wireEngineSignals();
    void wireQueueSignals();
    void wireHistorySignals();

    void onClientDisconnected(QLocalSocket *client);
    void onRequestReceived(QLocalSocket *client, qint64 id,
                           const QString &method, const QCborMap &params);

    bool handlePlaybackRequest(QLocalSocket *client, qint64 id,
                               const QString &method, const QCborMap &params);
    bool handleAudioRequest(QLocalSocket *client, qint64 id,
                            const QString &method, const QCborMap &params);
    bool handleQueueRequest(QLocalSocket *client, qint64 id,
                            const QString &method, const QCborMap &params);
    bool handleHistoryRequest(QLocalSocket *client, qint64 id,
                              const QString &method, const QCborMap &params);
    bool handleSpectrumRequest(QLocalSocket *client, qint64 id,
                               const QString &method, const QCborMap &params);

    void respondOk(QLocalSocket *client, qint64 id, const QCborMap &payload = {});
    void respondError(QLocalSocket *client, qint64 id, const QString &error);

    void scheduleAudioBroadcast(int flags);
    void flushAudioBroadcast();
    void schedulePlaybackBroadcast();
    void flushPlaybackBroadcast();
    void syncPositionTimer();
    void broadcastPositionTick();
    void onEnginePositionChanged();

    void onQueueRowsInserted(const QModelIndex &parent, int first, int last);
    void onQueueRowsMoved(const QModelIndex &sourceParent, int sourceStart, int sourceEnd,
                          const QModelIndex &destinationParent, int destinationRow);
    void onQueueRowsRemoved(const QModelIndex &parent, int first, int last);
    void onQueueModelReset();
    void onQueuePlayListIndexChanged();
    void onSavedPlaylistsLoaded();
    void onPlaylistPreviewLoaded();

    void onHistoryRowsInserted(const QModelIndex &parent, int first, int last);
    void onHistoryRowsRemoved(const QModelIndex &parent, int first, int last);
    void onHistoryDataChanged(const QModelIndex &topLeft, const QModelIndex &bottomRight);
    void onHistoryModelReset();

    void syncSpectrumSink();

    QPointer<Playback> m_playback;
    QPointer<AudioEngine> m_engine;
    QPointer<QueueModel> m_queue;
    QPointer<PlaybackHistory> m_history;
    QPointer<IpcServer> m_server;
    SpectrumShm *m_shm = nullptr;

    std::unique_ptr<ShmSpectrumSink> m_shmSink;
    QHash<QLocalSocket *, int> m_spectrumSubs;

    QTimer m_positionTimer;
    QElapsedTimer m_lastTickClock;
    qint64 m_lastTickPosMs = -1;

    int m_audioDirtyFlags = 0;
    bool m_audioFlushScheduled = false;
    bool m_playbackDirty = false;
    bool m_inAppendBatch = false;
    bool m_shutdown = false;

    qint64 m_queueRev = 0;
    qint64 m_historyRev = 0;
};
