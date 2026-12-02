// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "DaemonHost.h"

#include "AccountManager.h"
#include "ApiRpcHandler.h"
#include "AppSettings.h"
#include "Config.h"
#include "DownloadManager.h"
#include "MusicApiService.h"
#include "PlaybackRpcHandler.h"
#include "SystemTrayManager.h"
#include "audio/AudioEngine.h"
#include "ipc/IpcProtocol.h"
#include "ipc/IpcServer.h"
#include "platform/media/MediaSession.h"
#include "playback/Playback.h"
#include "webdav/WebDavCache.h"
#include "webdav/WebDavStore.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QEventLoop>
#include <QLocalSocket>
#include <QMetaObject>
#include <QProcess>

namespace {

constexpr int kClientQuitWaitMs = 1500;
constexpr int kHeartbeatIntervalMs = 15000;

} // namespace

DaemonHost::DaemonHost(QObject *parent)
    : QObject(parent)
{
    m_heartbeatTimer.setInterval(kHeartbeatIntervalMs);
    m_heartbeatTimer.setTimerType(Qt::VeryCoarseTimer);
    connect(&m_heartbeatTimer, &QTimer::timeout, this, &DaemonHost::onHeartbeatTick);
}

DaemonHost::~DaemonHost()
{
    m_heartbeatTimer.stop();
    if (m_playbackRpc)
        m_playbackRpc->shutdown();
    if (m_engine && !m_quitting)
        m_engine->stop();
    if (m_mediaSession)
        m_mediaSession->shutdown();
    if (m_tray)
        m_tray->hide();
    m_spectrumShm.destroy();
    if (m_server)
        m_server->stop();
}

bool DaemonHost::start()
{
    if (m_started)
        return true;

    m_server = new IpcServer(this);
    if (!m_server->start(ipcServerName())) {
        qInfo() << "[DaemonHost] Another daemon instance already owns IPC socket:" << ipcServerName();
        delete m_server;
        m_server = nullptr;
        return false;
    }

    if (!m_spectrumShm.create(spectrumShmKey())) {
        qWarning() << "[DaemonHost] Failed to initialize spectrum shared memory:" << spectrumShmKey();
    }

    // 复用与单进程一致的单例初始化顺序，确保依赖绑定行为完全对齐
    m_config = Config::instance();
    m_account = AccountManager::create(nullptr, nullptr);
    MusicApiService::setSharedAccountManager(m_account);
    m_api = MusicApiService::create(nullptr, nullptr);
    m_webdav = WebDavStore::create(nullptr, nullptr);
    WebDavCache::create(nullptr, nullptr);
    m_playback = Playback::create(nullptr, nullptr);
    m_engine = m_playback ? m_playback->player() : nullptr;
    m_downloads = m_api ? m_api->downloader() : nullptr;

    initMediaSession();
    initTray();

    m_playbackRpc = new PlaybackRpcHandler(m_playback, m_engine, m_server, &m_spectrumShm, this);
    m_apiRpc = new ApiRpcHandler(m_api, m_downloads, m_account, m_webdav, m_config,
                                 m_server, m_mediaSession, this);

    connect(m_server, &IpcServer::clientConnected, this, &DaemonHost::onClientConnected);
    connect(m_server, &IpcServer::clientDisconnected, this, &DaemonHost::onClientDisconnected);
    connect(m_server, &IpcServer::requestReceived, this, &DaemonHost::onRequestReceived);

    m_started = true;
    qInfo() << "[DaemonHost] Started on" << m_server->serverName();
    return true;
}

void DaemonHost::initMediaSession()
{
    m_mediaSession = new MediaSession(this);
    connect(m_mediaSession, &MediaSession::raiseRequested, this, &DaemonHost::showUi);
    connect(m_mediaSession, &MediaSession::quitRequested, this, &DaemonHost::quitAll);
}

void DaemonHost::initTray()
{
    m_tray = new SystemTrayManager(this);
    connect(m_tray, &SystemTrayManager::showWindowRequested, this, &DaemonHost::showUi);
    connect(m_tray, &SystemTrayManager::quitRequested, this, &DaemonHost::quitAll);

    if (!m_playback)
        return;

    connect(m_tray, &SystemTrayManager::playPauseRequested, m_playback, &Playback::togglePlay);
    connect(m_tray, &SystemTrayManager::previousRequested, m_playback, &Playback::previous);
    connect(m_tray, &SystemTrayManager::nextRequested, m_playback, [this]() {
        if (m_playback)
            m_playback->next(false);
    });

    const auto updateTray = [this]() {
        if (!m_tray || !m_playback)
            return;
        const bool hasTrack = !m_playback->musicHash().isEmpty();
        m_tray->setNowPlaying(hasTrack ? m_playback->musicTitle() : QString(),
                              hasTrack ? m_playback->musicArtist() : QString());
        m_tray->setPlaying(m_playback->inplay());
    };
    connect(m_playback, &Playback::musicTitleChanged, this, updateTray);
    connect(m_playback, &Playback::musicArtistChanged, this, updateTray);
    connect(m_playback, &Playback::musicHashChanged, this, updateTray);
    connect(m_playback, &Playback::inplayChanged, this, updateTray);
    updateTray();
}

