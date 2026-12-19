// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// 列表行的连续选中底色：与收藏页 QListView 的选中段保持同一套观感。
// 连续选中的相邻行只在段首/段尾保留圆角，勾选/取消淡入淡出，点击再闪一层高光。
import QtQuick
import QueMusic 1.0

Rectangle {
    id: root

    property bool selected: false
    property bool joinTop: false      // 上一行也被选中：上圆角收平
    property bool joinBottom: false   // 下一行也被选中：下圆角收平
    property int cornerRadius: Style.cubeRadius

    readonly property real topRadius: root.joinTop ? 0 : root.cornerRadius
    readonly property real bottomRadius: root.joinBottom ? 0 : root.cornerRadius

    color: "transparent"

    // 选中底色：段内直角相接，只有段首/段尾有圆角
    Rectangle {
        id: selectBg
        anchors.fill: parent
        topLeftRadius: root.topRadius
        topRightRadius: root.topRadius
        bottomLeftRadius: root.bottomRadius
        bottomRightRadius: root.bottomRadius
        color: Theme.containColor
        opacity: root.selected ? 1 : 0
        // 选中/取消都淡入淡出，不再是“瞬间刷一块色”
        Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
    }

    // 点击瞬间的高光：单独一层，取消选中时也能看到
    Rectangle {
        id: flashRect
        anchors.fill: parent
        topLeftRadius: root.topRadius
        topRightRadius: root.topRadius
        bottomLeftRadius: root.bottomRadius
        bottomRightRadius: root.bottomRadius
        color: Theme.containOutColor
        opacity: 0
    }

    SequentialAnimation {
        id: flashAnimation
        NumberAnimation {
            target: flashRect
            property: "opacity"
            from: 0.18
            to: 0
            duration: 320
            easing.type: Easing.OutCubic
        }
    }

    function flash(): void {
        flashAnimation.restart()
    }

    // 委托被复用时复位高光，避免刚滑入的新行带着上一行的余辉
    function reset(): void {
        flashAnimation.stop()
        flashRect.opacity = 0
    }
}
