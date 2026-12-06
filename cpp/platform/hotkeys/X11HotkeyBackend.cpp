// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "X11HotkeyBackend.h"

#if defined(QUEMUSIC_HAS_X11)
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/XF86keysym.h>

#include <QSocketNotifier>

namespace {

// CapsLock / NumLock / ScrollLock 修饰位：注册时为各锁定组合分别 grab，触发判定时忽略
constexpr unsigned int kLockMods = LockMask | Mod2Mask | Mod5Mask;

// XGrabKey 抢占已注册的键会异步产生 BadAccess；换上安静错误处理器后用 XSync 捕获
thread_local bool g_badAccess = false;

int x11ErrorHandler(Display *, XErrorEvent *error)
{
    if (error && error->error_code == BadAccess)
        g_badAccess = true;
    return 0;
}

} // namespace

X11HotkeyBackend::X11HotkeyBackend(QObject *parent)
    : GlobalShortcutBackend(parent)
{
    // Wayland 会话下 XWayland 的 grab 拦不住原生应用按键，直接视作不支持；
    // 需要的播放控制此时走 MPRIS 媒体键链路
    if (!qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY"))
        return;
    Display *display = XOpenDisplay(nullptr);
    if (!display)
        return;
    m_display = display;
    // grab 的事件只会送到建立 grab 的这条连接（非 Qt 的 xcb 连接）：
    // 用 QSocketNotifier 把自建连接接入主线程事件循环，避免轮询
    auto *notifier = new QSocketNotifier(ConnectionNumber(display), QSocketNotifier::Read, this);
    connect(notifier, &QSocketNotifier::activated, this,
            [this, display](QSocketDescriptor, QSocketNotifier::Type) {
                while (XPending(display)) {
                    XEvent event;
                    XNextEvent(display, &event);
                    if (event.type == KeyPress)
                        handleKeyPress(event.xkey.keycode, event.xkey.state);
                }
            });
    m_notifier = notifier;
}

X11HotkeyBackend::~X11HotkeyBackend()
{
    unregisterAll();
    if (m_display)
        XCloseDisplay(static_cast<Display *>(m_display));
}

bool X11HotkeyBackend::registerShortcut(const QString &id, const QKeySequence &sequence)
{
    Display *display = static_cast<Display *>(m_display);
    if (!display || sequence.isEmpty())
        return false;
    const QKeyCombination combo = sequence[0];
    unsigned long keysym = 0;
    unsigned int mods = 0;
    if (!x11KeyCode(combo.key(), &keysym) || !x11Modifiers(combo.keyboardModifiers(), &mods))
        return false;
    const unsigned int keycode = XKeysymToKeycode(display, keysym);
    if (!keycode)
        return false;

    constexpr unsigned int lockCombos[] = {
        0u, LockMask, Mod2Mask, Mod5Mask,
        LockMask | Mod2Mask, LockMask | Mod5Mask, Mod2Mask | Mod5Mask, kLockMods
    };
    // 冲突检测：BadAccess 经错误流异步上报，标记位 + XSync 同步捕获
    g_badAccess = false;
    const XErrorHandler previous = XSetErrorHandler(x11ErrorHandler);
    for (const unsigned int lock : lockCombos)
        XGrabKey(display, int(keycode), mods | lock,
                 DefaultRootWindow(display), True, GrabModeAsync, GrabModeAsync);
    XSync(display, False);
    XSetErrorHandler(previous);
    if (g_badAccess) {
        // 已 grab 的组合要一并撤销，不能留半截状态
        for (const unsigned int lock : lockCombos)
            XUngrabKey(display, int(keycode), mods | lock, DefaultRootWindow(display));
        XSync(display, False);
        return false;
    }
    // 修饰掩码低 8 位（Shift/Lock/Ctrl/Mod1-5），打包进 hash 键
    m_ids.insert(quint64(keycode) << 8 | quint64(mods), id);
    m_keycodes.insert(id, keycode);
    return true;
}

void X11HotkeyBackend::unregisterAll()
{
    Display *display = static_cast<Display *>(m_display);
    if (!display || m_ids.isEmpty())
        return;
    constexpr unsigned int lockCombos[] = {
        0u, LockMask, Mod2Mask, Mod5Mask,
        LockMask | Mod2Mask, LockMask | Mod5Mask, Mod2Mask | Mod5Mask, kLockMods
    };
    for (auto it = m_ids.cbegin(); it != m_ids.cend(); ++it) {
        const unsigned int keycode = quint32(it.key() >> 8);
        const unsigned int mods = quint32(it.key() & 0xFFu);
        for (const unsigned int lock : lockCombos)
            XUngrabKey(display, int(keycode), mods | lock, DefaultRootWindow(display));
    }
    XSync(display, False);
    m_ids.clear();
    m_keycodes.clear();
}

void X11HotkeyBackend::handleKeyPress(unsigned int keycode, unsigned int state)
{
    // 事件 state 带 CapsLock/NumLock 等锁定位，判定时忽略（注册时已为各锁定组合分别 grab）
    const unsigned int base = state & ~kLockMods;
    emit shortcutTriggered(m_ids.value(quint64(keycode) << 8 | quint64(base)));
}

bool X11HotkeyBackend::x11KeyCode(Qt::Key key, unsigned long *keysym)
{
    unsigned long sym = 0;
    if (key >= Qt::Key_A && key <= Qt::Key_Z)
        sym = XK_a + static_cast<unsigned long>(key) - static_cast<unsigned long>(Qt::Key_A);
    else if (key >= Qt::Key_0 && key <= Qt::Key_9)
        sym = XK_0 + static_cast<unsigned long>(key) - static_cast<unsigned long>(Qt::Key_0);
    else {
        switch (key) {
        case Qt::Key_Space: sym = XK_space; break;
        case Qt::Key_Return: sym = XK_Return; break;
        case Qt::Key_Tab: sym = XK_Tab; break;
        case Qt::Key_Escape: sym = XK_Escape; break;
        case Qt::Key_Backspace: sym = XK_BackSpace; break;
        case Qt::Key_Delete: sym = XK_Delete; break;
        case Qt::Key_Insert: sym = XK_Insert; break;
        case Qt::Key_Home: sym = XK_Home; break;
        case Qt::Key_End: sym = XK_End; break;
        case Qt::Key_PageUp: sym = XK_Page_Up; break;
        case Qt::Key_PageDown: sym = XK_Page_Down; break;
        case Qt::Key_Left: sym = XK_Left; break;
        case Qt::Key_Up: sym = XK_Up; break;
        case Qt::Key_Right: sym = XK_Right; break;
        case Qt::Key_Down: sym = XK_Down; break;
        case Qt::Key_QuoteLeft: sym = XK_grave; break;
        case Qt::Key_Minus: sym = XK_minus; break;
        case Qt::Key_Equal: sym = XK_equal; break;
        case Qt::Key_BracketLeft: sym = XK_bracketleft; break;
        case Qt::Key_BracketRight: sym = XK_bracketright; break;
        case Qt::Key_Backslash: sym = XK_backslash; break;
        case Qt::Key_Semicolon: sym = XK_semicolon; break;
        case Qt::Key_Apostrophe: sym = XK_apostrophe; break;
        case Qt::Key_Comma: sym = XK_comma; break;
        case Qt::Key_Period: sym = XK_period; break;
        case Qt::Key_Slash: sym = XK_slash; break;
        // 媒体 / 音量键：允许直接把媒体键设为全局快捷键
        case Qt::Key_MediaPlay: sym = XF86XK_AudioPlay; break;
        case Qt::Key_MediaStop: sym = XF86XK_AudioStop; break;
        case Qt::Key_MediaPrevious: sym = XF86XK_AudioPrev; break;
        case Qt::Key_MediaNext: sym = XF86XK_AudioNext; break;
        case Qt::Key_VolumeMute: sym = XF86XK_AudioMute; break;
        case Qt::Key_VolumeDown: sym = XF86XK_AudioLowerVolume; break;
        case Qt::Key_VolumeUp: sym = XF86XK_AudioRaiseVolume; break;
        default: break;
        }
        if (!sym && key >= Qt::Key_F1 && key <= Qt::Key_F12)
            sym = XK_F1 + static_cast<unsigned long>(key) - static_cast<unsigned long>(Qt::Key_F1);
    }
    if (!sym)
        return false;
    *keysym = sym;
    return true;
}

bool X11HotkeyBackend::x11Modifiers(Qt::KeyboardModifiers modifiers, unsigned int *mask)
{
    unsigned int mods = 0;
    if (modifiers & Qt::ShiftModifier)
        mods |= ShiftMask;
    if (modifiers & Qt::ControlModifier)
        mods |= ControlMask;
    if (modifiers & Qt::AltModifier)
        mods |= Mod1Mask;
    if (modifiers & Qt::MetaModifier)
        mods |= Mod4Mask;
    if (!mods)
        return false;  // 全局键必须带修饰键（Manager 侧已校验，此处双保险）
    *mask = mods;
    return true;
}

#endif
