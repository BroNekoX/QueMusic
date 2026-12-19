// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// 批量选择操作条：贴在列表右下角的紧凑浮动胶囊。
// 宽度由页面按按钮行内容计算（width = row.implicitWidth + 2 * padding），
// 不再铺满整行：浅色主题下不会出现一大块白底压住列表，左侧也不会空出突兀的留白。
import QtQuick
import QtQuick.Effects
import QueMusic 1.0

Rectangle {
    id: root

    // 左右内边距，页面计算宽度时与它保持一致
    readonly property int padding: 10

    height: 44
    radius: height / 2
    color: Theme.primaryColor
    border.width: 1
    border.color: Theme.borderColor

    RectangularShadow {
        anchors.fill: parent
        z: -1
        offset.x: 0
        offset.y: 4
        radius: root.radius
        blur: 20
        spread: 0
        color: Theme.shadowColor
    }
}
