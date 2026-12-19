// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
// 录制快捷键时用原生消息过滤器抢在 QWindowKit 前截获 Alt+Space 等被系统菜单吞掉的组合键。
// beginCapture() 安装、endCapture() 立即卸载，其余时间零影响；非 Windows 平台为空实现。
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
