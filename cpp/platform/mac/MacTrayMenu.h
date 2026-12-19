// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#pragma once

#include <QtGlobal>

class QMenu;
class QSystemTrayIcon;

namespace MacTrayMenu
{
// 托盘不常驻 NSStatusItem.menu（会接管全部点击）；弹出时临时挂载菜单，在按钮鼠标跟踪循环
// 结束后 performClick，再卸载。定位不到按钮返回 false，由调用方回退 QMenu::popup。
bool showTrayContextMenu(QSystemTrayIcon *trayIcon, QMenu *menu);

// 把托盘状态栏按钮的 NSImage 标记为 macOS template：单色图随系统深浅色模式
// 自动反色。Qt 每次设置图标都会重置该标记，需在 setIcon 之后调用；NSStatusItem
// 尚未创建或非 cocoa 平台时返回 false，调用方稍后重试即可。
bool applyTemplateImage(QSystemTrayIcon *trayIcon);
} // namespace MacTrayMenu
