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
#include "desktopwidgets/DesktopWidgetsController.h"
#include "ipc/IpcProtocol.h"
#include "ipc/IpcServer.h"
#include "platform/hotkeys/GlobalShortcutManager.h"
#include "platform/media/MediaSession.h"
#include "playback/Playback.h"
#include "webdav/WebDavCache.h"
#include "webdav/WebDavStore.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QEvent>
#include <QEventLoop>
#include <QFileInfo>
#include <QLocalSocket>
#include <QMetaObject>
#include <QProcess>
#include <QStringList>
#include <QUrl>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(Q_OS_MACOS)
#include "platform/mac/MacAppLifecycle.h"
#endif

namespace {

constexpr int kClientQuitWaitMs = 1500;
constexpr int kHeartbeatIntervalMs = 15000;
// UI 进程从启动到完成 AppHello 握手的等待上限；超时后允许再次唤起
constexpr qint64 kUiLaunchPendingMs = 8000;

const QStringList &audioExtensions()
{
    static const QStringList extensions = {
        QStringLiteral("mp3"), QStringLiteral("flac"), QStringLiteral("wav"),
        QStringLiteral("m4a"), QStringLiteral("aac"), QStringLiteral("ogg"),
        QStringLiteral("oga"), QStringLiteral("opus"), QStringLiteral("ape"),
        QStringLiteral("wma"), QStringLiteral("aiff"), QStringLiteral("aif"),
        QStringLiteral("mka")
    };
    return extensions;
}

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
    if (m_hotkeys)
        m_hotkeys->shutdown();
    if (m_tray)
        m_tray->hide();
    if (m_desktopWidgets)
        m_desktopWidgets->shutdownAll();
    m_spectrumShm.destroy();
    if (m_server)
        m_server->stop();
}

bool DaemonHost::start(bool initialUiPending)
{
    if (m_started)
        return true;

    if (initialUiPending)
        m_uiLaunchClock.start();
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
    initGlobalShortcuts();

    m_playbackRpc = new PlaybackRpcHandler(m_playback, m_engine, m_server, &m_spectrumShm, this);
    m_apiRpc = new ApiRpcHandler(m_api, m_downloads, m_account, m_webdav, m_config,
                                 m_server, m_mediaSession, this);

    m_desktopWidgets = new DesktopWidgetsController(this);
    connect(m_apiRpc, &ApiRpcHandler::styleOptionChanged,
            m_desktopWidgets, [this](const QString &) {
                if (m_desktopWidgets)
                    m_desktopWidgets->reloadStyle();
            });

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

void DaemonHost::initGlobalShortcuts()
{
    // 全局快捷键必须在 daemon 注册：主窗口关闭后托盘播放仍可被系统键控制；
    // 收藏切换在 daemon 侧落库，需广播提示 UI 客户端的收藏模型 reload
    m_hotkeys = new GlobalShortcutManager(this);
    connect(m_hotkeys, &GlobalShortcutManager::favoriteToggled, this, [this] {
        if (m_server && m_server->clientCount() > 0)
            m_server->broadcastEvent(IpcEvent::FavoritesChanged, {});
    });
    // 主窗口显隐切换：daemon 不知道窗口真实可见状态，有活跃 UI 客户端时转交其自行判断
    // （隐藏复用 UI 的 requestClose 关窗逻辑，显示走 showMainWindow）；无客户端则直接
    // showUi 拉起 UI 进程
    connect(m_hotkeys, &GlobalShortcutManager::mainWindowToggleRequested, this, [this] {
        if (!m_server || m_quitting)
            return;
        if (!hasActiveUiClient()) {
            showUi();
            return;
        }
        for (QLocalSocket *client : std::as_const(m_uiClients)) {
            if (client && !m_gracefulClosingClients.contains(client)) {
#if defined(Q_OS_WIN)
                // 切换可能落到"唤起"分支，与 showUi 的 AppRaise 分支同理：
                // 投递前把前台资格转授给 UI 进程，避免 UI 侧激活被系统拒绝
                const qint64 clientPid = m_uiClientPids.value(client);
                if (clientPid > 0)
                    AllowSetForegroundWindow(static_cast<DWORD>(clientPid));
#endif
                m_server->sendEvent(client, IpcEvent::AppToggleMainWindow);
            }
        }
    });
}

bool DaemonHost::hasActiveUiClient() const
{
    for (QLocalSocket *client : m_uiClients) {
        if (client && !m_gracefulClosingClients.contains(client))
            return true;
    }
    return false;
}

void DaemonHost::showUi()
{
    if (m_quitting)
        return;

    if (m_server && hasActiveUiClient()) {
        for (QLocalSocket *client : std::as_const(m_uiClients)) {
            if (client && !m_gracefulClosingClients.contains(client)) {
#if defined(Q_OS_WIN)
                // 前台资格链：托盘点击/媒体键/快捷键的前台资格此刻在本 daemon 进程，
                // 而主窗口在 UI 进程——投递 AppRaise 前必须转授，否则 UI 侧
                // SetForegroundWindow 被系统拒绝，主窗口留在底层且任务栏图标闪烁。
                // 新起 UI 进程的分支末尾已有同款调用；失败（无输入触发的唤起）静默即可。
                const qint64 clientPid = m_uiClientPids.value(client);
                if (clientPid > 0)
                    AllowSetForegroundWindow(static_cast<DWORD>(clientPid));
#endif
                m_server->sendEvent(client, IpcEvent::AppRaise);
            }
        }
        return;
    }

    // 首次触发已 startDetached UI 进程但尚未等到其 AppHello 握手期间，忽略后续
    // 唤起请求（UI 进程启动后本就会自行显示主窗口），防止快速连点托盘拉起多个
    // UI 进程、开出多个主窗口；握手成功（handleAppHello）或超时后解除。
    if (m_uiLaunchClock.isValid() && m_uiLaunchClock.elapsed() < kUiLaunchPendingMs)
        return;
    m_uiLaunchClock.start();

    const QString exe = QCoreApplication::applicationFilePath();
    // daemon 可能运行在无头环境（CI offscreen / 后台服务）下，QT_QPA_PLATFORM 若随之
    // 传给 UI 进程，QWK 的 CocoaWindowContext 会拿到 offscreen 平台的合成 winId，
    // 在 ensureWindowProxy 里 [NSView* 1 class] 直接段错误；UI 进程必须以默认平台插件启动
    QProcess uiProcess;
    uiProcess.setProgram(exe);
    uiProcess.setArguments({QStringLiteral("--ui")});
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("QT_QPA_PLATFORM"));
    uiProcess.setProcessEnvironment(env);
    qint64 pid = 0;
    if (!uiProcess.startDetached(&pid)) {
        qWarning() << "[DaemonHost] Failed to launch UI client:" << exe;
        m_uiLaunchClock.invalidate();
        return;
    }
#if defined(Q_OS_WIN)
    if (pid > 0)
        AllowSetForegroundWindow(static_cast<DWORD>(pid));
#endif
}

