// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "WindowsHotkeyBackend.h"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

// WM_HOTKEY 消息过滤：wParam 即 RegisterHotKey 时传入的原子 id
class WindowsHotkeyEventFilter final : public QAbstractNativeEventFilter
{
public:
    explicit WindowsHotkeyEventFilter(WindowsHotkeyBackend *owner)
        : m_owner(owner)
    {
        QCoreApplication::instance()->installNativeEventFilter(this);
    }
    ~WindowsHotkeyEventFilter() override
    {
        QCoreApplication::instance()->removeNativeEventFilter(this);
    }

    bool nativeEventFilter(const QByteArray &eventType, void *message, qintptr *result) override
    {
        Q_UNUSED(eventType);
        Q_UNUSED(result);
        const MSG *msg = static_cast<MSG *>(message);
        if (msg && msg->message == WM_HOTKEY)
            emit m_owner->shortcutTriggered(m_owner->actionForAtom(quint32(msg->wParam)));
        return false;
    }

private:
    WindowsHotkeyBackend *m_owner;
};

} // namespace

WindowsHotkeyBackend::WindowsHotkeyBackend(QObject *parent)
    : GlobalShortcutBackend(parent)
{
    m_filter = new WindowsHotkeyEventFilter(this);
}

WindowsHotkeyBackend::~WindowsHotkeyBackend()
{
    unregisterAll();
    delete m_filter;
}

bool WindowsHotkeyBackend::registerShortcut(const QString &id, const QKeySequence &sequence)
{
    if (sequence.isEmpty())
        return false;
    const QKeyCombination combo = sequence[0];
    quint32 vk = 0;
    if (!nativeKeyCode(combo.key(), &vk))
        return false;

    quint32 mods = MOD_NOREPEAT;  // Win7+：按住不放不连续触发
    const Qt::KeyboardModifiers m = combo.keyboardModifiers();
    if (m & Qt::ControlModifier)
        mods |= MOD_CONTROL;
    if (m & Qt::AltModifier)
        mods |= MOD_ALT;
    if (m & Qt::ShiftModifier)
        mods |= MOD_SHIFT;
    if (m & Qt::MetaModifier)
        mods |= MOD_WIN;  // Qt MetaModifier = Windows 键

    const quint32 atom = m_nextId++;
    if (!RegisterHotKey(nullptr, static_cast<int>(atom),
                        static_cast<UINT>(mods), static_cast<UINT>(vk)))
        return false;
    m_ids.insert(atom, id);
    return true;
}

void WindowsHotkeyBackend::unregisterAll()
{
    for (auto it = m_ids.cbegin(); it != m_ids.cend(); ++it)
        UnregisterHotKey(nullptr, static_cast<int>(it.key()));
    m_ids.clear();
}

bool WindowsHotkeyBackend::nativeKeyCode(Qt::Key key, quint32 *vk)
{
    quint32 code = 0;
    if (key >= Qt::Key_A && key <= Qt::Key_Z)
        code = quint32(key);  // 字母/数字的 Qt 键值在 ASCII 区间，与 VK 码同值
    else if (key >= Qt::Key_0 && key <= Qt::Key_9)
        code = quint32(key);
    else if (key >= Qt::Key_F1 && key <= Qt::Key_F24)
        code = VK_F1 + quint32(key) - quint32(Qt::Key_F1);
    else {
        switch (key) {
        case Qt::Key_Backspace: code = VK_BACK; break;
        case Qt::Key_Tab: code = VK_TAB; break;
        case Qt::Key_Return: code = VK_RETURN; break;
        case Qt::Key_Escape: code = VK_ESCAPE; break;
        case Qt::Key_Space: code = VK_SPACE; break;
        case Qt::Key_PageUp: code = VK_PRIOR; break;
        case Qt::Key_PageDown: code = VK_NEXT; break;
        case Qt::Key_End: code = VK_END; break;
        case Qt::Key_Home: code = VK_HOME; break;
        case Qt::Key_Insert: code = VK_INSERT; break;
        case Qt::Key_Delete: code = VK_DELETE; break;
        case Qt::Key_Left: code = VK_LEFT; break;
        case Qt::Key_Up: code = VK_UP; break;
        case Qt::Key_Right: code = VK_RIGHT; break;
        case Qt::Key_Down: code = VK_DOWN; break;
        case Qt::Key_Print: code = VK_SNAPSHOT; break;
        case Qt::Key_Pause: code = VK_PAUSE; break;
        case Qt::Key_QuoteLeft: code = VK_OEM_3; break;
        case Qt::Key_Minus: code = VK_OEM_MINUS; break;
        case Qt::Key_Equal: code = VK_OEM_PLUS; break;
        case Qt::Key_BracketLeft: code = VK_OEM_4; break;
        case Qt::Key_BracketRight: code = VK_OEM_6; break;
        case Qt::Key_Backslash: code = VK_OEM_5; break;
        case Qt::Key_Semicolon: code = VK_OEM_1; break;
        case Qt::Key_Apostrophe: code = VK_OEM_7; break;
        case Qt::Key_Comma: code = VK_OEM_COMMA; break;
        case Qt::Key_Period: code = VK_OEM_PERIOD; break;
        case Qt::Key_Slash: code = VK_OEM_2; break;
        // 多媒体 / 音量键：允许直接把媒体键设为全局快捷键
        case Qt::Key_MediaNext: code = VK_MEDIA_NEXT_TRACK; break;
        case Qt::Key_MediaPrevious: code = VK_MEDIA_PREV_TRACK; break;
        case Qt::Key_MediaPlay: code = VK_MEDIA_PLAY_PAUSE; break;
        case Qt::Key_MediaStop: code = VK_MEDIA_STOP; break;
        case Qt::Key_VolumeUp: code = VK_VOLUME_UP; break;
        case Qt::Key_VolumeDown: code = VK_VOLUME_DOWN; break;
        case Qt::Key_VolumeMute: code = VK_VOLUME_MUTE; break;
        default: break;
        }
    }
    if (!code)
        return false;
    *vk = code;
    return true;
}

#endif
