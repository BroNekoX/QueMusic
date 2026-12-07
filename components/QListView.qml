// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// 在线音乐列表：歌曲与歌单共用（isList 区分）。
// 收藏 / 加入播放列表 / 下一首 / 下载 / 信息弹窗在此内部完成，页面只接 onClicked 与 onEnded。
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import QueMusic 1.0

ListView {
    id: view
    topMargin: 6
    bottomMargin: 24
    rightMargin: 16
    acceptedButtons: Qt.NoButton
    property int scrollToY: view.contentY
    property list<string> headerModel: isList ? ["标题","创建者","曲目","操作"] : ["标题","歌手","时长","操作"]
    property list<string> menuModel: isList ? ["收藏","歌单信息"] : ["下载到本地","下一首播放","添加到列表","收藏","歌曲信息"]
    property list<int> selectedIndices: []
    // Set 只在选择态变化时重建一次；delegate 的 color 绑定只做 O(1) 查询。
    readonly property var selectedSet: new Set(selectedIndices)
    // 连续选中段：相邻的选中行拼成一块，只有段首/段尾保留圆角。
    // 每项记录本行在段内的位置（first/last）。
    readonly property var selectionRuns: {
        const picked = []
        const seen = new Set()
        for (let i = 0; i < selectedIndices.length; ++i) {
            const idx = selectedIndices[i]
            if (!seen.has(idx)) {
                seen.add(idx)
                picked.push(idx)
            }
        }
        picked.sort((a, b) => a - b)
        const runs = new Map()
        let first = -1
        let last = -1
        const commit = function (end) {
            for (let i = first; i <= end; ++i) {
                runs.set(i, {
                    first: i === first,
                    last: i === end
                })
            }
        }
        for (let k = 0; k < picked.length; ++k) {
            const idx = picked[k]
            if (first < 0) {
                first = idx
                last = idx
            } else if (idx === last + 1) {
                last = idx
            } else {
                commit(last)
                first = idx
                last = idx
            }
        }
        if (first >= 0)
            commit(last)
        return runs
    }
    // 选中段的圆角只加在首尾；行内用纯色，避免逐行色块在交界处叠出深色带
    property int selectRadius: Style.cubeRadius
    property bool selectMode: false   // 选择模式：点击行时给一次高光反馈
    property bool isList: false
    property bool rowActions: true   // 行尾收藏/加入列表按钮（MV 行关闭）
    property int artistX: width / 2 - 32
    property int toolX: width - 210
    property string toolText0: "\uf095"  // 行尾按钮：加入播放列表 / 歌单信息
    property string toolText1: "\uf0c8"  // 行尾按钮：收藏（未收藏时为空心）
    property alias menu: menu
    property bool isEnd: false
    property bool toolHandler: false   // 返回 true 表示页面自行处理，跳过内置动作
    property bool menuHandler: false
    readonly property string favType: isList ? "playlist" : "song"
    readonly property var favModel: isList ? FavoritePlaylists : FavoriteSongs
    readonly property var localDriveRe: /^[a-zA-Z]:[\\/]/
    contentWidth: view.width - 16
    synchronousDrag: true
    reuseItems: true
    onDraggingChanged: view.scrollToY = view.contentY
    signal toolClicked(int choice,int index)
    signal menuClicked(int choice,int index)

    // 回到顶部并同步 scrollToY，防止滚轮动画把 contentY 拉回过期位置
    function scrollTop(): void {
        listViewAnime.stop();
        scrollToY = view.originY - view.topMargin;
        contentY = view.originY - view.topMargin;
    }
    signal clicked(int index)
    signal ended()

    onAtYEndChanged: {
        if (atYEnd && !MusicApi.loadState && count !== 0) ended();
    }

    // 行取值：先认在线模型的 hash，再认本地模型的 songId / path / fileUrl
    function itemAt(i: int): var { return view.model && i >= 0 ? view.model.get(i) : null }
    function keyOf(it: var): string {
        return it ? (it.hash || it.songId || it.path || it.fileUrl || it.id || "") : ""
    }
    function titleOf(it: var): string { return it ? (it.title || it.name || "") : "" }
    function artistOf(it: var): string { return it ? (it.artist || "") : "" }
    function coverOf(it: var): string {
        const s = it && it.cover ? String(it.cover).replace("{size}", "256") : ""
        return s
    }
    // 源：模型未给出时按 key 推断，本地路径记为 -1
    function sourceOf(it: var): var {
        if (it && it.source !== undefined) return it.source
        const k = keyOf(it)
        return (k.indexOf("file:") === 0 || localDriveRe.test(k)) ? -1 : MusicApi.songSource
    }
    // 收藏状态来自内存 id 集合（FavoritesModel 在 DB 线程预先填好），可放心逐行绑定
    function isFav(i: int): bool {
        const it = itemAt(i)
        return !!it && favModel.isFavorite(keyOf(it), favType)
    }

    function toggleFavorite(i: int): void {
        const it = itemAt(i)
        const key = keyOf(it)
        if (!key) return
        // 歌曲：弹收藏夹选择；歌单：不涉及收藏夹，仍直接切换
        if (!view.isList) {
            Options.favPicker.show({ id: key, title: titleOf(it), artist: artistOf(it),
                                     cover: coverOf(it), source: sourceOf(it),
                                     duration: it.duration || 0 })
            return
        }
        if (isFav(i))
            favModel.removeFavorite(key, favType)
        else
            favModel.addFavorite(key, titleOf(it), artistOf(it), coverOf(it), sourceOf(it),
                                 it.duration || 0, favType)
    }
    function enqueue(i: int, next: bool): void {
        const it = itemAt(i)
        const key = keyOf(it)
        if (!key) return
        const row = { name: titleOf(it), path: key, artist: artistOf(it), source: sourceOf(it) }
        if (next) {
            Playback.playNext(row.name, row.path, row.artist, row.source)
            Options.warned("已设为下一首播放", 1)
        } else {
            Options.warned(Playback.enqueue(row.name, row.path, row.artist, row.source) ? "已加入播放列表" : "已在播放列表中", 1)
        }
    }
    function download(i: int): void {
        const it = itemAt(i)
        if (!it) return
        if (MusicApi.downloadSong(it, sourceOf(it)))
            Options.warned("已开始下载", 1)
    }
    function showInfo(i: int): void {
        const it = itemAt(i)
        if (!it) return
        Options.songInfo.show(it, view.isList)
    }

    // 菜单索引：歌单 0 收藏 / 1 信息；歌曲 0 下载 / 1 下一首 / 2 加入列表 / 3 收藏 / 4 信息
    function runMenuAction(choice: int): void {
        const i = menu.index
        if (menuHandler) {
            view.menuClicked(choice,i);
            return;
        }
        if (view.isList) {
            if (choice === 0) toggleFavorite(i)
            else showInfo(i)
        } else if (choice === 0) download(i)
        else if (choice === 1) enqueue(i, true)
        else if (choice === 2) enqueue(i, false)
        else if (choice === 3) toggleFavorite(i)
        else showInfo(i)
    }
    function runToolAction(i: int, tool: int): void {
        if (toolHandler) {
            view.toolClicked(tool,i);
            return;
        }
        if (tool === 1) toggleFavorite(i)
        else if (view.isList) showInfo(i)
        else enqueue(i, false)
    }

    footer: Item {
        width: ListView.view.width
        height: 32
        visible: view.isEnd
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            text: "没有更多了~"
            color: Theme.textColor
            font.pixelSize: Style.text
        }
    }
    QMenu {
        id: menu
        model: view.menuModel
        onClicked: (i) => view.runMenuAction(i)
    }

    // 收藏结果由模型回执：成功才提示已收藏，失败直接把原因显示出来
    Connections {
        target: FavoriteSongs
        function onFavoriteChanged(id: string, type: string, favorite: bool): void {
            if (type === view.favType)
                Options.warned("收藏已更新", 1)
        }
        function onErrorOccurred(message: string): void { Options.warned(message, 0) }
    }

    QScrollBar.vertical: QScrollBar {
        id: viewBar
        parent: view
        anchors.top: view.top
        anchors.right: view.right
        anchors.bottom: view.bottom
        onPressedChanged: {
            view.scrollToY = view.contentY
        }
    }
    WheelHandler {
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        readonly property real wheelHeightCount: Theme.wheelStep
        readonly property int scrollBottom: view.contentHeight - view.height + view.bottomMargin + view.originY
        onWheel: (event) => {
            listViewAnime.running = false;
            view.scrollToY = Math.max(view.originY - view.topMargin, Math.min( view.scrollToY - (event.angleDelta.y * wheelHeightCount), scrollBottom));
            viewBar.active = true;
            event.accepted = true;
            listViewAnime.running = true;
        }
    }

    NumberAnimation {
        id: listViewAnime
        target: view
        property: "contentY"
        duration: 240
        to: view.scrollToY
        easing.type: Easing.OutCubic
        onFinished: viewBar.active = false
    }

    header: Item {
        width: view.width
        height: 36
        Text {
            x: 72
            height: 36
            text: view.headerModel[0]
            color: Theme.textColor
            font.pixelSize: Style.textTip
            font.weight: Font.DemiBold
            verticalAlignment: Text.AlignVCenter
        }
        Text {
            x: view.artistX
            height: 36
            text: view.headerModel[1]
            color: Theme.textColor
            font.pixelSize: Style.textTip
            font.weight: Font.DemiBold
            verticalAlignment: Text.AlignVCenter
        }
        Text {
            x: view.width - 74
            height: 36
            text: view.headerModel[2]
            color: Theme.textColor
            font.pixelSize: Style.textTip
            font.weight: Font.DemiBold
            verticalAlignment: Text.AlignVCenter
        }
        Rectangle {
            width: parent.width - 16
            height: 1
            color: Theme.sideBlurColor
            y: 35
        }
    }

    displaced: Transition {
        id: listDisplacedAnime
        SequentialAnimation {
            PauseAnimation {
                duration: {
                    const vt = listDisplacedAnime.ViewTransition;
                    const ti = vt.targetIndexes;
                    const base = (ti && ti.length > 0) ? ti[0] : vt.index;
                    return Math.min(Math.abs(vt.index - base), 8) * 30;
                }
            }
            NumberAnimation {
                properties: "y"
                duration: 240
                easing.type: Easing.Bezier; easing.bezierCurve: [ 0.23, 0.06, 0.00, 1.00, 1, 1 ]
            }
        }
    }
    add: Transition {
        ParallelAnimation {
            NumberAnimation {
                properties: "transY"
                from: 60
                to: 0
                duration: 320
                easing.type: Easing.OutQuint
            }
            NumberAnimation {
                properties: "opacity"
                from: 0
                to: 1
                duration: 280
                easing.type: Easing.OutCubic
            }
        }
    }

    delegate: Rectangle {
        id: listDel
        required property int index
        required property var model
        required property string title
        required property string artist
        required property string cover
        required property real duration

        readonly property string rowKey: {
            const m = listDel.model
            return m ? (m.hash || m.songId || m.path || m.fileUrl || m.id || "") : ""
        }
        readonly property int paytype: listDel.model && listDel.model.paytype !== undefined
                                       ? listDel.model.paytype : 0
        readonly property string displayCover: listDel.cover
            ? listDel.cover.replace("{size}", "64")
            : ""

        // 当前行所在的连续选中段；未选中时为 null
        readonly property var selRun: view.selectionRuns.get(listDel.index) || null
        readonly property bool isSelected: listDel.selRun !== null
        readonly property real edgeTopRadius: listDel.selRun && listDel.selRun.first ? view.selectRadius : 0
        readonly property real edgeBottomRadius: listDel.selRun && listDel.selRun.last ? view.selectRadius : 0
        readonly property real hoverTopRadius: listDel.isSelected ? listDel.edgeTopRadius : Style.labelRadius
        readonly property real hoverBottomRadius: listDel.isSelected ? listDel.edgeBottomRadius : Style.labelRadius

        readonly property bool isFav: {
            view.favModel.favoriteRevision
            return listDel.rowKey !== "" && view.favModel.isFavorite(listDel.rowKey, view.favType)
        }

        readonly property string durationText: view.isList
            ? (listDel.duration > 0 ? listDel.duration + "首" : "")
            : Playback.fmt(listDel.duration * 1000)

        height: 60
        width: ListView.view.width - 16
        color: "transparent"
        property int transY: 0
        transform: Translate { y: listDel.transY }

        // reuseItems 下非 model 提供的属性不会随复用自动恢复，按官方建议手动复位
        ListView.onReused: {
            listDel.transY = 0;
            listDel.opacity = 1;
            selectFlashAnime.stop();
            selectFlash.opacity = 0;
        }
        ListView.onPooled: {
            listDel.transY = 0;
            listDel.opacity = 1;
            selectFlashAnime.stop();
            selectFlash.opacity = 0;
        }

        // 连续选中段：段内直角相接，只有段首/段尾有圆角。
        // 整段同一块纯色，不画渐变、不留负边距——相邻行不会有 1px 重叠，
        // 也就不会在交界处叠出一条更深的色带。
        Rectangle {
            id: selectBg
            anchors.fill: parent
            topLeftRadius: listDel.edgeTopRadius
            topRightRadius: listDel.edgeTopRadius
            bottomLeftRadius: listDel.edgeBottomRadius
            bottomRightRadius: listDel.edgeBottomRadius
            color: Theme.containColor
            opacity: listDel.isSelected ? 1 : 0
            // 选中/取消都淡入淡出，不再是“瞬间刷一块色”
            Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
        }

        // 点击的一瞬间再闪一层高光，让“勾上/取消”有明确的点击反馈。
        // 由页面通过 selectMode 打开；点击时直接触发，不依赖 isSelected 的首次绑定。
        Rectangle {
            id: selectFlash
            anchors.fill: parent
            topLeftRadius: listDel.edgeTopRadius
            topRightRadius: listDel.edgeTopRadius
            bottomLeftRadius: listDel.edgeBottomRadius
            bottomRightRadius: listDel.edgeBottomRadius
            color: Theme.containOutColor
            opacity: 0
        }
        SequentialAnimation {
            id: selectFlashAnime
            NumberAnimation {
                target: selectFlash
                property: "opacity"
                from: 0.18
                to: 0
                duration: 320
                easing.type: Easing.OutCubic
            }
        }

        MultiEffect {
            source: image.status === Image.Ready ? image : Options.musicpic

            Image {
                id: image
                source: listDel.displayCover
                width: 44
                height: 44
                sourceSize: Qt.size(64,64)
                cache: Config.picCache
                fillMode: Image.PreserveAspectCrop
                visible: false
            }
            y: 8
            x: 8
            width: 44
            height: 44
            maskEnabled: true
            maskSource: mask
            // 边缘抗锯齿
            maskThresholdMin: 0.5
            maskSpreadAtMin: 1.0
        }

        Text {
            id: title
            x: 72
            width: view.artistX - 110
            text: listDel.title || "Unknown"
            color: Theme.fontColor
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            font.pixelSize: Style.textmain
            anchors.verticalCenter: parent.verticalCenter
        }
        Rectangle {
            color: Theme.containColor
            x: title.implicitWidth > title.width ? title.width + 75 : title.implicitWidth + 85
            y: 20
            width: 32
            height: 18
            radius: 9
            // VIP 角标：paytype === 3 是 ApiCommon::kPaytypePaid（见 api/ApiCommon.h 的约定）。
            visible: listDel.paytype === 3
            Text {
                text: "VIP"
                anchors.centerIn: parent
                color: Theme.themeColor
                font.pixelSize: 9
                font.weight: Font.DemiBold
            }
        }
        Text {
            x: view.artistX
            width: view.artistX - 128
            text: listDel.artist || "Unknown"
            color: Theme.textColor
            font.weight: Font.Normal
            elide: Text.ElideRight
            font.pixelSize: Style.text
            anchors.verticalCenter: parent.verticalCenter
        }
        Text {
            x: view.width - 92
            width: 60
            text: listDel.durationText
            color: Theme.textColor
            font.bold: false
            elide: Text.ElideRight
            font.pixelSize: Style.text
            anchors.verticalCenter: parent.verticalCenter
            horizontalAlignment: Text.AlignHCenter
        }
        Rectangle {
            width: listDel.width
            height: 60
            topLeftRadius: listDel.hoverTopRadius
            topRightRadius: listDel.hoverTopRadius
            bottomLeftRadius: listDel.hoverBottomRadius
            bottomRightRadius: listDel.hoverBottomRadius
            color: Theme.hoverColor
            // 选中行不再叠悬停高光：半透明高光压在选择块上会混出一块深浅不一的色斑
            opacity: !listDel.isSelected && (hoverArea.hovered || menu.displayIndex === listDel.index) ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: 128; easing.type: Easing.OutCubic } }
            TapHandler {
                gesturePolicy: TapHandler.WithinBounds
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                onTapped: (a, button) => {
                    if (button === Qt.RightButton) {
                        menu.index = listDel.index;
                        view.menu.popup();
                    } else {
                        if (view.selectMode)
                            selectFlashAnime.restart();
                        view.clicked(listDel.index);
                    }
                    listDel.forceActiveFocus();
                }
            }
            HoverHandler {
                id: hoverArea
            }

            SButton {
                visible: view.rowActions
                iconCharacter: "\uf050"
                x: view.toolX
                y: 12
                width: 36
                height: 36
                radius: 18
                buttonColor: "transparent"
                hoverColor: Theme.hoverColor
                tipText: "更多"
                onClicked: {
                    menu.index = listDel.index
                    view.menu.popup()
                }
            }
            SButton {
                visible: view.rowActions
                iconCharacter: view.toolText1 // 图标固定
                iconColor: listDel.isFav ? Theme.themeColor : Theme.textColor
                x: view.toolX + 38
                y: 12
                width: 36
                height: 36
                radius: 18
                buttonColor: "transparent"
                hoverColor: Theme.hoverColor
                tipText: "收藏"
                onClicked: view.toggleFavorite(listDel.index)
            }
            SButton {
                visible: view.rowActions
                iconCharacter: view.toolText0
                x: view.toolX + 76
                y: 12
                width: 36
                height: 36
                radius: 18
                buttonColor: "transparent"
                hoverColor: Theme.hoverColor
                tipText: view.isList ? "歌单信息" : "加入播放列表"
                onClicked: view.runToolAction(listDel.index, 0)
            }
        }
    }

    // 共享图片背景遮罩
    Rectangle {
        id: mask
        width: 44
        height: 44
        radius: 10
        color: "#000000"
        layer.enabled: true
        visible: false
    }
}
