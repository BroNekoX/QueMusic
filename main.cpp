// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// Portions based on QWindowKit example code:
// Copyright (C) 2023-2024 Stdware Collections (https://www.github.com/stdware)
// Copyright (C) 2021-2023 wangwenx190 (Yuhang Zhao)
#include <QApplication>
#include <QCborMap>
#include <QColor>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QIcon>
#include <QList>
#include <QLocalSocket>
#include <QLockFile>
#include <QMetaObject>
#include <QMetaType>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVersionNumber>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickWindow>
#include "cpp/AccountManager.h"
#include "cpp/LogManager.h"
#include "widgets/App.h"
#include "widgets/AppFont.h"
#include "widgets/Config.h"
#include "widgets/Style.h"
#include "widgets/AppSettings.h"
#include "desktopwidgets/DesktopWidgetsController.h"
#include "cpp/platform/WindowsAppIdentity.h"
#include "cpp/playback/Playback.h"
#include "cpp/daemon/DaemonHost.h"
#include "cpp/daemon/ProcessMode.h"
#include "cpp/ipc/IpcClient.h"
#include "cpp/ipc/IpcProtocol.h"
#include "cpp/webdav/WebDavStore.h"
#include "api/MusicApiService.h"
#include <QWKQuick/qwkquickglobal.h>

#if defined(Q_OS_MACOS)
#include "cpp/platform/mac/MacAppLifecycle.h"
#include <mach-o/dyld.h>
#include <vector>
#elif defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

extern void qml_register_types_QueMusic();

// 渲染相关开关必须早于 QApplication
static void applyRenderOptions(const QString &configPath)
{
    const Config::RenderOptions options = Config::readRenderOptions(configPath);
    switch (options.gpuRenderMode) {
    case 1: qputenv("QSG_RHI_BACKEND", "opengl"); break;
    case 2: qputenv("QSG_RHI_BACKEND", "vulkan"); break;
    case 3: qputenv("QT_QUICK_BACKEND", "software"); break;
    }
    if (options.timerAnimator)
        qputenv("QSG_NO_VSYNC", "1");
    if (!options.qmlAnimator)
        qputenv("QSG_USE_SIMPLE_ANIMATION_DRIVER", "1");

}

static void applyCoreMetadata(QCoreApplication &application)
{
    application.setOrganizationName(QStringLiteral("BroNekoX"));
    application.setOrganizationDomain(QStringLiteral("com.bronekox.quemusic"));
    application.setApplicationName(QStringLiteral("QueMusic"));
    // 版本号由 CMake 注入（QUEMUSIC_VERSION 宏，来源于 CMakeLists 的 project VERSION），不再手写
    application.setApplicationVersion(QStringLiteral(QUEMUSIC_VERSION));
}

static void setupApplicationMetadata(QApplication &application)
{
    applyCoreMetadata(application);
    // QIcon 只识别 ":/xxx" 资源路径（"qrc:/xxx" 会加载失败）
#if defined(Q_OS_WIN)
    application.setWindowIcon(QIcon(QStringLiteral(":/QueMusic/resources/icon.ico")));
#elif defined(Q_OS_MACOS)
    // Dock 图标双轨策略（画布生成与规范依据见 packaging/make-icons.py）：
    // - bundle 内运行且 macOS 26+：不设置 windowIcon。Qt 的 Cocoa 插件会把
    //   windowIcon 覆盖到 NSApp 上，把 bundle 里 icon.icns（modern 全出血样式）
    //   顶掉，全出血图又被系统放大一圈——这正是"图标大一圈 + 启动先闪通用
    //   图标"的根因。交给系统渲染 bundle 图标即可。
    // - macOS 15 及更早：系统不会自动裁圆角，设置 legacy 留白圆角画布兜底；
    //   26+ 的未打包开发运行则用 modern 画布，系统会裁成标准 squircle。
    const bool bundled = QCoreApplication::applicationDirPath()
                             .endsWith(QLatin1String("/Contents/MacOS"));
    const bool macOS26Plus = QSysInfo::productVersion()
                                 .section(u'.', 0, 0)
                                 .toInt() >= 26;
    if (!bundled || !macOS26Plus) {
        const QString iconPath = macOS26Plus
            ? QStringLiteral(":/QueMusic/resources/app/icon-macos-canvas-modern.png")
            : QStringLiteral(":/QueMusic/resources/app/icon-macos-canvas-legacy.png");
        application.setWindowIcon(QIcon(iconPath));
    }
#else
    application.setWindowIcon(QIcon(QStringLiteral(":/QueMusic/resources/icon.png")));
#endif
    // Wayland app_id / Flatpak / 桌面集成：必须与 .desktop 文件名、AppStream <id> 一致
    application.setDesktopFileName(QStringLiteral("io.github.BroNekoX.QueMusic"));
}

