// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// UiClient 侧 Playback 远程同步与控制代理：订阅 Daemon 播放状态事件并转发播放控制命令。
#pragma once

#include <QCborMap>
#include <QObject>
#include <QPointer>
#include <QString>

class Playback;

class PlaybackRemote : public QObject
{
    Q_OBJECT

public:
    explicit PlaybackRemote(Playback *playback, QObject *parent = nullptr);

    void playIndex(int index);
    void next(bool random);
    void previous();
    void enqueue(const QString &name, const QString &path, const QString &songer, int source);
    void playNext(const QString &name, const QString &path, const QString &songer, int source);
    void playItem(const QString &name, const QString &path, const QString &songer, int source);
    void playLocalSong(const QString &path, const QString &name);
    void togglePlay();
    void setVolume(qreal value);
    void stepVolume(qreal delta);
    void setMuted(bool muted);
    void toggleMute();
    void setCycleIndex(int index);
    void seekBack();
    void seekForward();
    void setAbPoint(int which);
    void clearAb();
    void armSleep(int mode, int minutes);
    void stopSleep();
    void saveQueue();
    void clearHistory();

private:
    void onEventReceived(const QString &event, const QCborMap &payload);

    QPointer<Playback> m_playback;
};
