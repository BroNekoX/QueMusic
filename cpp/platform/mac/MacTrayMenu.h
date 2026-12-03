// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#pragma once

#include <QtGlobal>

class QMenu;
class QSystemTrayIcon;

namespace MacTrayMenu
{
// 以原生下拉形式弹出托盘菜单（saypick 同款）：Qt 把常驻 setContextMenu 映射为
// NSStatusItem.menu，会接管状态栏按钮的全部点击（左键也弹菜单，activated 不再
// 触发），因此托盘不常驻菜单，改为在弹出瞬间临时挂载。定位当前状态栏按钮后，
// 借 mainRunLoop 在按钮鼠标跟踪循环结束后挂载菜单并 performClick 呈现原生下拉，
// 结束后立即卸载；无法定位按钮时返回 false，由调用方回退 QMenu::popup。
bool showTrayContextMenu(QSystemTrayIcon *trayIcon, QMenu *menu);
} // namespace MacTrayMenu