static QString currentExecutablePath(const char *argv0)
{
#if defined(Q_OS_MACOS)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::vector<char> buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            const QString raw = QFile::decodeName(buf.data());
            const QString canonical = QFileInfo(raw).canonicalFilePath();
            return canonical.isEmpty() ? raw : canonical;
        }
    }
#elif defined(Q_OS_WIN)
    wchar_t buf[32768];
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len > 0 && len < std::size(buf))
        return QString::fromWCharArray(buf, static_cast<int>(len));
#elif defined(Q_OS_LINUX)
    const QString target = QFileInfo(QStringLiteral("/proc/self/exe")).symLinkTarget();
    if (!target.isEmpty())
        return target;
#endif
    return argv0 ? QFileInfo(QString::fromLocal8Bit(argv0)).absoluteFilePath() : QString();
}

static bool probeDaemonAlive(const QString &serverName, int timeoutMs = 150)
{
    QLocalSocket probe;
    probe.connectToServer(serverName, QIODevice::ReadWrite);
    const bool ok = probe.waitForConnected(timeoutMs);
    probe.abort();
    return ok;
}

static bool sendShowMainWindowToDaemon(const QString &serverName,
                                       const QString &startupFile,
                                       int connectTimeoutMs = 150,
                                       int replyTimeoutMs = 2000)
{
    QLocalSocket socket;
    socket.connectToServer(serverName, QIODevice::ReadWrite);
    if (!socket.waitForConnected(connectTimeoutMs)) {
        socket.abort();
        return false;
    }

    QCborMap params;
    if (!startupFile.isEmpty())
        params.insert(QStringLiteral("startupFile"), startupFile);

    constexpr qint64 kReqId = 1;
    const QByteArray frame = encodeFrame(makeRequest(kReqId, IpcMethod::AppShowMainWindow, params));
    if (!frame.isEmpty()) {
        socket.write(frame);
        socket.flush();
        socket.waitForBytesWritten(500);

        QByteArray readBuf;
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < replyTimeoutMs) {
            const int remaining = static_cast<int>(replyTimeoutMs - timer.elapsed());
            if (remaining <= 0)
                break;
            if (socket.bytesAvailable() == 0 && !socket.waitForReadyRead(remaining))
                break;
            readBuf.append(socket.readAll());
            while (true) {
                QCborMap msg;
                bool protoErr = false;
                if (!tryDecodeFrame(readBuf, msg, &protoErr))
                    break;
                if (msg.value(IpcField::Type).toString() == IpcType::Response
                    && msg.value(IpcField::Id).toInteger(0) == kReqId) {
                    socket.disconnectFromServer();
                    return true;
                }
            }
        }
    }

    socket.disconnectFromServer();
    return true;
}

enum class DaemonEnsureResult {
    LaunchUi,
    ForwardedToExisting,
    Failed,
};

