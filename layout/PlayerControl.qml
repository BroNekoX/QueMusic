// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
import QtQuick
import QtQuick.Templates
import QtQuick.Effects
import QueMusic 1.0

//底部控制栏
Rectangle {
    id: musicControlMin
    height: 78
    color: Style.noOpacityControl ? (Style.coverColorControl ? mainColor : Theme.primaryColor) : Theme.primaryBlurColor
    clip: false
    property int musicInfoX: 100
    property alias playerBarSlot: playerRow
    signal centerChange()
    property color mainColor: Qt.hsva(Theme.themeColor.hsvHue, Theme.themeColor.hsvSaturation * 0.6, Options.darkis ? Theme.themeColor.hsvValue * 0.5 + 0.1 : Theme.themeColor.hsvValue * 0.5 + 0.2, 1.0);
    property color secondColor: Qt.hsva(mainColor.hsvHue + 0.05, mainColor.hsvSaturation * 0.8, mainColor.hsvValue + 0.08, 1.0);
    property color iconColor: Style.noOpacityControl && Style.coverColorControl ? "#dae8e8ec" : Theme.textColor

    gradient: color === mainColor ? controlGradient : null
    Gradient {
        id: controlGradient
        orientation: Gradient.Horizontal
        GradientStop { position: 0.1; color: musicControlMin.mainColor }
        GradientStop { position: 0.8; color: musicControlMin.secondColor }
    }

    // 秒级中间层：position 以 20Hz 刷新，直接绑到文本会每秒重建字符串 20 次
    readonly property int posSec: Math.floor(Playback.player.position / 1000)

    readonly property string mediaTime: {
        const seconds = posSec % 60;
        return Math.floor(posSec / 60) + ':' + (seconds < 10 ? '0' + seconds : seconds);
    }

    function parseArtists(raw: string): var {
        const parts = raw.split(/\s*[\/、,，&;&；]\s*/);
        const list = [];
        list.push("搜索")
        for(let i = 0; i < parts.length; i++) {
            const s = parts[i].trim();
            if(s && list.indexOf(s) === -1) {
                list.push(s);
            }
        }
        return list;
    }

    // 统一搜索入口
    function doSearchSongsMessage(name: string): void {
        MusicApi.searchSongsResults.clear();
        Options.mainSearchInput.text = name;
        Options.searchText = name;
        Options.searchTab = 0;
        MusicApi.nowIndex = 0;
        mainContent.contentIndexed(6);
        MusicApi.searchSongs(name, MusicApi.nowIndex, 1, 20);
        Options.exitIndex = 1;
    }

    function changeColor(tocolor: color): void {
        colorChangeAnime.running = false;
        colorChangeAnime.to = tocolor;
        colorChangeAnime.running = true;

    }

    ColorAnimation {
        id: colorChangeAnime
        duration: 360
        target: musicControlMin
        property: "mainColor"
        easing.type: Easing.OutCubic
    }

    Rectangle {
        z: 4
        x: 0
        y: -90
        height: 92
        width: musicControlMin.width
        opacity: progressSlider.displayAll ? 0.2 : 0
        visible: opacity !== 0
        Behavior on opacity { NumberAnimation { duration: 100 } }

        gradient: Gradient {
            GradientStop { position: 0.0; color: "transparent" }
            GradientStop { position: 1.0; color: Theme.textColor }
        }
    }

    Rectangle {
        y: progressSlider.displayAll ? -2 : 0
        x: 0
        z: 5
        width: musicControlMin.width
        height: progressSlider.displayAll ? 6 : 2
        color: Theme.sideColor
    }

    // 控制条
    Slider {
        id: progressSlider
        x: 0
        y: -10
        z: 6
        height: 23
        width: musicControlMin.width
        from: 0
        to: Playback.player.duration > 0 ? Playback.player.duration : 1 // 避免除零错误
        value: pressed ? null : Playback.player.position
        visible: Playback.player.onMedia
        live: true
        padding: 0
        property bool displayAll: hovered || pressed

        // 鼠标在滑条内的位置（悬停预览时气泡跟随它）
        HoverHandler {
            id: progressHover
        }

        // 气泡中心 x：悬停跟鼠标（HoverHandler.point），拖动跟手柄（拖动中手柄即鼠标位置；
        // HoverHandler 只收 hover 事件，按下拖动时 Slider 独占指针，其 point 不再更新）
        readonly property real tipCenterX: pressed
            ? progressHandle.x + progressHandle.width / 2
            : progressHover.point.position.x

        // 提示文案：拖动显示 seek 目标时间，悬停显示鼠标位置对应的时间
        readonly property string tipTimeText: {
            if (pressed) {
                const target = pendingSeekMs >= 0 ? pendingSeekMs : value
                return Playback.fmt(target > 0 ? target : 0)
            }
            if (Playback.player.duration <= 0)
                return "00:00"
            const ratio = width > 0 ? Math.max(0, Math.min(1, progressHover.point.position.x / width)) : 0
            return Playback.fmt(ratio * Playback.player.duration)
        }

        // 拖动/点击只在松手时 seek 一次，避免每一步都触发真实 seek 造成卡顿；
        // pressed 为 false 的 moved 来自键盘步进，保持即时生效。
        // 用属性捕获最终位置：松手瞬间 value 绑定(pressed ? null : position)会立刻复位
        property real pendingSeekMs: -1
        onMoved: {
            pendingSeekMs = value
            if (!pressed)
                Playback.player.position = value
        }
        onPressedChanged: {
            if (pressed || pendingSeekMs < 0)
                return
            Playback.player.position = pendingSeekMs
            pendingSeekMs = -1
        }

        // 背景轨道
        background: Rectangle {
            x: 0
            y: progressSlider.displayAll ? 8 : 10
            width: progressSlider.visualPosition * progressSlider.width
            height: progressSlider.displayAll ? 6 : 2
            color: Theme.themeColor
        }

        // 手柄
        handle: Rectangle {
            id: progressHandle
            visible: progressSlider.displayAll// ? 1 : 0
            x: progressSlider.leftPadding + progressSlider.visualPosition * (progressSlider.availableWidth-width)
            y: 2
            implicitWidth: 18
            implicitHeight: 18
            radius: 9
            color: "#ffffff"
            border.color: Theme.themeColor
            border.width: 2.5
        }

        // 时间提示气泡：水平跟随鼠标位置并钳制在滑条范围内（不再跟随播放进度手柄）
        Rectangle {
            visible: progressSlider.displayAll
            z: 10
            x: Math.max(0, Math.min(progressSlider.width - width, progressSlider.tipCenterX - width / 2))
            y: -30 // 原 handle.y(2) + 相对 handle 的 -32，保持原视觉位置
            height: 26
            width: progressTimeText.width + 16
            color: "#fcfdff"
            border.width: 2
            radius: height
            border.color: "#cccdcf"
            Text {
                id: progressTimeText
                anchors.centerIn: parent
                text: progressSlider.tipTimeText
                font.pixelSize: Style.text
                color: "#444547"
            }
        }
    }

    //音乐信息
    Item {
        id: musicinfo
        x: 0//musicControlMin.musicInfoX
        y: 14
        z: 1
        clip: false
        width: 300
        height: 50

        // 封面
        MultiEffect {
            z: 5
            width: 50
            height: 50
            clip: false
            x: 24
            source: image.status === Image.Ready ? image : Options.musicpic
            Image {
                id: image
                width: 50
                height: 50
                fillMode: Image.PreserveAspectCrop
                visible: false
                asynchronous: true
                cache: Config.picCache
                source: Playback.player.urlStr
                sourceSize: Qt.size(64, 64)
            }
            maskEnabled: true
            maskSource: maskpic
            maskThresholdMin: 0.5
            maskSpreadAtMin: 1.0
            Rectangle {
                id: maskpic
                width: 50
                height: 50
                color: "#000000"
                radius: 12
                layer.enabled: true
                visible: false
            }
        }

        Text {
            id: titleDisplay
            y: 0
            x: 88
            width: 136
            elide: Text.ElideRight
            height: 25
            text: Playback.musicTitle
            font.bold: true
            font.pixelSize: 15
            verticalAlignment: Text.AlignVCenter
            color: titleDisplayHover.hovered ? Theme.themeColor : musicControlMin.iconColor

            QTip {
                visible: titleDisplayHover.hovered
                text: "右键搜索 " + Playback.musicTitle
            }
            TapHandler {
                acceptedButtons: Qt.AllButtons
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onTapped: (a,button) => {
                    if (button === Qt.RightButton) {
                        // 右键保留原有搜索菜单
                        if(!Playback.musicTitle)  return;
                        titleMenu.popup();
                    } else {
                        musicControlMin.centerChange();
                    }
                }
            }
            HoverHandler {
                id: titleDisplayHover
                cursorShape: Qt.PointingHandCursor
            }
            // 右键弹出菜单再搜索，左键直接打开全屏播放器
            QMenu {
                id: titleMenu
                model: ["搜索歌曲名"]
                onClicked: (index) => {
                    musicControlMin.doSearchSongsMessage(Playback.musicTitle);
                }
            }
        }
        Text {
            id: artistDisplay
            y: 25
            x: 88
            width: 136
            elide: Text.ElideRight
            height: 25
            text: Playback.musicArtist
            font.bold: false
            font.pixelSize: 13
            verticalAlignment: Text.AlignVCenter
            color: artistDisplayHover.hovered ? Theme.themeColor : musicControlMin.iconColor

            QTip {
                visible: artistDisplayHover.hovered
                text: "右键搜索 " + Playback.musicArtist
            }
            TapHandler {
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onTapped: (a,button) => {
                    if (button === Qt.RightButton) {
                        // 右键保留原有搜索菜单（多歌手选择）
                        if(!Playback.musicArtist)  return; //本地音乐没有歌手信息时，忽略
                        const artists = musicControlMin.parseArtists(Playback.musicArtist);
                        artistMenu.model = artists;// 多歌手,弹菜单
                        artistMenu.popup();
                    } else {
                        musicControlMin.centerChange();
                    }
                }
            }
            HoverHandler {
                id: artistDisplayHover
                cursorShape: Qt.PointingHandCursor
            }
            //多位歌手时，显示菜单
            QMenu {
                id: artistMenu
                model: []
                onClicked: (index) => {
                    if(index === 0) {
                        musicControlMin.doSearchSongsMessage(Playback.musicArtist);
                    } else {
                        musicControlMin.doSearchSongsMessage(model[index]);
                    }
                }
            }
        }
        SButton {
            id: likeButton
            x: 224
            y: 5
            iconCharacter: "\uf0c8"
            width: 40
            height: 40
            radius: 40
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            // 听 favoriteRevision 重算：收藏夹弹窗改了归属后图标也能跟着变
            iconColor: {
                FavoriteSongs.favoriteRevision
                const q = Options.queue
                if (!q) return Theme.textColor
                const i = q.playListIndex
                if (i < 0 || i >= q.count) return Theme.textColor
                const e = q.get(i)
                return e && FavoriteSongs.isFavorite(e.path, "song") ? Theme.themeColor : musicControlMin.iconColor
            }
            onClicked: {
                const i = Options.queue.playListIndex
                if (i < 0 || i >= Options.queue.count) return
                const row = Options.queue.get(i)
                if (row.source === -1) { Options.warned("本地歌曲请使用本地收藏", 0); return }
                Options.favPicker.show({ id: row.path, title: Playback.musicTitle,
                                         artist: Playback.musicArtist, cover: Playback.player.urlStr,
                                         source: row.source,
                                         duration: Math.floor(Playback.player.duration / 1000) })
            }
            tipText: "收藏"
        }
        SButton {
            x: 266
            y: 5
            iconCharacter: "\uf011"
            width: 40
            height: 40
            radius: 40
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            visible: Options.queue.count > 0 && Options.queue.playListIndex >= 0
                     && Options.queue.playListIndex < Options.queue.count
                     && Options.queue.get(Options.queue.playListIndex).source !== -1
            onClicked: {
                if(Options.queue.get(Options.queue.playListIndex).path) {
                    // 音质交给 MusicApi 按设置选 hash，这里无需再分支
                    MusicApi.getMusicInfo(Options.queue.get(Options.queue.playListIndex).path,1);
                }
            }
            tipText: "下载"
        }
    }

    //中间控制
    Row {
        anchors.horizontalCenter: parent.horizontalCenter
        y: 16
        z: 3
        height: 46
        spacing: 4
        SButton {
            iconCharacter: Playback.cycleIcon
            width: 46
            height: 46
            radius: 46
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticon + 1
            onClicked: {
                Playback.cycleIndex = Playback.cycleIndex < 3 ? Playback.cycleIndex + 1 : 0;
            }
            tipText: Playback.cycleTip
        }
        SButton {
            iconCharacter: "\uf0dc"
            width: 46
            height: 46
            radius: 46
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticonH
            onClicked: Playback.previous()
            tipText: "上一首"
        }
        SButton {
            iconCharacter: Playback.inplay ? "\uf02f" : "\uf00e"
            width: 46
            height: 46
            radius: 46
            buttonColor: Style.coverColorControl && Style.noOpacityControl ? Theme.sideBlurColor : Theme.themeColor
            hoverColor: Theme.hoverColor
            iconColor: Style.coverColorControl && Style.noOpacityControl ? musicControlMin.iconColor : Theme.secondaryColor
            iconSize: Style.texticonH
            onClicked: Playback.togglePlay()
            tipText: Playback.inplay ? "暂停" : "播放"
            iconOpacity: Playback.isLoading ? 0 : 1
            Behavior on iconOpacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
            AnimatedImage {
                x: 12
                y: 12
                width: 22
                height: 22
                source: Options.darkis ? "qrc:/QueMusic/resources/loader-dark.gif" : "qrc:/QueMusic/resources/loader-light.gif"
                playing: Playback.isLoading
                visible: opacity !== 0
                opacity: 1 - parent.iconOpacity
            }
        }
        SButton {
            iconCharacter: "\uf0d9"
            width: 46
            height: 46
            radius: 46
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticonH
            onClicked: Playback.next(false)
            tipText: "下一首"
        }
        SButton {
            iconCharacter: "\uf0d0"
            width: 46
            height: 46
            radius: 46
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticon + 1
            onClicked: musicControlMin.openPlayerOptions()
            tipText: "播放器控制"
        }

    }

    //右侧栏
    Row {
        id: playerRow
        anchors.right: parent.right
        anchors.rightMargin: 24
        spacing: 2
        y: 20
        z: 2
        height: 40
        clip: false

        Text {
            height: 40
            width: 80
            text: musicControlMin.mediaTime + " / " + Playback.fmt(Playback.player.duration)
            font.bold: false
            font.pixelSize: 14
            verticalAlignment: Text.AlignVCenter
            horizontalAlignment: Text.AlignHCenter
            color: musicControlMin.iconColor
        }
        SButton {
            iconCharacter: "\uf0b6"
            width: 40
            height: 40
            radius: 40
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticon + 1
            onClicked: {
                if(musicInfo.visible) {
                    musicInfo.close();
                } else {
                    musicInfo.open();
                }
            }
            tipText: "音乐详情"
        }
        SButton {
            id: volumeBarBtn
            iconCharacter: "\uf043"
            width: 40
            height: 40
            radius: 40
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticon + 2
            onHoveredChanged: {
                if(hovered) {
                    vcTimer.restart();
                    hoverCloseTimer.stop(); // 回到按钮上，取消宽限关闭
                } else {
                    vcTimer.running = false;
                    // 悬停模式下离开按钮且不在浮窗上：进入关闭宽限。
                    // 老逻辑关闭判定只挂在浮窗内容上，光标从未进入浮窗就移开时永不关闭
                    if(volumeControl.visible && volumeControl.hoverMode && !popupHover.hovered)
                        hoverCloseTimer.restart();
                }
            }
            onClicked: {
                if(volumeControl.visible) {
                    volumeControl.close();
                } else {
                    volumeControl.hoverMode = false;
                    volumeControl.open();
                }
            }
            WheelHandler {
                onWheel: (event) => {
                    Playback.stepVolume(event.angleDelta.y > 0 ? Playback.volumeStep : -Playback.volumeStep)
                    event.accepted = true
                }
            }
        }
        SButton {
            iconCharacter: "\uf123"
            width: 40
            height: 40
            radius: 40
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticon + 1
            onClicked: {
                if(Options.desktop.visible) {
                    Options.desktop.close()
                } else {
                    Options.desktop.open()
                }
            }
            tipText: "桌面部件"
        }
        SButton {
            iconCharacter: "\uf098"
            width: 40
            height: 40
            radius: 40
            buttonColor: "transparent"
            hoverColor: Theme.hoverColor
            iconColor: musicControlMin.iconColor
            iconSize: Style.texticon + 2
            onClicked: {
                if(playList.visible) {
                    playList.close();
                } else {
                    playList.open();
                }
            }
            tipText: "播放列表"
        }
    }

    TapHandler {
        gesturePolicy: TapHandler.ReleaseWithinBounds
        onTapped: musicControlMin.centerChange();
    }

    // 收藏当前曲目：弹收藏夹选择
    function toggleFavorite(): void {
        const i = Options.queue.playListIndex;
        if(i < 0 || i >= Options.queue.count) return;
        const e = Options.queue.get(i);
        if(e.source === -1) {
            Options.warned("本地歌曲请使用本地收藏", 0);
            return;
        }
        Options.favPicker.show({ id: e.path, title: Playback.musicTitle, artist: Playback.musicArtist,
                                 cover: Playback.player.urlStr, source: e.source,
                                 duration: Math.floor(Playback.player.duration / 1000) });
    }

    function openPlayerOptions(): void { playerOptions.open() }

    Timer {
        id: vcTimer
        interval: 320
        onTriggered: {
            if(!volumeControl.visible) {
                volumeControl.hoverMode = true;
                volumeControl.open();
            }
        }
    }

    // 悬停模式的关闭宽限：浮窗 enter 动画会从光标下滑过、快速划过也可能瞬间失 hover，
    // 宽限期内回到浮窗或底部音量按钮就取消关闭
    Timer {
        id: hoverCloseTimer
        interval: 200
        onTriggered: {
            if(volumeControl.visible && volumeControl.hoverMode
               && !popupHover.hovered && !volumeBarBtn.hovered)
                volumeControl.close();
        }
    }

    ToolTip {
        id: volumeControl
        parent: Overlay.overlay
        margins: 0
        width: 180
        height: 40
        padding: 0 // 内容布局在 contentItem 内手动留边，让保活判定覆盖整个浮窗
        delay: 0
        closePolicy: Popup.CloseOnPressOutside
        x: parent.width - 230
        y: parent.height - 110
        property bool hoverMode: false
        background: QBlurCard {
            anchors.fill: parent
            clip: false
            blurMax: 48
            borderRadius: 23
            blurSource: Options.mainLayout
            shadowEffect: true
            rectXy: Qt.rect(volumeControl.x, volumeControl.y, 180, 40)
        }
        contentItem: Item {
            z: 1
            // 保活判定挂在静音按钮与滑条的共同祖先上：Qt 的 hover 只投递给
            // 光标下最顶层可 hover 项及其祖先链，兄弟层（如背景）收不到，
            // 在控件之间移动时祖先的 hovered 不会翻转（已用 qmltest 验证）
            HoverHandler {
                id: popupHover
                onHoveredChanged: {
                    if(hovered)
                        hoverCloseTimer.stop();
                    else if(volumeControl.hoverMode)
                        hoverCloseTimer.restart();
                }
            }
            SButton {
                id: muteToggle
                x: 10
                anchors.verticalCenter: parent.verticalCenter
                width: 28
                height: 28
                radius: 28
                buttonColor: "transparent"
                hoverColor: Theme.hoverColor
                iconColor: musicControlMin.iconColor
                iconSize: Style.texticon + 1
                iconCharacter: Playback.muted || Playback.volume <= 0.001 ? "\uf040" : "\uf043"
                onClicked: Playback.toggleMute()
            }
            QSlider {
                id: volumeSlider
                x: 44
                width: parent.width - x - 40 // 等效原 rightPadding: 40 的右边距
                height: parent.height
                to: 100
                valueText: Math.floor(value)
                value: Playback.muted ? 0 : Playback.volume * 100
                onMoved: {
                    Playback.setVolume(value / 100);
                    Playback.muted = value <= 0.001;
                }
            }
        }
        enter: Transition {
            NumberAnimation { property: "y"; duration: 320; from: volumeControl.parent.height - 88; to: volumeControl.parent.height - 110; easing.type: Easing.OutExpo }
            NumberAnimation { property: "opacity"; duration: 320; from: 0; to: 1; easing.type: Easing.OutExpo }
        }
        exit: Transition {
            NumberAnimation { property: "y"; duration: 160; to: volumeControl.parent.height - 88; easing.type: Easing.InCubic }
            NumberAnimation { property: "opacity"; duration: 160; to: 0; easing.type: Easing.InCubic }
        }
    }

    PlayList {
        id: playList
        model: Options.queue
    }

    PlayerOptions {
        id: playerOptions
    }

    MusicInfo {
        id: musicInfo
    }
}
