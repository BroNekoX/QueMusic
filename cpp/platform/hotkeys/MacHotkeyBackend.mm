// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 全局快捷键后端（macOS）：Carbon RegisterEventHotKey。
// 选 Carbon 而非 CGEventTap：后者需要「辅助功能」授权，Carbon 热键注册无需任何系统授权；
// 修饰键换算遵循 Qt 语义（ControlModifier=⌘，MetaModifier=⌃），与应用内快捷键一致。
// 媒体键（F8 播放等）不经过普通键盘事件，无法用 Carbon 注册，映射表刻意不含。
#include "MacHotkeyBackend.h"

#import <Carbon/Carbon.h>

// Qt 键码 → Carbon 虚拟键码映射：移植自 QHotkey（MIT License, Skycoder42），
// 许可声明见 THIRD_PARTY_NOTICES.md。映射不到的键位返回 0 = 不支持。
namespace {

UInt32 macKeyCode(Qt::Key key)
{
    switch (key) {
    case Qt::Key_A: return kVK_ANSI_A;
    case Qt::Key_S: return kVK_ANSI_S;
    case Qt::Key_D: return kVK_ANSI_D;
    case Qt::Key_F: return kVK_ANSI_F;
    case Qt::Key_H: return kVK_ANSI_H;
    case Qt::Key_G: return kVK_ANSI_G;
    case Qt::Key_Z: return kVK_ANSI_Z;
    case Qt::Key_X: return kVK_ANSI_X;
    case Qt::Key_C: return kVK_ANSI_C;
    case Qt::Key_V: return kVK_ANSI_V;
    case Qt::Key_B: return kVK_ANSI_B;
    case Qt::Key_Q: return kVK_ANSI_Q;
    case Qt::Key_W: return kVK_ANSI_W;
    case Qt::Key_E: return kVK_ANSI_E;
    case Qt::Key_R: return kVK_ANSI_R;
    case Qt::Key_Y: return kVK_ANSI_Y;
    case Qt::Key_T: return kVK_ANSI_T;
    case Qt::Key_1: return kVK_ANSI_1;
    case Qt::Key_2: return kVK_ANSI_2;
    case Qt::Key_3: return kVK_ANSI_3;
    case Qt::Key_4: return kVK_ANSI_4;
    case Qt::Key_6: return kVK_ANSI_6;
    case Qt::Key_5: return kVK_ANSI_5;
    case Qt::Key_Equal: return kVK_ANSI_Equal;
    case Qt::Key_9: return kVK_ANSI_9;
    case Qt::Key_7: return kVK_ANSI_7;
    case Qt::Key_Minus: return kVK_ANSI_Minus;
    case Qt::Key_8: return kVK_ANSI_8;
    case Qt::Key_0: return kVK_ANSI_0;
    case Qt::Key_BracketRight: return kVK_ANSI_RightBracket;
    case Qt::Key_O: return kVK_ANSI_O;
    case Qt::Key_U: return kVK_ANSI_U;
    case Qt::Key_BracketLeft: return kVK_ANSI_LeftBracket;
    case Qt::Key_I: return kVK_ANSI_I;
    case Qt::Key_P: return kVK_ANSI_P;
    case Qt::Key_L: return kVK_ANSI_L;
    case Qt::Key_J: return kVK_ANSI_J;
    case Qt::Key_Apostrophe: return kVK_ANSI_Quote;
    case Qt::Key_K: return kVK_ANSI_K;
    case Qt::Key_Semicolon: return kVK_ANSI_Semicolon;
    case Qt::Key_Backslash: return kVK_ANSI_Backslash;
    case Qt::Key_Comma: return kVK_ANSI_Comma;
    case Qt::Key_Slash: return kVK_ANSI_Slash;
    case Qt::Key_N: return kVK_ANSI_N;
    case Qt::Key_M: return kVK_ANSI_M;
    case Qt::Key_Period: return kVK_ANSI_Period;
    case Qt::Key_QuoteLeft: return kVK_ANSI_Grave;
    case Qt::Key_Space: return kVK_Space;
    case Qt::Key_Return: return kVK_Return;
    case Qt::Key_Tab: return kVK_Tab;
    case Qt::Key_Escape: return kVK_Escape;
    case Qt::Key_Backspace: return kVK_Delete;
    case Qt::Key_Delete: return kVK_ForwardDelete;
    case Qt::Key_Home: return kVK_Home;
    case Qt::Key_End: return kVK_End;
    case Qt::Key_PageUp: return kVK_PageUp;
    case Qt::Key_PageDown: return kVK_PageDown;
    case Qt::Key_Left: return kVK_LeftArrow;
    case Qt::Key_Right: return kVK_RightArrow;
    case Qt::Key_Down: return kVK_DownArrow;
    case Qt::Key_Up: return kVK_UpArrow;
    case Qt::Key_F1: return kVK_F1;
    case Qt::Key_F2: return kVK_F2;
    case Qt::Key_F3: return kVK_F3;
    case Qt::Key_F4: return kVK_F4;
    case Qt::Key_F5: return kVK_F5;
    case Qt::Key_F6: return kVK_F6;
    case Qt::Key_F7: return kVK_F7;
    case Qt::Key_F8: return kVK_F8;
    case Qt::Key_F9: return kVK_F9;
    case Qt::Key_F10: return kVK_F10;
    case Qt::Key_F11: return kVK_F11;
    case Qt::Key_F12: return kVK_F12;
    case Qt::Key_F13: return kVK_F13;
    case Qt::Key_F14: return kVK_F14;
    case Qt::Key_F15: return kVK_F15;
    case Qt::Key_F16: return kVK_F16;
    case Qt::Key_F17: return kVK_F17;
    case Qt::Key_F18: return kVK_F18;
    case Qt::Key_F19: return kVK_F19;
    case Qt::Key_F20: return kVK_F20;
    default: return 0;
    }
}

UInt32 macModifiers(Qt::KeyboardModifiers modifiers)
{
    UInt32 mods = 0;
    if (modifiers & Qt::ShiftModifier)
        mods |= shiftKey;
    if (modifiers & Qt::AltModifier)
        mods |= optionKey;
    if (modifiers & Qt::ControlModifier)
        mods |= cmdKey;       // Qt 语义：macOS 上 ControlModifier 对应 ⌘ Command
    if (modifiers & Qt::MetaModifier)
        mods |= controlKey;   // MetaModifier 对应 ⌃ Control
    return mods;
}

OSStatus hotkeyEventHandler(EventHandlerCallRef nextHandler, EventRef event, void *userData)
{
    auto *backend = static_cast<MacHotkeyBackend *>(userData);
    if (GetEventClass(event) == kEventClassKeyboard && GetEventKind(event) == kEventHotKeyPressed) {
        EventHotKeyID hotkeyId;
        if (GetEventParameter(event, kEventParamDirectObject, typeEventHotKeyID, nullptr,
                              sizeof(hotkeyId), nullptr, &hotkeyId) == noErr)
            MacHotkeyBackend::handleHotkeyPressed(hotkeyId.id, backend);
    }
    return CallNextEventHandler(nextHandler, event);
}

} // namespace

