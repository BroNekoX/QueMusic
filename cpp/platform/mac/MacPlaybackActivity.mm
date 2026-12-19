// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "MacPlaybackActivity.h"

#import <Foundation/Foundation.h>

namespace MacPlaybackActivity
{

void setActive(bool active)
{
    static id<NSObject> s_activity = nil;
    NSProcessInfo *info = NSProcessInfo.processInfo;
    if (active) {
        if (!s_activity) {
            // UserInitiated：进程不进低优先级档；AllowingIdleSystemSleep：
            // 只保本应用调度，不阻止系统正常休眠；LatencyCritical：不做定时器合并
            const NSActivityOptions options = NSActivityUserInitiatedAllowingIdleSystemSleep
                                              | NSActivityLatencyCritical;
            s_activity = [info beginActivityWithOptions:options
                                                 reason:@"QueMusic audio playback"];
        }
    } else if (s_activity) {
        [info endActivity:s_activity];
        s_activity = nil;
    }
}

} // namespace MacPlaybackActivity
