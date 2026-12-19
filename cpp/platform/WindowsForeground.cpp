// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "WindowsForeground.h"

#if defined(Q_OS_WIN)

#include <QWindow>

#include <windows.h>

namespace WindowsForeground {

void activateWindow(QWindow *window)
{
    if (!window || !window->isVisible())
        return;
    const HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (!hwnd)
        return;

    // 常规路径：daemon 在转发唤起事件前已用 AllowSetForegroundWindow 转授前台
    // 资格时，本调用直接生效；Qt 的 requestActivate 不提供失败反馈，这里以
    // GetForegroundWindow 的实际结果为准。
    SetForegroundWindow(hwnd);
    if (GetForegroundWindow() == hwnd)
        return;

    // 兜底：单进程模式（托盘在本进程，但资格仍归 Explorer）或资格转授因时序
    // 失效时，本进程不持有前台资格。与当前前台线程临时合并输入队列即可获得
    // 设置前台的能力——托盘/快捷键跨进程唤起窗口的经典补强。
    const HWND foreground = GetForegroundWindow();
    const DWORD foregroundThread = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
    const DWORD currentThread = GetCurrentThreadId();
    const bool attached = foregroundThread != 0 && foregroundThread != currentThread
                          && AttachThreadInput(currentThread, foregroundThread, TRUE);
    if (attached) {
        BringWindowToTop(hwnd);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
        AttachThreadInput(currentThread, foregroundThread, FALSE);
    }
}

} // namespace WindowsForeground

#else   // !Q_OS_WIN

namespace WindowsForeground {
void activateWindow(QWindow *) { }
} // namespace WindowsForeground

#endif  // Q_OS_WIN