MacHotkeyBackend::MacHotkeyBackend(QObject *parent)
    : GlobalShortcutBackend(parent)
{
    EventTypeSpec eventTypes{kEventClassKeyboard, kEventHotKeyPressed};
    EventHandlerRef handler = nullptr;
    // 挂在应用事件目标上：应用未聚焦时同样触发。回调发生在主线程，直接发 Qt 信号即可
    if (InstallEventHandler(GetApplicationEventTarget(), hotkeyEventHandler,
                            1, &eventTypes, this, &handler) == noErr)
        m_handler = handler;
}

MacHotkeyBackend::~MacHotkeyBackend()
{
    unregisterAll();
    if (m_handler)
        RemoveEventHandler(static_cast<EventHandlerRef>(m_handler));
}

bool MacHotkeyBackend::registerShortcut(const QString &id, const QKeySequence &sequence)
{
    if (sequence.isEmpty())
        return false;
    const QKeyCombination combo = sequence[0];
    const UInt32 keyCode = macKeyCode(combo.key());
    if (!keyCode)
        return false;

    EventHotKeyID hotkeyId;
    hotkeyId.signature = 'QmHk';
    hotkeyId.id = m_nextId++;
    EventHotKeyRef ref = nullptr;
    if (RegisterEventHotKey(keyCode, macModifiers(combo.keyboardModifiers()), hotkeyId,
                            GetApplicationEventTarget(), 0, &ref) != noErr)
        return false;
    m_refs.insert(hotkeyId.id, ref);
    m_ids.insert(hotkeyId.id, id);
    return true;
}

void MacHotkeyBackend::unregisterAll()
{
    for (auto it = m_refs.cbegin(); it != m_refs.cend(); ++it)
        UnregisterEventHotKey(static_cast<EventHotKeyRef>(it.value()));
    m_refs.clear();
    m_ids.clear();
}

void MacHotkeyBackend::handleHotkeyPressed(quint32 hotkeyId, MacHotkeyBackend *self)
{
    if (self)
        emit self->shortcutTriggered(self->m_ids.value(hotkeyId));
}
