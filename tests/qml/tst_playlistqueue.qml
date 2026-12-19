// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 「播放 / 加入整张歌单」的分页计算回归测试。
// 这几个数算错会静默丢歌：界面照常提示「已加入 N 首」，但少了若干首。
//
// 运行：tests/qml-tests.sh

import QtQuick
import QtTest
import "../../components/playlistqueue.js" as PlaylistQueue

TestCase {
    id: testCase
    name: "PlaylistQueue"
    when: windowShown

    function test_bulk_size_uses_source_limit() {
        compare(PlaylistQueue.bulkSize(500, 2124), 500, "网易云：500 一页")
        compare(PlaylistQueue.bulkSize(20, 2124), 20, "默认音源：20 一页")
    }

    function test_bulk_size_never_exceeds_playlist() {
        compare(PlaylistQueue.bulkSize(500, 12), 12, "歌单比上限小，一页取完")
        compare(PlaylistQueue.bulkSize(500, 0), 500, "总数未知时用上限")
    }

    function test_bulk_size_floor_is_page_size() {
        compare(PlaylistQueue.bulkSize(1, 100), 20, "上限异常时回落到界面分页 20")
        compare(PlaylistQueue.bulkSize(0, 100), 20, "上限为 0 同样回落")
    }

    function test_page_count() {
        compare(PlaylistQueue.pageCount(2124, 500), 5, "2124 / 500 需要 5 页")
        compare(PlaylistQueue.pageCount(1000, 500), 2, "整除时不多请求")
        compare(PlaylistQueue.pageCount(20, 20), 1, "正好一页")
        compare(PlaylistQueue.pageCount(1, 20), 1, "不足一页也要一页")
        compare(PlaylistQueue.pageCount(0, 20), 0, "空歌单不请求")
    }

    function test_expected_after_page() {
        compare(PlaylistQueue.expectedAfterPage(1, 500, 2124), 500, "第一页 500")
        compare(PlaylistQueue.expectedAfterPage(3, 500, 2124), 1500, "第三页 1500")
        compare(PlaylistQueue.expectedAfterPage(5, 500, 2124), 2124, "最后一页按总数封顶")
        compare(PlaylistQueue.expectedAfterPage(2, 500, 700), 700, "总量小于页边界时封顶")
        compare(PlaylistQueue.expectedAfterPage(0, 500, 2124), 0, "还没请求时为 0")
    }


    function test_estimate_seconds() {
        // 大分页：一页约 1.2 秒；小分页：一页约 0.7 秒
        compare(PlaylistQueue.estimateSeconds(20, 500), 24, "网易云 1 万首 ≈ 24 秒")
        compare(PlaylistQueue.estimateSeconds(500, 20), 350, "小分页 1 万首 ≈ 350 秒")
        compare(PlaylistQueue.estimateSeconds(0, 20), 0, "空歌单不耗时")
    }

    function test_budget_thresholds() {
        // 短的直接做，用户无感
        compare(PlaylistQueue.needsConfirm(24), false, "24 秒不用问")
        compare(PlaylistQueue.isTooLarge(24), false, "24 秒不算太久")
        // 长一点的先问一句
        compare(PlaylistQueue.needsConfirm(350), true, "350 秒先问一句")
        compare(PlaylistQueue.isTooLarge(350), false, "350 秒还没到上限")
        // 太久的不做
        compare(PlaylistQueue.isTooLarge(601), true, "超过 10 分钟不做")
        compare(PlaylistQueue.needsConfirm(601), false, "超过上限时不再走确认分支")
    }

    function test_human_duration_has_no_jargon() {
        // 给用户看的文案里不能出现「请求」「页」这类词
        const texts = [
            PlaylistQueue.humanDuration(10),
            PlaylistQueue.humanDuration(70),
            PlaylistQueue.humanDuration(350),
            PlaylistQueue.humanDuration(900)
        ]
        for (let i = 0; i < texts.length; ++i) {
            compare(texts[i].indexOf("请求"), -1, "不含「请求」")
            compare(texts[i].indexOf("页"), -1, "不含「页」")
        }
        compare(PlaylistQueue.humanDuration(10), "不到 1 分钟", "短操作")
        compare(PlaylistQueue.humanDuration(70), "1 分钟", "一分钟档")
        compare(PlaylistQueue.humanDuration(350), "6 分钟", "六分钟档")
    }

    function test_last_page_is_not_overshoot() {
        // 关键回归点：最后一页的期望值必须等于歌单总数，
        // 否则 bulkAdvanced() 会永远等不到 count >= want，一直卡住直到超时。
        const total = 2124;
        const size = PlaylistQueue.bulkSize(500, total);
        const pages = PlaylistQueue.pageCount(total, size);
        compare(PlaylistQueue.expectedAfterPage(pages, size, total), total,
                "最后一页期望值等于总数")
    }
}
