// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#pragma once

#include <functional>

namespace MacAppLifecycle
{
// 安装 macOS NSApplicationDelegate 代理：
// - 点击程序坞图标（applicationShouldHandleReopen:hasVisibleWindows:）回调 reopen 恢复主窗口
// - Cmd+Q / 程序坞退出（applicationShouldTerminate:）回调 quit 走应用优雅退出流程
// 其余委托方法原样转发给 Qt 原有 delegate。
bool installDelegate(std::function<void()> reopen, std::function<void()> quit);

// 激活应用（从后台 / 托盘 / 程序坞恢复主窗口时把窗口可靠带到前台）
void activateApplication();
} // namespace MacAppLifecycle
