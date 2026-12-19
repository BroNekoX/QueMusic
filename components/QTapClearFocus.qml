// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 被动点击失焦：点击落在当前聚焦的文本输入框之外时清掉残留焦点。被动 grab 不
// 消费点击，各控件照常响应；按压点移动超拖拽阈值 tap 自动取消，滑杆/滚动不会
// 误触发。宿主区域内的按钮（AbstractButton 默认 NoFocus）、卡片（Rectangle 不
// 处理鼠标）、列表项（MouseArea）点击时都不抢焦点，输入框 activeFocus 永不释
// 放，editingFinished 不触发导致「失焦才提交」的输入框（如缓存上限）不落盘——
// 在需要这行为的容器根部挂一个本组件即可。
// 清焦必须置 activeFocusItem.focus = false：contentItem 是 FocusScope，
// forceActiveFocus 会把焦点转发回原聚焦子项（实测清不掉）。
// 注意不能用 saypick 式「焦点是 TextInput 就跳过」的判断——Templates 的
// TextField 本身就是 TextInput 子类，该判断永远命中；这里改判「点击点是否在
// 聚焦框内」：在框内＝刚点了这个输入框（或点了另一个输入框、press 阶段焦点已
// 转移），不动；在框外＝残留焦点，清掉。快捷键录制中不抢焦点。
import QtQuick
import QueMusic 1.0

TapHandler {
    id: handler
    // 宿主项：组件根是 handler 时不走 Item 声明作用域，靠 QML 默认父子解析；
    // 个别挂点解析不到 parent 时可在调用处显式指定 host
    property Item host: parent

    onTapped: {
        if (Options.recordingShortCut)
            return
        const win = handler.host ? handler.host.Window.window : null
        const fi = win ? win.activeFocusItem : null
        if (!fi || !(fi instanceof TextInput || fi instanceof TextEdit))
            return
        const lp = fi.mapFromItem(null, point.scenePosition.x, point.scenePosition.y)
        if (lp.x >= 0 && lp.y >= 0 && lp.x <= fi.width && lp.y <= fi.height)
            return
        fi.focus = false
    }
}