void DaemonHost::showUi()
{
    if (m_quitting)
        return;

    if (m_server && m_server->clientCount() > 0) {
        m_server->broadcastEvent(IpcEvent::AppRaise);
        return;
    }

    const QString exe = QCoreApplication::applicationFilePath();
    if (!QProcess::startDetached(exe, {QStringLiteral("--ui")}))
        qWarning() << "[DaemonHost] Failed to launch UI client:" << exe;
}

void DaemonHost::quitAll()
{
    if (m_quitting)
        return;
    m_quitting = true;
    m_heartbeatTimer.stop();

    // 阶段一：通知已连接的 UI 客户端退出，并限时等待其断开（提前断开则立即结束等待）
    if (m_server && m_server->clientCount() > 0) {
        m_server->broadcastEvent(IpcEvent::AppQuit);

        QEventLoop waitLoop;
        QTimer timeout;
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, &waitLoop, &QEventLoop::quit);
        const QMetaObject::Connection conn = connect(
            m_server, &IpcServer::clientDisconnected, &waitLoop,
            [this, &waitLoop]() {
                if (!m_server || m_server->clientCount() == 0)
                    waitLoop.quit();
            });
        timeout.start(kClientQuitWaitMs);
        waitLoop.exec(QEventLoop::ExcludeUserInputEvents);
        disconnect(conn);
    }

    // 阶段二：先卸频谱与停音频，再保存队列/历史与关闭外围服务，避免析构期死锁
    saveLastSong();

    if (m_playbackRpc)
        m_playbackRpc->shutdown();
    if (m_engine)
        m_engine->stop();
    if (m_playback) {
        m_playback->saveQueue();
        m_playback->flush();
    }
    AppSettings::sync();

    if (m_mediaSession)
        m_mediaSession->shutdown();
    if (m_tray)
        m_tray->hide();

    m_spectrumShm.destroy();
    if (m_server)
        m_server->stop();

    QCoreApplication::quit();
}

void DaemonHost::saveLastSong()
{
    if (!m_playback || !m_config || m_playback->musicHash().isEmpty())
        return;

    m_config->set_lastSongName(m_playback->musicTitle());
    m_config->set_lastSongArtist(m_playback->musicArtist());
    if (m_engine)
        m_config->set_lastSongCover(m_engine->urlStr());
    m_config->set_lastSongHash(m_playback->musicHash());
    m_config->set_lastSongSource(m_playback->musicSource());
}

void DaemonHost::onClientConnected(QLocalSocket *client)
{
    m_gracefulClosingClients.remove(client);
    if (!m_heartbeatTimer.isActive())
        m_heartbeatTimer.start();
    qInfo() << "[DaemonHost] UI client connected; active clients:"
            << (m_server ? m_server->clientCount() : 0);
}

void DaemonHost::onClientDisconnected(QLocalSocket *client)
{
    const bool graceful = m_quitting || m_gracefulClosingClients.remove(client);
    const int remaining = m_server ? m_server->clientCount() : 0;

    if (!graceful) {
        qWarning() << "[DaemonHost] UI client disconnected unexpectedly; keeping playback running";
        if (remaining == 0) {
            if (m_playbackRpc)
                m_playbackRpc->resetSpectrumSubscribers();
            else
                m_spectrumShm.resetSubscribers();
        }
    }

    if (remaining == 0)
        m_heartbeatTimer.stop();
}

void DaemonHost::onRequestReceived(QLocalSocket *client, qint64 id,
                                   const QString &method, const QCborMap &params)
{
    Q_UNUSED(params);
    if (!m_server)
        return;

    if (method == IpcMethod::AppHello) {
        if (id != 0) {
            m_server->sendResponse(client, id, true, {
                {QStringLiteral("protocolVersion"), kProtocolVersion},
                {QStringLiteral("pid"), QCoreApplication::applicationPid()},
                {QStringLiteral("mode"), QStringLiteral("daemon")}
            });
        }
        return;
    }

    if (method == IpcMethod::AppPing) {
        if (id != 0) {
            m_server->sendResponse(client, id, true, {
                {QStringLiteral("pong"), true},
                {QStringLiteral("timestampMs"), QDateTime::currentMSecsSinceEpoch()}
            });
        }
        return;
    }

    if (method == IpcMethod::AppShowMainWindow) {
        showUi();
        if (id != 0)
            m_server->sendResponse(client, id, true);
        return;
    }

    if (method == IpcMethod::AppUiClosing) {
        m_gracefulClosingClients.insert(client);
        if (id != 0)
            m_server->sendResponse(client, id, true);
        return;
    }

    if (method == IpcMethod::AppQuitAll) {
        if (id != 0)
            m_server->sendResponse(client, id, true);
        QMetaObject::invokeMethod(this, &DaemonHost::quitAll, Qt::QueuedConnection);
        return;
    }
}

void DaemonHost::onHeartbeatTick()
{
    if (m_quitting || !m_server || m_server->clientCount() == 0) {
        m_heartbeatTimer.stop();
        return;
    }

    // 发送轻量保活帧以尽早发现僵死或半关闭的本地套接字；UI 客户端忽略未知事件名
    m_server->broadcastEvent(QStringLiteral("app.heartbeat"), {
        {QStringLiteral("timestampMs"), QDateTime::currentMSecsSinceEpoch()}
    });
}
