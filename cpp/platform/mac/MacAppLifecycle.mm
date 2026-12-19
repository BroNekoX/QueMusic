// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "MacAppLifecycle.h"

#import <AppKit/AppKit.h>

#include <utility>

@interface QueMusicAppDelegateProxy : NSObject <NSApplicationDelegate>
@end

@implementation QueMusicAppDelegateProxy {
    id<NSApplicationDelegate> m_forwardDelegate;
    std::function<void()> m_reopen;
    std::function<void()> m_quit;
}

- (instancetype)initWithForwardDelegate:(id<NSApplicationDelegate>)forwardDelegate
                                 reopen:(std::function<void()>)reopen
                                   quit:(std::function<void()>)quit
{
    self = [super init];
    if (self != nil) {
        m_forwardDelegate = forwardDelegate;
        m_reopen = std::move(reopen);
        m_quit = std::move(quit);
    }
    return self;
}

- (BOOL)respondsToSelector:(SEL)selector
{
    return [super respondsToSelector:selector]
           || [m_forwardDelegate respondsToSelector:selector];
}

- (id)forwardingTargetForSelector:(SEL)selector
{
    if ([m_forwardDelegate respondsToSelector:selector])
        return m_forwardDelegate;
    return [super forwardingTargetForSelector:selector];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)application
                    hasVisibleWindows:(BOOL)hasVisibleWindows
{
    (void)application;
    (void)hasVisibleWindows;
    if (m_reopen)
        m_reopen();
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender
{
    if (m_quit) {
        m_quit();
        return NSTerminateCancel;
    }
    if ([m_forwardDelegate respondsToSelector:@selector(applicationShouldTerminate:)])
        return [m_forwardDelegate applicationShouldTerminate:sender];
    return NSTerminateNow;
}

@end

namespace MacAppLifecycle
{

bool installDelegate(std::function<void()> reopen, std::function<void()> quit)
{
    if (!NSApp || !NSApp.delegate)
        return false;
    static QueMusicAppDelegateProxy *s_proxy = nil;
    if (!s_proxy) {
        s_proxy = [[QueMusicAppDelegateProxy alloc]
                    initWithForwardDelegate:NSApp.delegate
                                     reopen:std::move(reopen)
                                       quit:std::move(quit)];
        NSApp.delegate = s_proxy;
    }
    return true;
}

bool setDockIconVisible(bool visible)
{
    if (!NSApp)
        return false;
    const NSApplicationActivationPolicy policy = visible
        ? NSApplicationActivationPolicyRegular
        : NSApplicationActivationPolicyAccessory;
    if (NSApp.activationPolicy != policy
        && [NSApp setActivationPolicy:policy] != YES)
        return false;
    // 策略未变也不早退：主窗口显示路径上只要应用未激活就补一次强制自激活
    // （后台/终端拉起的进程系统不会自动激活，协作式 [NSApp activate] 会被搁置）。
    if (visible && !NSApp.isActive)
        activateApplication();
    return true;
}

void activateApplication()
{
    if (!NSApp)
        return;
    if (!NSApp.isActive) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    }
}

void wakeEventLoop()
{
    if (!NSApp)
        return;
    NSEvent *event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSZeroPoint
                                   modifierFlags:0
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:0
                                           data1:0
                                           data2:0];
    if (event)
        [NSApp postEvent:event atStart:YES];
}

void configureFloatingWindow(std::uintptr_t winId, bool staysOnTop, bool hasShadow)
{
    if (winId == 0)
        return;
    NSView *view = (__bridge NSView *)reinterpret_cast<void *>(winId);
    NSWindow *window = view ? view.window : nil;
    if (!window)
        return;

    window.hidesOnDeactivate = NO;
    window.hasShadow = hasShadow ? YES : NO;
    window.level = staysOnTop ? NSFloatingWindowLevel : NSNormalWindowLevel;
    window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces
                                | NSWindowCollectionBehaviorFullScreenAuxiliary;
    if ([window isKindOfClass:[NSPanel class]])
        ((NSPanel *)window).becomesKeyOnlyIfNeeded = YES;
}

} // namespace MacAppLifecycle
