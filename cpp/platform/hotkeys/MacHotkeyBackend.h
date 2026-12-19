// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 全局快捷键后端（macOS）声明：实现见 MacHotkeyBackend.mm（Carbon RegisterEventHotKey）。
// 头文件保持纯 C++，Carbon 类型都封在 .mm 内，避免污染引入方。
#pragma once

#include "GlobalShortcutBackend.h"

#include <QHash>

class MacHotkeyBackend final : public GlobalShortcutBackend
{
    Q_OBJECT

public:
    explicit MacHotkeyBackend(QObject *parent = nullptr);
    ~MacHotkeyBackend() override;

    bool available() const override { return true; }
    bool registerShortcut(const QString &id, const QKeySequence &sequence) override;
    void unregisterAll() override;

    // Carbon 事件回调桥接：.mm 文件内的 EventHandler thunk（匿名空间静态函数）调到这里再发 Qt 信号
    static void handleHotkeyPressed(quint32 hotkeyId, MacHotkeyBackend *self);

private:
    QHash<quint32, void *> m_refs;  // EventHotKeyID.id → EventHotKeyRef（注销需要）
    QHash<quint32, QString> m_ids;  // EventHotKeyID.id → 动作 id
    quint32 m_nextId = 1;
    void *m_handler = nullptr;      // EventHandlerRef
};
