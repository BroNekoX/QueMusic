// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 账户页「切平台 / 登录后刷新」的回归测试。
// 覆盖两件事：
//   1. 平台序号 → 登录态的映射（AccountSource.isLoggedIn）
//   2. 登录态变化只刷新当前平台（AccountSource.isCurrentPlatform）
//   3. 关键机制：在变更信号处理器里现场读取拿到的是**新值**；
//      账户页当年就是把绑定缓存值当成新值，才导致切平台后列表一直空着。
//
// 运行：tests/qml-account.sh（CI 里同样跑这一步）

import QtQuick
import QtTest
import "../../components/accountsource.js" as AccountSource

TestCase {
    id: testCase
    name: "AccountSource"
    when: windowShown

    // 假的 AccountManager：只提供六个登录态字段
    QtObject {
        id: fakeAccount
        property bool kugouLoggedIn: false
        property bool neteaseLoggedIn: false
        property bool bilibiliLoggedIn: false
        property bool qqLoggedIn: false
        property bool spotifyLoggedIn: false
        property bool appleLoggedIn: false
    }

    function init() {
        fakeAccount.kugouLoggedIn = false
        fakeAccount.neteaseLoggedIn = false
        fakeAccount.bilibiliLoggedIn = false
        fakeAccount.qqLoggedIn = false
        fakeAccount.spotifyLoggedIn = false
        fakeAccount.appleLoggedIn = false
    }

    function test_platform_mapping() {
        fakeAccount.kugouLoggedIn = true
        compare(AccountSource.isLoggedIn(0, fakeAccount), true, "0 = 酷狗")
        init()
        fakeAccount.neteaseLoggedIn = true
        compare(AccountSource.isLoggedIn(1, fakeAccount), true, "1 = 网易云")
        init()
        fakeAccount.bilibiliLoggedIn = true
        compare(AccountSource.isLoggedIn(2, fakeAccount), true, "2 = 哔哩哔哩")
        init()
        fakeAccount.qqLoggedIn = true
        compare(AccountSource.isLoggedIn(3, fakeAccount), true, "3 = QQ 音乐")
        init()
        fakeAccount.spotifyLoggedIn = true
        compare(AccountSource.isLoggedIn(4, fakeAccount), true, "4 = Spotify")
        init()
        fakeAccount.appleLoggedIn = true
        compare(AccountSource.isLoggedIn(5, fakeAccount), true, "5 = Apple Music")
    }

    function test_platform_mapping_is_not_shared() {
        // 只登录了网易云时，其它平台必须是未登录，避免串台
        fakeAccount.neteaseLoggedIn = true
        compare(AccountSource.isLoggedIn(0, fakeAccount), false, "酷狗不受网易云影响")
        compare(AccountSource.isLoggedIn(1, fakeAccount), true, "网易云已登录")
        compare(AccountSource.isLoggedIn(2, fakeAccount), false, "哔哩哔哩不受影响")
        compare(AccountSource.isLoggedIn(3, fakeAccount), false, "QQ 不受影响")
        compare(AccountSource.isLoggedIn(4, fakeAccount), false, "Spotify 不受影响")
        compare(AccountSource.isLoggedIn(5, fakeAccount), false, "Apple 不受影响")
    }

    function test_missing_account_is_logged_out() {
        compare(AccountSource.isLoggedIn(1, null), false, "没有 AccountManager 时一律未登录")
        compare(AccountSource.isLoggedIn(1, undefined), false, "undefined 同样按未登录处理")
    }

    function test_current_platform_gate() {
        compare(AccountSource.isCurrentPlatform(1, 1), true, "同平台要刷新")
        compare(AccountSource.isCurrentPlatform(1, 0), false, "别的平台登录变化不刷新当前页")
        compare(AccountSource.isCurrentPlatform(0, 5), false, "跨平台同样不刷新")
    }

    // 关键回归点：变更信号处理器里「现场读取」必须拿到新值。
    // 页面里就是靠这个把 reload() 的前提条件写对；如果改回读 loggedIn 绑定，
    // 这里会拿到 false，切平台后列表又会被跳过。
    Item {
        id: page
        property int platformSource: 0
        property bool seenInHandler: false
        property bool useStaleBinding: false

        readonly property bool loggedInBinding:
            AccountSource.isLoggedIn(platformSource, fakeAccount)

        onPlatformSourceChanged: {
            seenInHandler = useStaleBinding
                ? loggedInBinding
                : AccountSource.isLoggedIn(platformSource, fakeAccount)
        }
    }

    function test_live_read_inside_change_handler() {
        fakeAccount.neteaseLoggedIn = true
        page.platformSource = 0
        page.useStaleBinding = false
        page.platformSource = 1
        compare(page.seenInHandler, true, "信号处理器里现场读取拿到的是新值")
    }

    function test_stale_binding_is_the_old_bug() {
        // 记录反例：同一个处理器里读绑定，拿到的是切换前的值。
        // 这条断言在旧代码的写法下就是「列表不刷新」的机制。
        fakeAccount.neteaseLoggedIn = true
        page.platformSource = 0
        page.useStaleBinding = true
        page.platformSource = 1
        compare(page.seenInHandler, false, "读绑定会拿到切换前的旧值（旧 bug 的机制）")
    }
}
