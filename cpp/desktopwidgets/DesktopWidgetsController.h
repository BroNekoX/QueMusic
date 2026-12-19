// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include "DesktopWidgetTheme.h"

#include <QObject>
#include <QPointer>

class DesktopLyricsWindow;
class DesktopMiniPlayerWindow;

// 管理桌面歌词与小窗两个原生悬浮窗的创建、调色板同步与销毁（Config 开关控制，可并存）。
class DesktopWidgetsController : public QObject
{
    Q_OBJECT

public:
    explicit DesktopWidgetsController(QObject *parent = nullptr);
    ~DesktopWidgetsController() override;

    static DesktopWidgetsController *instance();

    // 重新读取 Style 分组配置与系统色板，并同步到全部存活桌面部件
    void reloadStyle();

    // 退出收尾：销毁全部存活桌面部件窗口（不改写 Config 中的开关状态）
    void shutdownAll();

private:
    void syncDesktopLyrics();
    void syncMiniPlayer();

    static DesktopWidgetsController *s_instance;

    DesktopWidgetPalette m_palette;
    QPointer<DesktopLyricsWindow> m_lyrics;
    QPointer<DesktopMiniPlayerWindow> m_mini;
};