static DaemonEnsureResult ensureDaemonRunning(const QString &exePath,
                                              const QString &startupFile,
                                              bool forceUiMode)
{
    const QString serverName = ipcServerName();

    if (!forceUiMode) {
        if (sendShowMainWindowToDaemon(serverName, startupFile, 150, 2000))
            return DaemonEnsureResult::ForwardedToExisting;
    } else if (probeDaemonAlive(serverName, 150)) {
        return DaemonEnsureResult::LaunchUi;
    }

    // 使用短生命周期文件锁避免双击连点同时拉起两个 Daemon
    const QString tag = QString::fromLatin1(
        QCryptographicHash::hash(serverName.toUtf8(), QCryptographicHash::Sha256).toHex().left(12));
    QLockFile lock(QDir::tempPath() + QStringLiteral("/quemusic-daemon-launch-") + tag
                   + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(3000) && lock.error() == QLockFile::LockFailedError) {
        // 另一个实例正在拉起 daemon：等它就绪后交给它处理，避免再起一个 daemon
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed() < 4000) {
            if (!forceUiMode && sendShowMainWindowToDaemon(serverName, startupFile, 100, 500))
                return DaemonEnsureResult::ForwardedToExisting;
            if (probeDaemonAlive(serverName, 50))
                return forceUiMode ? DaemonEnsureResult::LaunchUi : DaemonEnsureResult::ForwardedToExisting;
            QThread::msleep(25);
        }
        qWarning() << "[Launcher] Timed out waiting for concurrent launch lock:" << lock.fileName();
    }
    // 锁文件不可写等非竞争原因：退回原来的互斥保护（IpcServer::start 仍会拒绝第二个 daemon）
    if (!lock.isLocked() && lock.error() != QLockFile::LockFailedError)
        qWarning() << "[Launcher] Launch lock unavailable:" << lock.fileName() << int(lock.error());

    // 拿到锁后复检一次：另一个并发启动实例可能刚刚把 Daemon 拉起
    if (!forceUiMode) {
        if (sendShowMainWindowToDaemon(serverName, startupFile, 150, 2000))
            return DaemonEnsureResult::ForwardedToExisting;
    } else if (probeDaemonAlive(serverName, 150)) {
        return DaemonEnsureResult::LaunchUi;
    }

    // 当前启动器会自行初始化首个 UI。后台在 AppHello 前也需要合并并发唤起。
    if (exePath.isEmpty() || !QProcess::startDetached(exePath, {QStringLiteral("--daemon"),
                                                               QStringLiteral("--initial-ui-pending")})) {
        qWarning() << "[Launcher] Failed to start daemon process:" << exePath;
        return DaemonEnsureResult::Failed;
    }

    QElapsedTimer waitTimer;
    waitTimer.start();
    while (waitTimer.elapsed() < 4000) {
        if (probeDaemonAlive(serverName, 50))
            return DaemonEnsureResult::LaunchUi;
        QThread::msleep(25);
    }

    qWarning() << "[Launcher] Timed out waiting for daemon IPC socket:" << serverName;
    return DaemonEnsureResult::Failed;
}

static int runSingleProcess(int argc, char *argv[])
{
    setProcessMode(ProcessMode::SingleProcess);

    // AppUserModelID 必须早于 UI；注册表/快捷方式延后到事件循环
    WindowsAppIdentity::applyProcessIdentity();

    const QString configPath = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    applyRenderOptions(configPath);

    QApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
    QApplication application(argc, argv);   // 原生托盘/菜单依赖 QtWidgets
    application.setQuitOnLastWindowClosed(false);

    QQuickWindow::setDefaultAlphaBuffer(true);
    setupApplicationMetadata(application);

    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, configPath);

    QQmlEngine engine;
    qml_register_types_QueMusic();   // 注册 QML_ELEMENT 类型（qrc 资源也可用了）
    engine.addImportPath(QStringLiteral("qrc:/"));

    // 必须在任何 QML Text 创建之前应用：Text 只在构造时继承应用字体
    Style::instance()->applyGlobalFont();

    LogManager::create(&engine, &engine);   // 日志单例：接管 Qt 消息，写入安装目录/logs
    AccountManager *accountManager = AccountManager::create(&engine, &engine);   // 账号单例

    MusicApiService::setSharedAccountManager(accountManager);   // 在线音乐 API 单例
    MusicApiService::create(nullptr, nullptr);
    Playback::create(nullptr, nullptr);

    auto *desktopWidgets = new DesktopWidgetsController(&application);
    auto *style = Style::instance();
    const auto reloadDesktopStyle = [desktopWidgets] { desktopWidgets->reloadStyle(); };
    QObject::connect(style, &Style::themeChanged, desktopWidgets, reloadDesktopStyle);
    QObject::connect(style, &Style::colorChanged, desktopWidgets, reloadDesktopStyle);
    QObject::connect(style, &Style::colorListChanged, desktopWidgets, reloadDesktopStyle);
    QObject::connect(style, &Style::colorStyleChanged, desktopWidgets, reloadDesktopStyle);
    QObject::connect(style, &Style::fontFamilyChanged, desktopWidgets, reloadDesktopStyle);
    QObject::connect(style, &Style::textWidthChanged, desktopWidgets, reloadDesktopStyle);
    QObject::connect(style, &Style::globalFontChanged, desktopWidgets, reloadDesktopStyle);
    QObject::connect(style, &Style::fontStyleChanged, desktopWidgets, reloadDesktopStyle);

    // 注入 QML 上下文属性（各单例定义见 cpp/AppModels.h）
    engine.rootContext()->setContextProperty(QStringLiteral("configDir"), configPath);

    QWK::registerTypes(&engine);
    App::create(&engine, nullptr);
    App::instance()->showMainWindow();

    // 首次运行才写注册表/快捷方式
    QTimer::singleShot(0, &application, [] { WindowsAppIdentity::ensureShellIntegration(); });

    const int exitCode = application.exec();
    AppSettings::sync();
    // 服务挂在 QCoreApplication 下，析构晚于 engine，不能手动 delete
    return exitCode;
}

