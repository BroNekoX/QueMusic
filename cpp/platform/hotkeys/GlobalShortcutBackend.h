// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 系统全局快捷键后端接口：Windows RegisterHotKey / macOS Carbon / X11 GrabKey。
// 各后端只负责"注册 / 注销 + 触发上报"，键位来源与动作分发由 GlobalShortcutManager 编排。
#pragma once

#include <QKeySequence>
#include <QObject>
#include <QString>

class GlobalShortcutBackend : public QObject
{
    Q_OBJECT

public:
    explicit GlobalShortcutBackend(QObject *parent = nullptr) : QObject(parent) {}
    ~GlobalShortcutBackend() override = default;

    // 当前环境是否支持系统级全局快捷键（Wayland / 无 X11 等场景为 false）
    virtual bool available() const = 0;
    // 注册一个组合键；返回 false = 注册失败（键已被其他程序占用，或键位不受当前后端支持）
    virtual bool registerShortcut(const QString &id, const QKeySequence &sequence) = 0;
    // 注销当前后端注册的全部组合键（幂等；Manager 每次应用配置都全量重注册）
    virtual void unregisterAll() = 0;

signals:
    void shortcutTriggered(const QString &id);
};
