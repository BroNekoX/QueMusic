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

        onMoved: {
            Playback.player.position = value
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
            visible: progressSlider.displayAll// ? 1 : 0
            x: progressSlider.leftPadding + progressSlider.visualPosition * (progressSlider.availableWidth-width)
            y: 2
            implicitWidth: 18
            implicitHeight: 18
            radius: 9
            color: "#ffffff"
            border.color: Theme.themeColor
            border.width: 2.5
            Rectangle {
                x: Math.max(0, Math.min(progressSlider.width - width, parent.x + parent.width / 2 - width / 2)) - parent.x
                y: - 32
                height: 26
                width: timeText.width + 16
                color: "#fcfdff"
                border.width: 2
                radius: height
                border.color: "#cccdcf"
                Text {
                    id: timeText
                    anchors.centerIn: parent
                    text: musicControlMin.mediaTime
                    font.pixelSize: Style.text
                    color: "#444547"
                }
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
                text: "右键搜索"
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
                text: "右键搜索"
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
            Behavior on iconOpacity { NumberAnimation { duration: 120; easing.type: Easing.OutCubic } }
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
                } else {
                    vcTimer.running = false;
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

    ToolTip {
        id: volumeControl
        parent: Overlay.overlay
        margins: 0
        width: 180
        height: 40
        verticalPadding: 5
        leftPadding: 10
        rightPadding: 40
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
        contentItem: QSlider {
            z: 1
            to: 100
            implicitWidth: 130
            implicitHeight: 36
            valueText: Math.floor(value)
            value: Playback.volume * 100
            onMoved: {
                Playback.setVolume(value / 100);
            }
            onHoveredChanged: {
                if(!hovered && volumeControl.hoverMode) {
                    volumeControl.close();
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