void DaemonHost::quitAll()
{
    if (m_quitting)
        return;
    m_quitting = true;
    m_heartbeatTimer.stop();

    // 阶段一：通知仍在运行的 UI 客户端退出，并限时等待其断开（提前断开则立即结束等待）
    if (m_server && hasActiveUiClient()) {
        for (QLocalSocket *client : std::as_const(m_uiClients)) {
            if (client && !m_gracefulClosingClients.contains(client))
                m_server->sendEvent(client, IpcEvent::AppQuit);
        }

        QEventLoop waitLoop;
        QTimer timeout;
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, &waitLoop, &QEventLoop::quit);
        const QMetaObject::Connection conn = connect(
            m_server, &IpcServer::clientDisconnected, &waitLoop,
            [this, &waitLoop]() {
                if (!hasActiveUiClient())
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
    if (m_hotkeys)
        m_hotkeys->shutdown();
    if (m_tray)
        m_tray->hide();
    if (m_desktopWidgets)
        m_desktopWidgets->shutdownAll();

    m_spectrumShm.destroy();
    if (m_server)
        m_server->stop();

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::exit(0);
#if defined(Q_OS_MACOS)
    MacAppLifecycle::wakeEventLoop();
#endif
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

void DaemonHost::playStartupFile(const QString &startupFile)
{
    if (startupFile.isEmpty() || !m_playback)
        return;

    const QFileInfo fi(startupFile);
    const QString suffix = fi.suffix().toLower();
    if (!audioExtensions().contains(suffix))
        return;

    const QString name = QUrl::fromPercentEncoding(fi.fileName().toUtf8());
    m_playback->playLocalSong(startupFile, name);
}

void DaemonHost::handleAppHello(QLocalSocket *client, qint64 id, const QCborMap &params)
{
    if (!m_server || !client)
        return;

    m_uiClients.insert(client);
    // 记录客户端 PID：Windows 上 showUi 唤起主窗口前需向前台资格转授提供目标进程
    const qint64 clientPid = params.value(QStringLiteral("pid")).toInteger(0);
    if (clientPid > 0)
        m_uiClientPids.insert(client, clientPid);
    else
        m_uiClientPids.remove(client);
    m_gracefulClosingClients.remove(client);
    // UI 进程握手完成，解除 showUi 的启动挂起守卫
    m_uiLaunchClock.invalidate();
    if (!m_heartbeatTimer.isActive())
        m_heartbeatTimer.start();

    qInfo() << "[DaemonHost] UI client completed AppHello; active UI clients:" << m_uiClients.size();

    // 先于 AppHello 响应推送全部初始快照：保证 UI 在 call(AppHello) 返回时快照帧均已到达并排队
    if (m_apiRpc)
        m_apiRpc->sendSnapshots(client);
    if (m_playbackRpc)
        m_playbackRpc->sendSnapshots(client);

    if (id != 0) {
        m_server->sendResponse(client, id, true, {
            {QStringLiteral("protocolVersion"), kProtocolVersion},
            {QStringLiteral("pid"), QCoreApplication::applicationPid()},
            {QStringLiteral("mode"), QStringLiteral("daemon")},
            {QStringLiteral("trayAvailable"), m_tray && m_tray->available()},
            {QStringLiteral("mediaControlsAvailable"), m_mediaSession && m_mediaSession->available()},
            {QStringLiteral("mediaControlsEnabled"), m_mediaSession && m_mediaSession->enabled()},
            {QStringLiteral("mediaControlsName"), m_mediaSession ? m_mediaSession->backendName() : QString()}
        });
    }
}

void DaemonHost::onClientConnected(QLocalSocket *client)
{
    m_gracefulClosingClients.remove(client);
}

void DaemonHost::onClientDisconnected(QLocalSocket *client)
{
    const bool wasUi = m_uiClients.remove(client);
    m_uiClientPids.remove(client);
    const bool graceful = m_quitting || m_gracefulClosingClients.remove(client);

    if (wasUi && !graceful) {
        qWarning() << "[DaemonHost] UI client disconnected unexpectedly; keeping playback running";
        if (m_uiClients.isEmpty()) {
            if (m_playbackRpc)
                m_playbackRpc->resetSpectrumSubscribers();
            else
                m_spectrumShm.resetSubscribers();
        }
    }

    if (m_uiClients.isEmpty())
        m_heartbeatTimer.stop();
}

void DaemonHost::onRequestReceived(QLocalSocket *client, qint64 id,
                                   const QString &method, const QCborMap &params)
{
    if (!m_server)
        return;

    if (method == IpcMethod::AppHello) {
        handleAppHello(client, id, params);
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
        const QString startupFile = params.value(QStringLiteral("startupFile")).toString().trimmed();
        if (!startupFile.isEmpty())
            playStartupFile(startupFile);
        showUi();
        if (id != 0)
            m_server->sendResponse(client, id, true);
        return;
    }

    if (method == IpcMethod::AppUiClosing) {
        m_gracefulClosingClients.insert(client);
        AppSettings::sync();
        // 托盘提示每个安装周期只弹一次：标记持久化在 AppSettings（每个用户配置环境一次，
        // 重装/升级不重置，清配置才会重弹）；m_trayTipShown 仅作会话内缓存，避免重复读盘。
        // 若日后改成"升级后再提醒一次"，把 key 换成 trayTipShown/<版本号> 并清理旧键即可。
        if (!m_trayTipShown && m_tray && m_tray->available()) {
            m_trayTipShown = true;
            if (!AppSettings::get<bool>(QStringLiteral("App"), "trayTipShown", false)) {
                AppSettings::setValue(QStringLiteral("App"), QStringLiteral("trayTipShown"), true);
                AppSettings::sync(); // 立即落盘，daemon 被强杀也不丢标记
                m_tray->showMessage(QStringLiteral("QueMusic"),
                                    QStringLiteral("已最小化到系统托盘，点击托盘图标可恢复"));
            }
        }
        if (id != 0)
            m_server->sendResponse(client, id, true);
        return;
    }

    if (method == IpcMethod::AppQuitAll) {
        m_gracefulClosingClients.insert(client);
        if (id != 0)
            m_server->sendResponse(client, id, true);
        QMetaObject::invokeMethod(this, &DaemonHost::quitAll, Qt::QueuedConnection);
        return;
    }
}

void DaemonHost::onHeartbeatTick()
{
    if (m_quitting || !m_server || m_uiClients.isEmpty()) {
        m_heartbeatTimer.stop();
        return;
    }

    // 发送轻量保活帧以尽早发现僵死或半关闭的本地套接字；UI 客户端忽略未知事件名
    const QCborMap payload{{QStringLiteral("timestampMs"), QDateTime::currentMSecsSinceEpoch()}};
    for (QLocalSocket *client : std::as_const(m_uiClients)) {
        if (client && !m_gracefulClosingClients.contains(client))
            m_server->sendEvent(client, QStringLiteral("app.heartbeat"), payload);
    }
}
