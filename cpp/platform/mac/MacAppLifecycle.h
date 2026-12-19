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

// visible=true：切 Regular 并激活（须在显示主窗前调用；策略没变也要激活）；
// visible=false：切 Accessory 隐藏 Dock 图标、保留托盘（主窗销毁后调用）。
bool setDockIconVisible(bool visible);

// 激活应用（从后台 / 托盘 / 程序坞恢复主窗口时把窗口可靠带到前台）
void activateApplication();

// 向 NSApp 投递合成 ApplicationDefined 事件以唤醒 -[NSApplication run]：
// 在无窗口 Accessory 进程里从 CFRunLoopSource（如 IPC / QTimer / QueuedConnection）调用
// QCoreApplication::quit()/exit() 时，AppKit 的 [NSApp stop:] 只有在消费一个 NSEvent 后才退出。
void wakeEventLoop();

// 悬浮部件 NSWindow 属性：失焦不隐藏、按需置顶、跨桌面/盖全屏；歌词关闭原生阴影以免重影。
void configureFloatingWindow(std::uintptr_t winId, bool staysOnTop, bool hasShadow);
} // namespace MacAppLifecycle
