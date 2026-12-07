// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "MacTrayMenu.h"

#include <QGuiApplication>
#include <QMenu>
#include <QPointer>
#include <QSystemTrayIcon>

#import <AppKit/AppKit.h>

namespace {

NSStatusBarButton *queStatusBarButton(NSView *view)
{
    if ([view isKindOfClass:NSStatusBarButton.class])
        return static_cast<NSStatusBarButton *>(view);
    for (NSView *child in view.subviews) {
        if (NSStatusBarButton *button = queStatusBarButton(child))
            return button;
    }
    return nil;
}

} // namespace

namespace MacTrayMenu {

// 以原生下拉形式弹出托盘菜单。Qt 把 setContextMenu 映射为 NSStatusItem.menu，
// 常驻菜单会接管状态栏按钮的点击（左键的 activated 信号不再触发），因此只在
// 弹出期间临时挂载，并在按钮当前的鼠标跟踪循环结束后才呈现——在 mouse-down
// 处理器里直接打开菜单会吞掉 mouse-up，让按钮的跟踪循环永不结束。
bool showTrayContextMenu(QSystemTrayIcon *trayIcon, QMenu *menu)
{
    if (!trayIcon || !menu || !trayIcon->isVisible() || trayIcon->contextMenu()
        || QGuiApplication::platformName() != QStringLiteral("cocoa"))
        return false;
    @autoreleasepool {
        NSStatusBarButton *button = nil;
        if (NSEvent *event = NSApp.currentEvent) {
            if (event.type == NSEventTypeLeftMouseDown
                || event.type == NSEventTypeRightMouseDown)
                button = queStatusBarButton(event.window.contentView);
        }
        if (!button)
            return false;
        QPointer<QSystemTrayIcon> trayGuard(trayIcon);
        QPointer<QMenu> menuGuard(menu);
        [NSRunLoop.mainRunLoop performInModes:@[ NSDefaultRunLoopMode ] block:^{
            if (!trayGuard || !menuGuard || !trayGuard->isVisible() || !button.window)
                return;
            trayGuard->setContextMenu(menuGuard);
            [button performClick:nil];
            if (trayGuard && trayGuard->contextMenu() == menuGuard)
                trayGuard->setContextMenu(nullptr);
        }];
        return true;
    }
}

// 应用只有一个 NSStatusItem，直接在进程窗口列表里找状态栏按钮。
// （showTrayContextMenu 里经由当前鼠标事件定位的方式只在交互瞬间可用，
// 覆盖不了启动后的首次模板标记。）
bool applyTemplateImage(QSystemTrayIcon *trayIcon)
{
    if (!trayIcon || !trayIcon->isVisible()
        || QGuiApplication::platformName() != QStringLiteral("cocoa"))
        return false;
    @autoreleasepool {
        NSStatusBarButton *button = nil;
        for (NSWindow *window in NSApp.windows) {
            if ((button = queStatusBarButton(window.contentView)))
                break;
        }
        if (!button || !button.image)
            return false;
        // template 是 C++ 关键字，点语法编不过，走显式消息发送
        [button.image setTemplate:YES];
        return true;
    }
}

} // namespace MacTrayMenu
