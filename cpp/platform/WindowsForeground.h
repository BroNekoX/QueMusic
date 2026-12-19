// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// Windows 前台激活辅助：托盘点击/全局快捷键/媒体键的唤起请求经 daemon 进程转发，
// 前台资格落在 daemon，UI 进程直接 SetForegroundWindow 会被系统拒绝（表现为主
// 窗口留在底层、任务栏图标闪烁）。activateWindow() 先常规激活，仍非前台时以
// AttachThreadInput 借用前台线程输入队列兜底。非 Windows 平台为空实现。
#ifndef QUEMUSIC_WINDOWSFOREGROUND_H
#define QUEMUSIC_WINDOWSFOREGROUND_H

class QWindow;

namespace WindowsForeground {

// 前置条件：窗口已可见（隐藏/最小化的恢复由调用方处理）。幂等，失败静默。
void activateWindow(QWindow *window);

} // namespace WindowsForeground

#endif // QUEMUSIC_WINDOWSFOREGROUND_H
