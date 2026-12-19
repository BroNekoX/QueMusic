// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "DesktopWidgetsController.h"

#include "Config.h"
#include "DesktopLyricsWindow.h"
#include "DesktopMiniPlayerWindow.h"
#include "daemon/ProcessMode.h"

#include <QGuiApplication>
#include <QStyleHints>

DesktopWidgetsController *DesktopWidgetsController::s_instance = nullptr;

namespace {

template <typename WindowType>
void syncWidgetOnSwitch(QPointer<WindowType> &window, bool on,
                        const DesktopWidgetPalette &palette)
{
    if (on) {
        if (window) {
            window->applyPalette(palette);
            window->show();
            return;
        }
        window = new WindowType(nullptr);
        window->applyPalette(palette);
        window->show();
    } else if (window) {
        window->hide();
        window->deleteLater();
        window = nullptr;
    }
}

} // namespace

DesktopWidgetsController::DesktopWidgetsController(QObject *parent)
    : QObject(parent)
{
    s_instance = this;

    if (isDaemon())
        DesktopWidgetTheme::applyDaemonGlobalFont();
    m_palette = DesktopWidgetTheme::loadPalette();

    if (QStyleHints *hints = QGuiApplication::styleHints()) {
        connect(hints, &QStyleHints::colorSchemeChanged,
                this, &DesktopWidgetsController::reloadStyle);
    }

    if (Config *config = Config::instance()) {
        connect(config, &Config::desktopLyricsOnChanged,
                this, &DesktopWidgetsController::syncDesktopLyrics);
        connect(config, &Config::desktopMiniPlayerOnChanged,
                this, &DesktopWidgetsController::syncMiniPlayer);

        // 首次同步当前开关值（支持桌面歌词与小窗播放器同时开启并存）
        syncDesktopLyrics();
        syncMiniPlayer();
    }
}

DesktopWidgetsController::~DesktopWidgetsController()
{
    shutdownAll();
    if (s_instance == this)
        s_instance = nullptr;
}

DesktopWidgetsController *DesktopWidgetsController::instance()
{
    return s_instance;
}

void DesktopWidgetsController::reloadStyle()
{
    if (isDaemon())
        DesktopWidgetTheme::applyDaemonGlobalFont();

    m_palette = DesktopWidgetTheme::loadPalette();
    if (m_lyrics)
        m_lyrics->applyPalette(m_palette);
    if (m_mini)
        m_mini->applyPalette(m_palette);
}

void DesktopWidgetsController::shutdownAll()
{
    syncWidgetOnSwitch(m_lyrics, false, m_palette);
    syncWidgetOnSwitch(m_mini, false, m_palette);
}

void DesktopWidgetsController::syncDesktopLyrics()
{
    const Config *config = Config::instance();
    syncWidgetOnSwitch(m_lyrics, config && config->desktopLyricsOn(), m_palette);
}

void DesktopWidgetsController::syncMiniPlayer()
{
    const Config *config = Config::instance();
    syncWidgetOnSwitch(m_mini, config && config->desktopMiniPlayerOn(), m_palette);
}