static int runDaemon(int argc, char *argv[], bool initialUiPending)
{
    setProcessMode(ProcessMode::Daemon);
    WindowsAppIdentity::applyProcessIdentity();

    QApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
    QApplication application(argc, argv);
    application.setQuitOnLastWindowClosed(false);
    setupApplicationMetadata(application);

    const QString configPath = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, configPath);

    // Daemon 不构造 Style 单例；在任何 QSettings/AppSettings 读盘之前注册 QList<QColor>，
    // 防止 QVariant::load 报 unknown user type 并在 sync() 时将 Style/colorList 写坏为 @Invalid()
    qRegisterMetaType<QList<QColor>>("QList<QColor>");
    AppFont::apply(AppSettings::get<int>(QStringLiteral("Style"), "globalFont", 1),
                   AppSettings::get<QString>(QStringLiteral("Style"), "fontStyle", QString()));

#if defined(Q_OS_MACOS)
    // Daemon 进程绝不显示 Dock 图标与运行圆点，仅以菜单栏托盘常驻
    MacAppLifecycle::setDockIconVisible(false);
#endif

    LogManager::create(nullptr, nullptr);

    int exitCode = 0;
    {
        DaemonHost host;
        if (!host.start(initialUiPending))
            return 0;

#if defined(Q_OS_MACOS)
        MacAppLifecycle::installDelegate(
            [&host] { host.showUi(); },
            [&host] { QMetaObject::invokeMethod(&host, &DaemonHost::quitAll, Qt::QueuedConnection); });
#endif

        exitCode = application.exec();
    }

    AppSettings::sync();
    delete MusicApiService::instance();
    return exitCode;
}

