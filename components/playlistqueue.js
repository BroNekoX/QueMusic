// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 「播放 / 加入整张歌单」的分页计算。放在 .js 里是为了能被
// tests/qml/tst_playlistqueue.qml 直接单测——这几个数算错会静默丢歌，
// 界面上看不出来。
.pragma library

// 一页取多少首：音源上限与歌单总数取小，但不小于界面分页（20）
function bulkSize(limit, total) {
    const capped = Math.max(20, Math.floor(limit || 0))
    const count = Math.max(0, Math.floor(total || 0))
    return count > 0 ? Math.min(capped, count) : capped
}

// 需要请求多少页
function pageCount(total, pageSize) {
    const count = Math.max(0, Math.floor(total || 0))
    const size = Math.max(1, Math.floor(pageSize || 0))
    return Math.ceil(count / size)
}

// 第 page 页（从 1 开始）请求后，累计应该有多少首
function expectedAfterPage(page, pageSize, total) {
    const p = Math.max(0, Math.floor(page || 0))
    const size = Math.max(1, Math.floor(pageSize || 0))
    const count = Math.max(0, Math.floor(total || 0))
    return Math.min(p * size, count)
}

// 每页大概要多久（含网络往返和我们主动加的间隔）：
// 大分页（网易云 500 首）约 1.2 秒，小分页（20 首）约 0.7 秒。
function secondsPerPage(pageSize) {
    return Math.max(1, Math.floor(pageSize || 0)) >= 100 ? 1.2 : 0.7
}

// 预计总耗时（秒）。只用来给用户一个「大概多久」的说法。
function estimateSeconds(pages, pageSize) {
    const n = Math.max(0, Math.floor(pages || 0))
    return n * secondsPerPage(pageSize)
}

// 安全阈值：不是「慢不慢」，而是「连续请求太多会不会被平台限制」。
// 超过 30 秒先问一句；超过 10 分钟直接不做，让用户分批来。
var CONFIRM_SECONDS = 30
var MAX_SECONDS = 600

function needsConfirm(seconds) {
    const n = Math.max(0, seconds || 0)
    return n > CONFIRM_SECONDS && n <= MAX_SECONDS
}

function isTooLarge(seconds) {
    const n = Math.max(0, seconds || 0)
    return n > MAX_SECONDS
}

// 给人看的时长，只给数字和单位，句子由调用方组织
function humanDuration(seconds) {
    const n = Math.max(0, Math.round(seconds || 0))
    if (n < 45)
        return "不到 1 分钟"
    return Math.round(n / 60) + " 分钟"
}

// 两次请求之间主动歇一下，把「连着打」变成「匀速打」。
// 平台的风控看的是单位时间请求数，歇这一下比事后补救有用。
var PAGE_INTERVAL_MS = 350
