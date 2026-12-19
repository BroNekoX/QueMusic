// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#pragma once

// macOS 播放态 App Nap 守护：播放期间持有一个延迟敏感 Activity，
// 防止窗口最小化 / 切走焦点时进程被降级、解码与网络线程被节流导致断音。
namespace MacPlaybackActivity
{
// 播放态切换时调用：true = 开始播放（申请 Activity），false = 暂停/停止（释放）
void setActive(bool active);
}
