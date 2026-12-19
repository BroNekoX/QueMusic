// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 全局快捷键后端（Windows）：RegisterHotKey 系统级注册 + WM_HOTKEY 消息过滤。
// 以 hwnd = nullptr 注册时 WM_HOTKEY 投递到线程消息队列，经 Qt 事件泵被
// QAbstractNativeEventFilter 捕获——无需窗口句柄，daemon 无头进程同样可用；
// RegisterHotKey 同步返回成败，键被其他程序占用时即为注册失败。
#pragma once

#include "GlobalShortcutBackend.h"

#include <QHash>

class WindowsHotkeyBackend final : public GlobalShortcutBackend
{
    Q_OBJECT

public:
    explicit WindowsHotkeyBackend(QObject *parent = nullptr);
    ~WindowsHotkeyBackend() override;

    bool available() const override { return true; }
    bool registerShortcut(const QString &id, const QKeySequence &sequence) override;
    void unregisterAll() override;

    // 消息过滤器把 WM_HOTKEY 的 wParam（注册原子 id）换回动作 id
    QString actionForAtom(quint32 atom) const { return m_ids.value(atom); }

private:
    static bool nativeKeyCode(Qt::Key key, quint32 *vk);

    QHash<quint32, QString> m_ids;  // RegisterHotKey 原子 id → 动作 id
    quint32 m_nextId = 1;
    class QAbstractNativeEventFilter *m_filter = nullptr;
};
