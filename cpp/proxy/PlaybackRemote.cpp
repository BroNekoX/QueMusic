// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "proxy/PlaybackRemote.h"

#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "playback/Playback.h"

#include <QCborValue>

PlaybackRemote::PlaybackRemote(Playback *playback, QObject *parent)
    : QObject(parent)
    , m_playback(playback)
{
    connect(IpcClient::instance(), &IpcClient::eventReceived,
            this, &PlaybackRemote::onEventReceived);
}

void PlaybackRemote::playIndex(int index)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackPlayIndex, {
        {QStringLiteral("index"), index}
    });
}

void PlaybackRemote::next(bool random)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackNext, {
        {QStringLiteral("random"), random}
    });
}

void PlaybackRemote::previous()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackPrevious);
}

void PlaybackRemote::enqueue(const QString &name, const QString &path,
                             const QString &songer, int source)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackEnqueue, {
        {QStringLiteral("name"), name},
        {QStringLiteral("path"), path},
        {QStringLiteral("songer"), songer},
        {QStringLiteral("source"), source}
    });
}

void PlaybackRemote::playNext(const QString &name, const QString &path,
                              const QString &songer, int source)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackPlayNext, {
        {QStringLiteral("name"), name},
        {QStringLiteral("path"), path},
        {QStringLiteral("songer"), songer},
        {QStringLiteral("source"), source}
    });
}

void PlaybackRemote::playItem(const QString &name, const QString &path,
                              const QString &songer, int source)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackPlayItem, {
        {QStringLiteral("name"), name},
        {QStringLiteral("path"), path},
        {QStringLiteral("songer"), songer},
        {QStringLiteral("source"), source}
    });
}

void PlaybackRemote::playLocalSong(const QString &path, const QString &name)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackPlayLocalSong, {
        {QStringLiteral("path"), path},
        {QStringLiteral("name"), name}
    });
}

void PlaybackRemote::togglePlay()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackTogglePlay);
}

void PlaybackRemote::setVolume(qreal value)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackSetVolume, {
        {QStringLiteral("volume"), value}
    });
}

void PlaybackRemote::stepVolume(qreal delta)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackStepVolume, {
        {QStringLiteral("delta"), delta}
    });
}

void PlaybackRemote::setMuted(bool muted)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackToggleMute, {
        {QStringLiteral("muted"), muted}
    });
}

void PlaybackRemote::toggleMute()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackToggleMute);
}

void PlaybackRemote::setCycleIndex(int index)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackSetCycleIndex, {
        {QStringLiteral("index"), index}
    });
}

void PlaybackRemote::seekBack()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackSeekBack);
}

void PlaybackRemote::seekForward()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackSeekForward);
}

void PlaybackRemote::setAbPoint(int which)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackSetAbPoint, {
        {QStringLiteral("which"), which}
    });
}

void PlaybackRemote::clearAb()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackClearAb);
}

void PlaybackRemote::armSleep(int mode, int minutes)
{
    IpcClient::instance()->notify(IpcMethod::PlaybackArmSleep, {
        {QStringLiteral("mode"), mode},
        {QStringLiteral("minutes"), minutes}
    });
}

void PlaybackRemote::stopSleep()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackStopSleep);
}

void PlaybackRemote::saveQueue()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackSaveQueue);
}

void PlaybackRemote::clearHistory()
{
    IpcClient::instance()->notify(IpcMethod::PlaybackClearHistory);
}

void PlaybackRemote::onEventReceived(const QString &event, const QCborMap &payload)
{
    if (!m_playback)
        return;

    if (event == IpcEvent::PlaybackSnapshot || event == IpcEvent::PlaybackStateChanged) {
        m_playback->applyRemoteState(payload);
    } else if (event == IpcEvent::PlaybackWarned) {
        const QString text = payload.value(QStringLiteral("text")).toString();
        const int type = int(payload.value(QStringLiteral("type")).toInteger(0));
        emit m_playback->warned(text, type);
    }
}
