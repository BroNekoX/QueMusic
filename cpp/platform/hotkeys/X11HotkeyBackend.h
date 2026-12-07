// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 全局快捷键后端（X11）：XGrabKey 被动抓取 + 自建 X 连接收事件。
// 仅在 QUEMUSIC_HAS_X11（CMake 探测到 X11 开发环境）时编译；Wayland 会话
// 退化为不可用（NullHotkeyBackend 兜底），系统媒体键仍可经 MPRIS 工作。
#pragma once

#include "GlobalShortcutBackend.h"

#include <QHash>

class QSocketNotifier;

class X11HotkeyBackend final : public GlobalShortcutBackend
{
    Q_OBJECT

public:
    explicit X11HotkeyBackend(QObject *parent = nullptr);
    ~X11HotkeyBackend() override;

    bool available() const override { return m_display != nullptr; }
    bool registerShortcut(const QString &id, const QKeySequence &sequence) override;
    void unregisterAll() override;

private:
    // Qt 键码 / 修饰键 → X keysym / 修饰掩码（返回 false = 不支持的键位）
    static bool x11KeyCode(Qt::Key key, unsigned long *keysym);
    static bool x11Modifiers(Qt::KeyboardModifiers modifiers, unsigned int *mask);
    void handleKeyPress(unsigned int keycode, unsigned int state);

    void *m_display = nullptr;            // XOpenDisplay 句柄（头文件不引入 Xlib）
    QHash<quint64, QString> m_ids;        // (keycode << 8 | 修饰掩码基值) → 动作 id
    QHash<QString, quint32> m_keycodes;   // 动作 id → keycode（注销用）
    QSocketNotifier *m_notifier = nullptr;
};
