// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include "DesktopWidgetTheme.h"

#include <QObject>
#include <QPointer>

class DesktopLyricsWindow;
class DesktopMiniPlayerWindow;

// 桌面部件生命周期控制器：统一管理桌面歌词（DesktopLyricsWindow）与
// 小窗播放器（DesktopMiniPlayerWindow）两个独立原生悬浮窗的创建、样式同步与销毁。
// - 监听 Config::desktopLyricsOn / desktopMiniPlayerOn 开关（支持两窗并存）；
// - 打开即创建并注入当前调色板，关闭即 hide + deleteLater 销毁不留缓存；
// - 响应系统深浅色变更及外部 reloadStyle() 实时刷新全部存活部件。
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
