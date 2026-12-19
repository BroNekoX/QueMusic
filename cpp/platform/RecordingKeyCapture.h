// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 快捷键录制采集兜底（UI 进程侧，与 GlobalShortcutManager 无关）：Windows 下 QWindowKit
// 会把 Alt(+修饰键)+Space 的原生按键转成窗口系统菜单并吞掉消息（win32windowcontext.cpp 的
// WM_KEYDOWN/WM_SYSKEYDOWN 分支），QML 录制器收不到 Space，这类组合键无法录入。OS 级键位
// 录制期间 beginCapture() 安装原生消息过滤器，抢在 QWK 之前吞下该类按键并经 captured()
// 上报录制器；endCapture() 即卸载，其余时间对 QWK 与系统行为零影响。采集不依赖组合
// "可注册"——能否注册成功仍由 GlobalShortcutManager 在注册阶段如实上报。非 Windows 平台
// 为空实现：Carbon RegisterEventHotKey / X11 GrabKey 没有 Alt+Space 保留行为，QML 可直接
// 收到按键。
#ifndef QUEMUSIC_RECORDINGKEYCAPTURE_H
#define QUEMUSIC_RECORDINGKEYCAPTURE_H

#include <QObject>
#include <QtQmlIntegration/qqmlintegration.h>

class QQmlEngine;
class QJSEngine;

class RecordingKeyCapture final : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(KeyCapture)
    QML_SINGLETON

public:
    static RecordingKeyCapture *instance();
    static RecordingKeyCapture *create(QQmlEngine *, QJSEngine *);

    // 录制开始/结束调用（幂等）；仅 Windows 有实际行为
    Q_INVOKABLE void beginCapture();
    Q_INVOKABLE void endCapture();

signals:
    // 捕获到 QML 收不到的系统保留组合键（当前仅 Alt[+Shift/Ctrl/Win]+Space）。
    // modifiers 为 Qt::KeyboardModifiers 原始值、key 为 Qt::Key_*，序列格式化由 QML 完成
    void captured(int modifiers, int key);

private:
    RecordingKeyCapture() = default;
    ~RecordingKeyCapture() override;

#if defined(Q_OS_WIN)
    class RecordingNativeFilter;
    RecordingNativeFilter *m_filter = nullptr;
#endif
};

#endif // QUEMUSIC_RECORDINGKEYCAPTURE_H
