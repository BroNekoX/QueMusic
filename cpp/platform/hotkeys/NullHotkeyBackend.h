// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 兜底后端：平台分支缺失（未编译任何平台后端）时使用，永远不可用。
// 系统媒体键不受影响——MediaSession 有独立的按平台后端链路。
#pragma once

#include "GlobalShortcutBackend.h"

class NullHotkeyBackend final : public GlobalShortcutBackend
{
public:
    explicit NullHotkeyBackend(QObject *parent = nullptr) : GlobalShortcutBackend(parent) {}

    bool available() const override { return false; }
    bool registerShortcut(const QString &id, const QKeySequence &sequence) override
    {
        Q_UNUSED(id)
        Q_UNUSED(sequence)
        return false;
    }
    void unregisterAll() override {}
};
