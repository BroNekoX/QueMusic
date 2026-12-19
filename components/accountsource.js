// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 平台序号 → 账户登录态的映射，集中在这一处：新增音源只改这里。
//
// 调用方必须把 AccountManager 作为参数传进来，而不是先读 QML 里 `loggedIn`
// 这类绑定：绑定值在变更信号处理器里可能还是切换前的缓存，账户页曾经因此
// 把「切平台后刷新」整个跳过（列表一直停在「暂无内容」）。
//
// 放在 .js 里是为了能被 tests/qml/tst_accountsource.qml 直接单测。
.pragma library

function isLoggedIn(source, account) {
    if (!account)
        return false
    return source === 0 ? account.kugouLoggedIn
         : source === 1 ? account.neteaseLoggedIn
         : source === 2 ? account.bilibiliLoggedIn
         : source === 3 ? account.qqLoggedIn
         : source === 4 ? account.spotifyLoggedIn
         : account.appleLoggedIn
}

// 登录态变化只刷新「当前选中的那个平台」
function isCurrentPlatform(platformSource, source) {
    return platformSource === source
}