static int runUiClient(int argc, char *argv[], const LaunchOptions &launch)
{
    setProcessMode(ProcessMode::UiClient);
    WindowsAppIdentity::applyProcessIdentity();

    const QString configPath = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    applyRenderOptions(configPath);

    QApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
    QApplication application(argc, argv);
    application.setQuitOnLastWindowClosed(false);

    QQuickWindow::setDefaultAlphaBuffer(true);
    setupApplicationMetadata(application);

    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, configPath);

    QQmlEngine engine;
    qml_register_types_QueMusic();
    engine.addImportPath(QStringLiteral("qrc:/"));

    // 必须在任何 QML Text 创建之前应用：Text 只在构造时继承应用字体
    Style::instance()->applyGlobalFont();

    // 在连接 IPC 之前预创建所有 UI 单例，保证各远程代理先订阅 IpcClient::eventReceived
    LogManager::create(&engine, &engine);
    Config::create(&engine, &engine);
    AccountManager *accountManager = AccountManager::create(&engine, &engine);
    MusicApiService::setSharedAccountManager(accountManager);
    MusicApiService::create(nullptr, nullptr);
    WebDavStore::create(nullptr, nullptr);
    Playback::create(nullptr, nullptr);
    engine.rootContext()->setContextProperty(QStringLiteral("configDir"), configPath);

    QWK::registerTypes(&engine);
    App::create(&engine, nullptr);

    const QString serverName = ipcServerName();
    bool connected = false;
    QElapsedTimer connectClock;
    connectClock.start();
    while (!connected && connectClock.elapsed() < 3000) {
        if (IpcClient::instance()->connectToServer(serverName, 500)) {
            connected = true;
            break;
        }
        QThread::msleep(30);
    }
    if (!connected) {
        qWarning() << "[UI] Failed to connect to daemon IPC server:" << serverName;
        delete MusicApiService::instance();
        return 1;
    }

    const auto hello = IpcClient::instance()->call(
        IpcMethod::AppHello,
        {
            {QStringLiteral("version"), kProtocolVersion},
            {QStringLiteral("pid"), QCoreApplication::applicationPid()}
        },
        3000);
    if (!hello.ok) {
        qWarning() << "[UI] AppHello handshake failed:" << hello.error;
        delete MusicApiService::instance();
        return 1;
    }

    App::instance()->applyHelloPayload(hello.payload);
    // 消费随 AppHello 到达的全量初始快照，确保 main.qml 实例化前所有单例状态已水合
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);

    if (!launch.startupFile.isEmpty()) {
        const QFileInfo fi(launch.startupFile);
        const QString name = QUrl::fromPercentEncoding(fi.fileName().toUtf8());
        IpcClient::instance()->notify(IpcMethod::PlaybackPlayLocalSong, {
            {QStringLiteral("path"), launch.startupFile},
            {QStringLiteral("name"), name}
        });
    }

    App::instance()->showMainWindow();

    // 首次运行才写注册表/快捷方式
    QTimer::singleShot(0, &application, [] { WindowsAppIdentity::ensureShellIntegration(); });

    const int exitCode = application.exec();
    // UiClient 不调用 AppSettings::sync()，避免覆盖 Daemon 独占写入的 QueMusic.ini
    qInfo() << "[UI][生命周期] 事件循环已退出 code=" << exitCode << "，进程即将结束";
    delete MusicApiService::instance();
    return exitCode;
}

int main(int argc, char *argv[])
{
    const LaunchOptions launch = parseLaunchOptions(argc, argv);

    if (launch.ipcSelfTest) {
        QCoreApplication app(argc, argv);
        applyCoreMetadata(app);
        const bool ok = runIpcSelfTest();
        qInfo().noquote() << "[ipc-self-test]" << (ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }

    if (launch.selfCheck) {
        setProcessMode(ProcessMode::SingleProcess);
        QCoreApplication app(argc, argv);
        applyCoreMetadata(app);

        MusicApiService *api = MusicApiService::create(nullptr, nullptr);
        const QVariantMap report = api->selfCheck();
        const bool ok = report.value(QStringLiteral("ok")).toBool();
        qInfo().noquote() << "[self-check]" << (ok ? "PASS" : "FAIL")
                          << "passed=" << report.value(QStringLiteral("passed")).toInt()
                          << "failed=" << report.value(QStringLiteral("failed")).toInt()
                          << "elapsed=" << report.value(QStringLiteral("elapsedMs")).toInt()
                          << "ms";
        const QStringList issues = report.value(QStringLiteral("issues")).toStringList();
        for (const QString &issue : issues)
            qWarning().noquote() << "[self-check]" << issue;
        delete api;
        return ok ? 0 : 1;
    }

    if (launch.singleProcess) {
        if (probeDaemonAlive(ipcServerName(), 150)) {
            qWarning() << "[Launcher] Daemon is already running; refusing --single-process to avoid two hosts";
            return 1;
        }
        return runSingleProcess(argc, argv);
    }

    if (launch.daemon)
        return runDaemon(argc, argv, launch.initialUiPending);

    const QString exePath = currentExecutablePath(argc > 0 ? argv[0] : nullptr);
    const DaemonEnsureResult ensured = ensureDaemonRunning(exePath, launch.startupFile, launch.ui);
    if (ensured == DaemonEnsureResult::ForwardedToExisting)
        return 0;
    if (ensured == DaemonEnsureResult::Failed)
        return 1;

    return runUiClient(argc, argv, launch);
}
