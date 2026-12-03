// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "SystemTrayManager.h"

#include "Config.h"
#if defined(Q_OS_MACOS)
#include "platform/mac/MacTrayMenu.h"
#endif

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QCursor>
#include <QIcon>
#include <QMenu>
#include <QSize>
#include <QStyle>
#include <QSystemTrayIcon>

namespace {

QIcon trayIcon()
{
    QApplication *app = qobject_cast<QApplication *>(QCoreApplication::instance());
    if (!app)
        return {};

    QIcon icon = app->windowIcon();
    if (!icon.isNull() && !icon.pixmap(QSize(16, 16)).isNull())
        return icon;

    icon = QIcon::fromTheme(QStringLiteral("io.github.BroNekoX.QueMusic"));
    return icon.isNull() ? app->style()->standardIcon(QStyle::SP_DesktopIcon) : icon;
}

}

SystemTrayManager::SystemTrayManager(QObject *parent)
    : QObject(parent)
    , m_tray(new QSystemTrayIcon(this))
    , m_menu(new QMenu())
{
    QAction *showAction = m_menu->addAction(QStringLiteral("显示主界面"));
    connect(showAction, &QAction::triggered, this, &SystemTrayManager::showWindowRequested);

    m_nowPlayingAction = m_menu->addAction(QString());
    m_nowPlayingAction->setEnabled(false);
    m_nowPlayingAction->setVisible(false);

    m_menu->addSeparator();

    m_playAction = m_menu->addAction(QStringLiteral("播放"));
    connect(m_playAction, &QAction::triggered, this, &SystemTrayManager::playPauseRequested);

    QAction *previousAction = m_menu->addAction(QStringLiteral("上一首"));
    connect(previousAction, &QAction::triggered, this, &SystemTrayManager::previousRequested);

    QAction *nextAction = m_menu->addAction(QStringLiteral("下一首"));
    connect(nextAction, &QAction::triggered, this, &SystemTrayManager::nextRequested);

    m_menu->addSeparator();

    QAction *quitAction = m_menu->addAction(QStringLiteral("退出 QueMusic"));
    connect(quitAction, &QAction::triggered, this, &SystemTrayManager::quitRequested);

#if defined(Q_OS_MACOS)
    // macOS 上 Qt 把常驻菜单映射为 NSStatusItem.menu：左键也会弹出菜单（与左键
    // 行为设置冲突）。这里不常驻菜单，由 showTrayMenu() 在弹出时临时挂载。
#else
    m_tray->setContextMenu(m_menu);
#endif
    m_tray->setIcon(trayIcon());
    updateToolTip();

    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
#if defined(Q_OS_MACOS)
        // 临时挂载的菜单开始跟踪时会再次触发激活；忽略这次回声。
        if (m_tray->contextMenu())
            return;
        if (reason == QSystemTrayIcon::Context) {
            showTrayMenu();
            return;
        }
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
            dispatchLeftClick();
#else
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
            dispatchLeftClick();
        // Windows/Linux：右键菜单由平台按 setContextMenu 原生展示，
        // 这里不处理 Context，避免重复弹菜单。
#endif
    });

    if (available())
        m_tray->show();
    else
        qWarning() << "[系统托盘] 当前平台不支持系统托盘，关闭窗口将直接退出";
}

SystemTrayManager::~SystemTrayManager()
{
    m_tray->hide();
    m_tray->setContextMenu(nullptr);
    delete m_menu;
}

bool SystemTrayManager::available() const
{
    return QSystemTrayIcon::isSystemTrayAvailable();
}

// 按设置分发托盘左键/双击动作：0=打开托盘菜单、1=打开主窗口（默认）、
// 2=播放/暂停。每次点击时实时读取 Config，设置改动即时生效。
void SystemTrayManager::dispatchLeftClick()
{
    switch (Config::instance()->trayLeftClickAction()) {
    case 0:
        showTrayMenu();
        break;
    case 2:
        emit playPauseRequested();
        break;
    default:
        emit showWindowRequested();
        break;
    }
}

void SystemTrayManager::showTrayMenu()
{
    if (!m_menu)
        return;
#if defined(Q_OS_MACOS)
    // 优先借状态栏按钮呈现原生下拉；无法定位按钮时退回 QMenu::popup。
    if (MacTrayMenu::showTrayContextMenu(m_tray, m_menu))
        return;
#endif
    m_menu->popup(QCursor::pos());
}

void SystemTrayManager::hide()
{
    m_tray->hide();
}

void SystemTrayManager::showMessage(const QString &title, const QString &body)
{
    if (m_tray->isVisible())
        m_tray->showMessage(title, body, QSystemTrayIcon::Information, 4000);
}

void SystemTrayManager::setNowPlaying(const QString &title, const QString &artist)
{
    const QString text = artist.isEmpty() ? title : title + QStringLiteral(" - ") + artist;
    if (m_nowPlaying == text)
        return;

    m_nowPlaying = text;
    m_nowPlayingAction->setText(text.isEmpty() ? QString() : QStringLiteral("正在播放：") + text);
    m_nowPlayingAction->setVisible(!text.isEmpty());
    updateToolTip();
}

void SystemTrayManager::setPlaying(bool playing)
{
    if (m_playing == playing)
        return;

    m_playing = playing;
    m_playAction->setText(playing ? QStringLiteral("暂停") : QStringLiteral("播放"));
}

void SystemTrayManager::updateToolTip()
{
    QString tip = m_title;
    if (!m_nowPlaying.isEmpty())
        tip += QLatin1Char('\n') + m_nowPlaying;
    m_tray->setToolTip(tip);
}
