// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 实现说明见 RecordingKeyCapture.h。
#include "RecordingKeyCapture.h"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QMetaObject>
#include <QQmlEngine>

#if defined(Q_OS_WIN)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// 录制期原生消息过滤（骨架仿 WindowsHotkeyBackend 的 WindowsHotkeyEventFilter）：
// Qt 的 native filter 链在 TranslateMessage/DispatchMessage 之前运行且后装先调，QWK 经
// AppMasterNativeEventFilter 挂在同一条链——本过滤器录制开始时才安装，必然排在其前，
// 返回 true 即可把 Alt+Space 截断在 QWK 的系统菜单逻辑与 DefWindowProc 之前。
class RecordingKeyCapture::RecordingNativeFilter final : public QAbstractNativeEventFilter
{
public:
    explicit RecordingNativeFilter(RecordingKeyCapture *owner)
        : m_owner(owner)
    {
        QCoreApplication::instance()->installNativeEventFilter(this);
    }
    ~RecordingNativeFilter() override
    {
        QCoreApplication::instance()->removeNativeEventFilter(this);
    }

    bool nativeEventFilter(const QByteArray &eventType, void *message, qintptr *result) override
    {
        Q_UNUSED(eventType);
        const MSG *msg = static_cast<MSG *>(message);
        if (!msg)
            return false;
        // Qt 个别调用路径会向过滤器传空 result 指针（QWK 的 WindowsNativeEventFilter 注释
        // 记载了同一现象并做了同款防御），对空 result 只吞键/上报、不回写。
        // Alt 按住时 Space 的 keydown 必为 WM_SYSKEYDOWN；吞键不设 KF_REPEAT 门槛（按住
        // 不放时 OS 连发重复帧，放行会漏给 QWK/原生菜单——仅组合已全局注册时 OS 才代吃），
        // 仅非重复帧上报键位
        if (msg->message == WM_SYSKEYDOWN && msg->wParam == VK_SPACE
            && (::GetKeyState(VK_MENU) < 0)) {
            if (!(msg->lParam & KF_REPEAT)) {
                Qt::KeyboardModifiers mods = Qt::AltModifier;
                if (::GetKeyState(VK_SHIFT) < 0)
                    mods |= Qt::ShiftModifier;
                if (::GetKeyState(VK_CONTROL) < 0)
                    mods |= Qt::ControlModifier;
                if (::GetKeyState(VK_LWIN) < 0 || ::GetKeyState(VK_RWIN) < 0)
                    mods |= Qt::MetaModifier;
                // 排队上报：stopRecording 会写 Config 并可能触发重注册，不能在原生消息分发栈内
                // 同步重入；按值捕获 owner 单例指针，filter 先于队列回调析构也不会悬垂
                QMetaObject::invokeMethod(m_owner, [owner = m_owner, mods] {
                    emit owner->captured(mods.toInt(), int(Qt::Key_Space));
                }, Qt::QueuedConnection);
            }
            if (result)
                *result = 0;
            return true;
        }
        // 兜底：SYSKEYDOWN 被吞后 TranslateMessage 不会再产出 WM_SYSCHAR，但个别消息循环
        // 可能绕过 dispatcher，一并吞掉，杜绝 DefWindowProc 弹 SC_KEYMENU 系统菜单
        // （SYSCHAR 的 wParam 是字符码，' ' 与 VK_SPACE 同值 0x20）
        if (msg->message == WM_SYSCHAR && msg->wParam == VK_SPACE && (::GetKeyState(VK_MENU) < 0)) {
            if (result)
                *result = 0;
            return true;
        }
        return false;
    }

private:
    RecordingKeyCapture *m_owner;
};

#endif  // Q_OS_WIN

RecordingKeyCapture *RecordingKeyCapture::instance()
{
    static RecordingKeyCapture *instance = nullptr;
    if (!instance) {
        instance = new RecordingKeyCapture();
        QQmlEngine::setObjectOwnership(instance, QQmlEngine::CppOwnership);
    }
    return instance;
}

RecordingKeyCapture *RecordingKeyCapture::create(QQmlEngine *, QJSEngine *)
{
    return instance();
}

RecordingKeyCapture::~RecordingKeyCapture()
{
    endCapture();
}

void RecordingKeyCapture::beginCapture()
{
#if defined(Q_OS_WIN)
    if (!m_filter)
        m_filter = new RecordingNativeFilter(this);
#endif
}

void RecordingKeyCapture::endCapture()
{
#if defined(Q_OS_WIN)
    // Qt 分发原生过滤器时迭代列表副本，从回调内删除亦安全；captured 走排队上报，
    // 本函数通常已在原生分发栈之外执行
    delete m_filter;
    m_filter = nullptr;
#endif
}
