#include "App.h"

#include "AppSettings.h"
#include "Config.h"
#include "platform/media/MediaSession.h"
#include "Style.h"
#include "SystemTrayManager.h"

#include "audio/AudioEngine.h"
#include "playback/Playback.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QEvent>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>

#if defined(Q_OS_MACOS)
#include "platform/mac/MacAppLifecycle.h"
#endif

namespace {
App *s_instance = nullptr;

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
}

App *App::create(QQmlEngine *engine, QJSEngine *)
{
    if (!s_instance) {
        s_instance = new App(engine);
        QQmlEngine::setObjectOwnership(s_instance, QQmlEngine::CppOwnership);
        s_instance->initTray();
    }
    return s_instance;
}

App *App::instance()
{
    return s_instance;
}

App::App(QQmlEngine *engine)
    : QObject(engine)
    , m_engine(engine)
    , m_component(new QQmlComponent(engine, QUrl(QStringLiteral("qrc:/QueMusic/main.qml")), this))
{
    if (m_component->isError())
        qWarning() << "[App] main.qml:" << m_component->errors();

    m_media = new MediaSession(this);
    connect(m_media, &MediaSession::availableChanged,
            this, &App::mediaControlsAvailableChanged);
    connect(m_media, &MediaSession::enabledChanged,
            this, &App::mediaControlsEnabledChanged);
    connect(m_media, &MediaSession::raiseRequested, this, &App::showMainWindow);
    connect(m_media, &MediaSession::quitRequested, this, &App::quit);

#if defined(Q_OS_MACOS)
    // macOS 原生生命周期（saypick 同款）：NSApp.delegate 换成转发代理——
    // - 点击 Dock 图标（applicationShouldHandleReopen）恢复主窗口。Qt 默认实现
    //   只会把"现有可见窗口"提前台；主窗口收进托盘销毁后点 Dock 无响应。
    // - Cmd+Q / Dock 右键退出 / 系统注销（applicationShouldTerminate）转回
    //   quit() 走优雅退出（保存窗口几何、播放队列，停播放器），而不是 Qt 默认
    //   terminate 直接结束事件循环跳过这些保存。
    if (!MacAppLifecycle::installDelegate(
            [this] {
                if (!m_quitting)
                    showMainWindow();
            },
            [this] { quit(); }))
        qWarning() << "[App] macOS Dock/Cmd+Q 生命周期代理安装失败";
#endif

    QTimer::singleShot(400, this, &App::playStartupFile);

    // 换字体：排队刷新，避免在 QML 赋值调用栈里改界面对象
    auto *style = Style::instance();
    const auto scheduleFontRefresh = [this] {
        QTimer::singleShot(0, this, &App::onGlobalFontChanged);
    };
    connect(style, &Style::globalFontChanged, this, scheduleFontRefresh);
    connect(style, &Style::fontStyleChanged, this, scheduleFontRefresh);
}

App::~App()
{
    if (m_media)
        m_media->shutdown();
}

bool App::mediaControlsAvailable() const
{
    return m_media && m_media->available();
}

bool App::mediaControlsEnabled() const
{
    return m_media && m_media->enabled();
}

void App::setMediaControlsEnabled(bool on)
{
    if (m_media)
        m_media->setEnabled(on);
}

QString App::mediaControlsName() const
{
    return m_media ? m_media->backendName() : QString();
}

void App::requestClose()
{
#if defined(Q_OS_MACOS)
    // macOS：红色关闭按钮收起主窗口到菜单栏托盘并切为 Accessory（撤掉 Dock 图标
    // 与运行圆点，音乐继续播放）；点击菜单栏托盘（或点击固定在 Dock 的图标 / Spotlight
    // 重开，经 MacAppLifecycle reopen 代理）切回 Regular 并恢复主窗口；Cmd+Q 或
    // 托盘「退出」才真正退出。托盘不可用时直接退出，避免失去恢复入口。
    if (trayAvailable()) {
        QTimer::singleShot(0, this, &App::collapseToTray);
        return;
    }
    quit();
#else
    if (Config::instance()->closeToManage() && trayAvailable()) {
        QTimer::singleShot(0, this, &App::collapseToTray);
        return;
    }
    quit();
#endif
}

