// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include <QColor>
#include <QString>

// 桌面部件共享调色板：由 Style 分组设置与系统明暗色共同计算，
// 供桌面歌词与桌面小窗播放器在单进程 / Daemon 模式下零 QML 依赖实时同步主题。
struct DesktopWidgetPalette
{
    bool dark = false;
    QColor themeColor = QColor(0x34, 0x81, 0xfa);           // 强调色（默认 #3481fa）
    QColor cardColor = QColor(0xfd, 0xfd, 0xff);            // 小窗底色
    QColor cardBorder = QColor(0xe9, 0xe9, 0xee);           // 小窗边框
    QColor titleColor = QColor(0x1d, 0x1d, 0x1f);           // 主文字
    QColor textColor = QColor(0x5e, 0x5e, 0x61);            // 次文字/歌手/时间/图标
    QColor grooveColor = QColor(0xf3, 0xf5, 0xf8);          // 进度槽
    QColor playButtonBg = QColor(0xf3, 0xf5, 0xf8, 0xb8);   // 播放键圆底
    QColor hoverColor = QColor(0x00, 0x00, 0x00, 0x0a);     // 普通按钮悬停
    QColor closeHoverColor = QColor(0xff, 0x66, 0x66, 0x66);// 关闭键悬停（#66ff6666）
    QString lyricFontFamily;                                // 用户 Style/fontFamily（空则跟随应用字体）
    int lyricFontWeight = 600;                              // 用户 Style/textWidth（100..900）

    bool operator==(const DesktopWidgetPalette &) const = default;
};

namespace DesktopWidgetTheme {

// 从 AppSettings("Style") 与系统深浅色加载并计算当前调色板（对齐 components/Options.qml）
DesktopWidgetPalette loadPalette();

// Daemon 进程专用：从 AppSettings("Style") 同步 globalFont / fontStyle 到 QGuiApplication
void applyDaemonGlobalFont();

// 加载并缓存 feather 图标字体族名（回退 "feather"）
QString iconFontFamily();

} // namespace DesktopWidgetTheme
