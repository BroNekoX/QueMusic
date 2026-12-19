// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#pragma once

#include <cstdint>
#include <functional>

namespace MacAppLifecycle
{
// 安装 macOS NSApplicationDelegate 代理：
// - 点击程序坞图标（applicationShouldHandleReopen:hasVisibleWindows:）回调 reopen 恢复主窗口
// - Cmd+Q / 程序坞退出（applicationShouldTerminate:）回调 quit 走应用优雅退出流程
// 其余委托方法原样转发给 Qt 原有 delegate。
bool installDelegate(std::function<void()> reopen, std::function<void()> quit);

// Dock 图标与运行圆点可见性（saypick 同款，Regular ↔ Accessory 动态切换）：
// - visible=true：NSApplicationActivationPolicyRegular——恢复 Dock 图标与运行圆点，
//   并在应用未激活时主动激活（须在显示主窗口之前调用，否则 Accessory 形态的窗口
//   无法成为关键窗口；策略未变也不早退，确保后台拉起的应用也能可靠激活）。
// - visible=false：NSApplicationActivationPolicyAccessory——隐藏 Dock 图标与运行圆点，
//   仅保留菜单栏托盘图标（须在主窗口销毁之后且托盘可用时调用；未来 --daemon 模式也可
//   在启动阶段直接调用）。
bool setDockIconVisible(bool visible);

// 激活应用（从后台 / 托盘 / 程序坞恢复主窗口时把窗口可靠带到前台）
void activateApplication();

// 向 NSApp 投递合成 ApplicationDefined 事件以唤醒 -[NSApplication run]：
// 在无窗口 Accessory 进程里从 CFRunLoopSource（如 IPC / QTimer / QueuedConnection）调用
// QCoreApplication::quit()/exit() 时，AppKit 的 [NSApp stop:] 只有在消费一个 NSEvent 后才退出。
void wakeEventLoop();

// 配置悬浮桌面部件对应的 macOS NSWindow：
// - hidesOnDeactivate = NO：确保 Accessory 形态的 Daemon 进程失焦时不隐藏 Qt::Tool 悬浮窗
// - hasShadow：桌面歌词关闭原生阴影以避免 WindowServer 产生模糊重影
// - level：按需置顶（NSFloatingWindowLevel）或普通层级（NSNormalWindowLevel）
// - collectionBehavior：跨所有桌面空间显示且允许叠加在全屏应用之上
void configureFloatingWindow(std::uintptr_t winId, bool staysOnTop, bool hasShadow);
} // namespace MacAppLifecycle