void App::showMainWindow()
{
    if (m_quitting)
        return;
    if (m_collapsing) {
        m_showPending = true;
        return;
    }
    if (m_window) {
#if defined(Q_OS_MACOS)
        // 主窗口可见即恢复常规应用形态（Dock 图标回归并激活应用）
        MacAppLifecycle::setDockIconVisible(true);
#endif
        if (!m_window->isVisible() || m_window->visibility() == QWindow::Minimized)
            m_window->showNormal();
        m_window->raise();
        m_window->requestActivate();
#if defined(Q_OS_MACOS)
        MacAppLifecycle::activateApplication();
#endif
        return;
    }

    QObject *object = m_component->create();
    m_window = qobject_cast<QQuickWindow *>(object);
    if (!m_window) {
        delete object;
        qWarning() << "[App] main.qml create failed";
        return;
    }
    QQmlEngine::setObjectOwnership(m_window, QQmlEngine::CppOwnership);

    if (!m_pendingGeometry.isEmpty()) {
        m_window->setGeometry(m_pendingGeometry);
        m_pendingGeometry = QRect();
    } else if (Config::instance()->rememberWindow() && Config::instance()->winW() > 0) {
        m_window->setGeometry(Config::instance()->winX(), Config::instance()->winY(),
                              Config::instance()->winW(), Config::instance()->winH());
    }
    m_normalGeometry = m_window->geometry();

    const auto trackGeometry = [this] {
        if (m_window && m_window->visibility() == QWindow::Windowed)
            m_normalGeometry = m_window->geometry();
    };
    connect(m_window, &QWindow::xChanged, this, trackGeometry);
    connect(m_window, &QWindow::yChanged, this, trackGeometry);
    connect(m_window, &QWindow::widthChanged, this, trackGeometry);
    connect(m_window, &QWindow::heightChanged, this, trackGeometry);

#if defined(Q_OS_MACOS)
    // 先切回 Regular 再显示：Accessory 形态下主窗口无法成为关键窗口
    MacAppLifecycle::setDockIconVisible(true);
#endif
    if (m_restoreVisibility == QWindow::Maximized)
        m_window->showMaximized();
    else if (m_restoreVisibility == QWindow::FullScreen)
        m_window->showFullScreen();
    else
        m_window->showNormal();

    m_window->raise();
    m_window->requestActivate();
#if defined(Q_OS_MACOS)
    MacAppLifecycle::activateApplication();
#endif
}

void App::onGlobalFontChanged()
{
    Style::instance()->applyGlobalFont();
    QTimer::singleShot(0, this, &App::reloadUi);
}

void App::reloadUi()
{
    if (!m_window || m_collapsing)
        return;

    saveWindow();
    m_pendingGeometry = m_window->geometry();
    m_restoreVisibility = m_window->visibility();

    QQuickWindow *window = m_window;
    m_window = nullptr;
    window->hide();
    window->releaseResources();
    // 等旧窗口真正销毁后再建新的，避免两棵 QML 树短暂并存
    connect(window, &QObject::destroyed, this, [this] {
        if (!m_quitting)
            QTimer::singleShot(0, this, &App::showMainWindow);
    });
    window->deleteLater();
}

void App::collapseToTray()
{
    if (!m_window || m_collapsing)
        return;

    saveWindow();
    m_restoreVisibility = m_window->visibility();

    QQuickWindow *window = m_window;
    m_window = nullptr;
    m_collapsing = true;
    window->hide();
    window->releaseResources();
    connect(window, &QObject::destroyed, this, [this] {
        m_collapsing = false;
        if (m_showPending) {
            m_showPending = false;
            QTimer::singleShot(0, this, &App::showMainWindow);
            return;
        }
#if defined(Q_OS_MACOS)
        // 主窗口已销毁且托盘常驻：撤掉 macOS Dock 图标与运行圆点（Accessory），
        // 菜单栏托盘成为唯一入口；桌面歌词/迷你播放器等浮窗不受影响。
        if (!m_quitting && !m_window && trayAvailable())
            MacAppLifecycle::setDockIconVisible(false);
#endif
        QTimer::singleShot(0, this, &App::trimMemory);
        QTimer::singleShot(5000, this, [this] {
            if (!m_window && !m_collapsing)
                trimMemory();
        });
    });
    window->deleteLater();

    if (!m_trayTipShown && trayAvailable()) {
        m_trayTipShown = true;
        showTrayMessage(QStringLiteral("QueMusic"),
                        QStringLiteral("已最小化到系统托盘，点击托盘图标可恢复"));
    }
}

void App::quit()
{
    if (m_quitting)
        return;
    m_quitting = true;
    QMetaObject::invokeMethod(this, [this] { finalizeQuit(); }, Qt::QueuedConnection);
}

void App::finalizeQuit()
{
    saveWindow();
    saveLastSong();

    if (m_window) {
        QQuickWindow *window = m_window;
        m_window = nullptr;
        window->hide();
        window->releaseResources();
        window->deleteLater();
    }

    if (Playback *playback = Playback::create(nullptr, nullptr)) {
        if (AudioEngine *engine = playback->player())
            engine->stop();
        playback->saveQueue();
        playback->flush();
    }

    if (m_media)
        m_media->shutdown();
    if (m_tray)
        m_tray->hide();

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::quit();
}

void App::initTray()
{
    m_tray = new SystemTrayManager(this);
    connect(m_tray, &SystemTrayManager::showWindowRequested, this, &App::showMainWindow);
    connect(m_tray, &SystemTrayManager::quitRequested, this, &App::quit);

    Playback *playback = Playback::create(nullptr, nullptr);
    if (!playback)
        return;

    connect(m_tray, &SystemTrayManager::playPauseRequested, playback, &Playback::togglePlay);
    connect(m_tray, &SystemTrayManager::previousRequested, playback, &Playback::previous);
    connect(m_tray, &SystemTrayManager::nextRequested, playback,
            [playback] { playback->next(false); });

    const auto updateTray = [this, playback] {
        const bool hasTrack = !playback->musicHash().isEmpty();
        m_tray->setNowPlaying(hasTrack ? playback->musicTitle() : QString(),
                              hasTrack ? playback->musicArtist() : QString());
        m_tray->setPlaying(playback->inplay());
    };
    connect(playback, &Playback::musicTitleChanged, this, updateTray);
    connect(playback, &Playback::musicArtistChanged, this, updateTray);
    connect(playback, &Playback::musicHashChanged, this, updateTray);
    connect(playback, &Playback::inplayChanged, this, updateTray);
    updateTray();
}

bool App::trayAvailable() const
{
    return m_tray && m_tray->available();
}

void App::showTrayMessage(const QString &title, const QString &body)
{
    if (m_tray)
        m_tray->showMessage(title, body);
}

void App::saveWindow()
{
    Config *config = Config::instance();
    if (!m_window || !config->rememberWindow() || m_normalGeometry.width() <= 0)
        return;

    config->set_winX(m_normalGeometry.x());
    config->set_winY(m_normalGeometry.y());
    config->set_winW(m_normalGeometry.width());
    config->set_winH(m_normalGeometry.height());
}

void App::trimMemory()
{
    m_engine->collectGarbage();
    m_engine->trimComponentCache();
    m_engine->collectGarbage();
}

void App::saveLastSong()
{
    Playback *playback = Playback::create(nullptr, nullptr);
    if (!playback || playback->musicHash().isEmpty())
        return;

    Config *config = Config::instance();
    config->set_lastSongName(playback->musicTitle());
    config->set_lastSongArtist(playback->musicArtist());
    config->set_lastSongCover(playback->player()->urlStr());
    config->set_lastSongHash(playback->musicHash());
    config->set_lastSongSource(playback->musicSource());
}

void App::playStartupFile()
{
    const QStringList args = QCoreApplication::arguments();
    QString file;
    for (int i = 1; i < args.size(); ++i) {
        const QString arg = args.at(i).trimmed();
        if (arg.isEmpty() || arg.startsWith(QLatin1Char('-')))
            continue;
        const QString suffix = QFileInfo(arg).suffix().toLower();
        if (audioExtensions().contains(suffix)) {
            file = arg;
            break;
        }
    }
    if (file.isEmpty())
        return;

    const QString name = QUrl::fromPercentEncoding(QFileInfo(file).fileName().toUtf8());
    Playback *playback = Playback::create(nullptr, nullptr);
    if (playback)
        playback->playLocalSong(file, name);
}
