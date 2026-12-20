// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
import QtQuick

import "../components/playlistqueue.js" as PlaylistQueue

import QueMusic 1.0

Item {
    id: root
    z: 20
    anchors.fill: parent
    visible: false

    property string id: ""
    property string cover: ""
    property string title: "MusicFolder"
    property string artist: "Artist"
    property string descript: "Description"
    property int duration: 0
    property int playcount: 0
    property int standTopMargin: 184
    property real transX: 0
    property int originX: 0
    property list<ParallelAnimation> animeOnList: [openAnime0,openAnime1]
    property list<ParallelAnimation> animeOutList: [closeAnime0,closeAnime1]
    property int animeType: Style.animeType
    transform: Translate { x: root.transX }
    Component.onCompleted: originX = mainTarget.x;

    property int winIndex: 1
    property Item mainTarget

    property int songSource: MusicApi.songSource
    default property alias content: loadWidget.sourceComponent



    function opened(info: var, source: int): void {
        if (!info)
            return;
        root.songSource = source;
        root.id = info.hash || info.id;
        root.title = info.title || "";
        root.artist = info.artist || "";
        root.cover = (info.cover || "").replace("{size}", "128");
        root.descript = info.album || "Not have Description";
        root.duration = info.duration || 0;
        root.playcount = info.playcount || 0;
        loadWidget.active = true;
        if (FavoritePlaylists.isFavorite(root.id, "playlist", root.songSource)) {
            favoriteButton.iconColor = Theme.themeColor
        } else {
            favoriteButton.iconColor = Theme.textColor
        }
    }
    function closed(): void {
        animeOnList[animeType].running = false;
        mainTarget.visible = true;
        animeOutList[animeType].running = true;
        Options.exitIndex -= 1;
    }

    // ── 整个歌单入队（播放 / 加入播放列表）──────────────────────────────
    // 歌单曲目是分页拉的，只把「当前已加载的 20 首」塞进队列，等于放不了整张歌单。
    // 这里按音源允许的最大分页逐页请求，全部到齐后一次性入队；逐页而非并发，
    // 保证队列顺序与歌单一致。
    //
    // 推进靠 playlistSong.countChanged 信号，不做定时轮询；bulkWatchdog 只在
    // 某一页迟迟不返回时兜底，避免界面一直卡在「正在加载」。
    property bool bulkLoading: false
    property bool bulkPlayOnReady: false
    property int bulkPage: 0
    property int bulkPages: 0
    property int bulkSize: 20
    property int bulkTarget: 0

    // 再点一次就能取消正在进行的加载（大歌单可能要几分钟）
    function queueWholePlaylist(playOnReady: bool): void {
        if (root.bulkLoading) {
            root.cancelBulk();
            return;
        }
        const total = root.duration;
        if (total <= 0) {
            Options.warned("歌单信息未加载，无法整体加入", 0);
            return;
        }
        const size = PlaylistQueue.bulkSize(MusicApi.playlistBulkLimit(root.songSource), total);
        const pages = PlaylistQueue.pageCount(total, size);
        const seconds = PlaylistQueue.estimateSeconds(pages, size);

        // 批量加载是「一次接一次地要数据」，大歌单会连着要几百次，容易被平台
        // 判成异常访问。所以：短的直接做，长一点先问一句，太久的不做。
        if (PlaylistQueue.isTooLarge(seconds)) {
            Options.warned("歌单过大，整体加入约需 "
                           + PlaylistQueue.humanDuration(seconds) + "，已取消", 2);
            return;
        }
        if (PlaylistQueue.needsConfirm(seconds) && Options.dialog) {
            Options.dialog.openSimpleDialog(
                "加载整个歌单",
                "共 " + total + " 首，加载约需 " + PlaylistQueue.humanDuration(seconds)
                    + "。过程中可再次点击按钮取消。",
                function() { root.startBulk(playOnReady); });
            return;
        }
        root.startBulk(playOnReady);
    }

    function startBulk(playOnReady: bool): void {
        const total = root.duration;
        root.bulkSize = PlaylistQueue.bulkSize(MusicApi.playlistBulkLimit(root.songSource), total);
        root.bulkTarget = total;
        root.bulkPages = PlaylistQueue.pageCount(total, root.bulkSize);
        root.bulkPage = 0;
        root.bulkPlayOnReady = playOnReady;
        root.bulkLoading = true;
        MusicApi.playlistSong.clear();
        Options.warned("歌单加载中（" + total + " 首）…", 1);
        root.nextBulkPage();
    }

    function cancelBulk(): void {
        if (!root.bulkLoading)
            return;
        bulkWatchdog.stop();
        bulkPace.stop();
        root.bulkLoading = false;
        Options.warned("已取消", 0);
    }

    function nextBulkPage(): void {
        root.bulkPage += 1;
        MusicApi.getPlaylistSongs(root.id, root.bulkPage, root.bulkSize, root.songSource);
        bulkWatchdog.restart();
    }

    // 每来一批数据就被 countChanged 调一次；数据没到齐就等下一次信号
    function bulkAdvanced(): void {
        if (!root.bulkLoading)
            return;
        const want = PlaylistQueue.expectedAfterPage(root.bulkPage, root.bulkSize, root.bulkTarget);
        if (MusicApi.playlistSong.count < want)
            return;
        if (root.bulkPage >= root.bulkPages) {
            root.finishBulk();
            return;
        }
        // 歇一下再要下一页：把突击变成匀速，降低被平台限流的概率
        bulkPace.restart();
    }

    function finishBulk(): void {
        bulkWatchdog.stop();
        root.bulkLoading = false;
        const loaded = MusicApi.playlistSong.count;
        const rows = [];
        for (let i = 0; i < loaded; ++i) {
            const item = MusicApi.playlistSong.get(i);
            if (!item || !item.hash)
                continue;
            rows.push({ name: item.title, path: item.hash,
                        artist: item.artist, source: item.source ?? root.songSource });
        }
        const added = rows.length > 0 ? Options.queue.appendBatch(rows) : 0;
        if (added === 0) {
            if (root.bulkPlayOnReady) {
                const first = MusicApi.playlistSong.get(0);
                if (first && first.hash)
                    MusicApi.playSong(first);
            } else {
                Options.warned("列表中的歌曲都已在播放列表中", 0);
            }
            return;
        }
        if (root.bulkPlayOnReady)
            Playback.playIndex(Options.queue.count - added);
        Options.warned(added === root.bulkTarget
                       ? "已加入播放列表（" + added + " 首）"
                       : "已加入播放列表（" + added + " / " + root.bulkTarget + " 首）", 1);
    }

    Connections {
        target: MusicApi.playlistSong
        enabled: root.bulkLoading
        function onCountChanged(): void { root.bulkAdvanced() }
    }

    // 两页之间主动停一下，让请求节奏均匀
    Timer {
        id: bulkPace
        interval: PlaylistQueue.PAGE_INTERVAL_MS
        repeat: false
        onTriggered: {
            if (root.bulkLoading)
                root.nextBulkPage();
        }
    }

    // 单页超时兜底：正常路径不会走到这里
    Timer {
        id: bulkWatchdog
        interval: 15000
        repeat: false
        onTriggered: {
            if (root.bulkLoading) {
                Options.warned("加载超时，已加入已获取的歌曲", 0);
                root.finishBulk();
            }
        }
    }

    Connections {
        target: Options
        enabled: root.visible
        function onExit(): void {
            if(Options.exitIndex <= root.winIndex) {
                root.animeOnList[root.animeType].running = false;
                root.mainTarget.visible = true;
                root.animeOutList[root.animeType].running = true;
            }
        }
    }

    ParallelAnimation {
        id: openAnime0
        onStarted: {
            root.transX = 0;
            root.mainTarget.x = root.originX;
        }

        NumberAnimation {
            target: root
            property: "scale"
            from: 0.8
            to: 1
            easing.type: Easing.OutExpo
            duration: 360
        }
        NumberAnimation {
            target: root
            property: "opacity"
            from: 0
            to: 1
            easing.type: Easing.OutExpo
            duration: 360
        }
        NumberAnimation {
            target: root.mainTarget
            property: "scale"
            from: 1
            to: 1.1
            duration: 100
        }
        NumberAnimation {
            target: root.mainTarget
            property: "opacity"
            from: 1
            to: 0
            duration: 100
        }
        onFinished: root.mainTarget.visible = false
    }
    ParallelAnimation {
        id: closeAnime0
        onStarted: {
            root.transX = 0;
            root.mainTarget.x = root.originX;
        }
        NumberAnimation {
            target: root
            property: "scale"
            from: 1
            to: 0.9
            duration: 100
        }
        NumberAnimation {
            target: root
            property: "opacity"
            from: 1
            to: 0
            duration: 100
        }
        NumberAnimation {
            target: root.mainTarget
            property: "scale"
            from: 1.2
            to: 1
            easing.type: Easing.OutExpo
            duration: 280
        }
        NumberAnimation {
            target: root.mainTarget
            property: "opacity"
            from: 0
            to: 1
            easing.type: Easing.OutExpo
            duration: 280
        }
        onFinished: {
            loadWidget.active = false
            root.visible = false
        }
    }

    ParallelAnimation {
        id: openAnime1
        onStarted: {
            root.scale = 1;
            root.mainTarget.scale = 1;
        }
        NumberAnimation {
            target: root
            property: "transX"
            from: 180
            to: 0
            easing.type: Easing.OutExpo
            duration: 420
        }
        NumberAnimation {
            target: root
            property: "opacity"
            from: 0
            to: 1
            easing.type: Easing.OutExpo
            duration: 420
        }
        NumberAnimation {
            target: root.mainTarget
            property: "x"
            from: root.originX
            to: root.originX - 180
            easing.type: Easing.InCubic
            duration: 120
        }
        NumberAnimation {
            target: root.mainTarget
            property: "opacity"
            from: 1
            to: 0
            easing.type: Easing.InCubic
            duration: 120
        }
        onFinished: root.mainTarget.visible = false
    }
    ParallelAnimation {
        id: closeAnime1
        onStarted: {
            root.scale = 1;
            root.mainTarget.scale = 1;
        }
        NumberAnimation {
            target: root
            property: "transX"
            from: 0
            to: 180
            duration: 100
        }
        NumberAnimation {
            target: root
            property: "opacity"
            from: 1
            to: 0
            duration: 100
        }
        NumberAnimation {
            target: root.mainTarget
            property: "x"
            from: root.originX - 180
            to: root.originX
            easing.type: Easing.OutExpo
            duration: 320
        }
        NumberAnimation {
            target: root.mainTarget
            property: "opacity"
            from: 0
            to: 1
            easing.type: Easing.OutExpo
            duration: 320
        }
        onFinished: {
            loadWidget.active = false
            root.visible = false
        }
    }

    Item {
        id: plHeader
        x: 8
        y: 8
        width: root.width - 16
        height: 160
        z: 10
        //radius: Style.cubeRadius
        //color: Theme.primaryColor
        /*RectangularShadow {
            anchors.fill: parent
            z: -1
            offset.x: 3
            offset.y: 3
            radius: Style.cubeRadius
            blur: 24
            spread: 0
            visible: true
            color: Theme.shadowColor
        }*/
        QPicture {
            y: 16
            x: 16
            width: 128
            height: 128
            radius: Style.cubeRadius
            image: root.cover
            MouseArea {
                anchors.fill: parent
                onClicked: Options.picWatch.dialog(root.cover,root.title);
            }
        }
        Text {
            x: 160
            y: 24
            width: plHeader.width - 220 - makerText.width
            height: 32
            elide: Text.ElideRight
            color: Theme.fontColor
            font.bold: true
            text: root.title
            font.pixelSize: Style.textH1
            verticalAlignment: Text.AlignVCenter
        }
        Text {
            id: makerText
            x: plHeader.width - width - 24
            y: 24
            height: 32
            color: Theme.textColor
            text: "创建者：" + root.artist
            font.pixelSize: Style.textmain
            verticalAlignment: Text.AlignVCenter
        }
        Text {
            x: 160
            y: 56
            width: plHeader.width - 220
            height: 44
            maximumLineCount: 3
            elide: Text.ElideRight
            color: Theme.textColor
            text: root.descript
            wrapMode: Text.Wrap
            font.pixelSize: Style.textmain
        }
        Rectangle {
            id: playInfoRectangle
            height: 36
            width: playCountRow.implicitWidth + 20
            x: plHeader.width - playCountRow.implicitWidth - 44
            y: 100
            radius: Style.labelRadius
            color: Theme.sideColor
            Row {
                id: playCountRow
                x: 10
                width: parent.width
                height: 36
                spacing: 8
                Text {
                    height: 36
                    text: "\uf00e"
                    font.pixelSize: Style.textmain
                    font.family: Fonts.icon
                    color: Theme.textColor
                    verticalAlignment: Text.AlignVCenter
                }
                Text {
                    height: 36
                    text: Math.floor(root.playcount / 10000) + "万  "
                    font.pixelSize: Style.textmain
                    color: Theme.textColor
                    verticalAlignment: Text.AlignVCenter
                }
                Text {
                    height: 36
                    text: String(root.duration) + "首"
                    font.pixelSize: Style.textmain
                    color: Theme.textColor
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }
        Row {
            id: controlRow
            x: 160
            y: 100
            height: 36
            spacing: 8
            QButton {
                height: 36; width: 96
                radius: Style.labelRadius
                iconCharacter: "\uf00e"
                text: "播放"
                shadowEnabled: false
                buttonColor: Theme.themeColor
                textColor: Theme.fullColor
                iconColor: Theme.fullColor
                tipText: "播放整个歌单（全部进播放列表）"
                onClicked: root.queueWholePlaylist(true)
            }
            SButton {
                width: 36
                height: 36
                radius: Style.labelRadius
                iconCharacter: "\uf095"
                buttonColor: Theme.sideColor
                tipText: "整个歌单加入播放列表"
                onClicked: root.queueWholePlaylist(false)
            }
            SButton {
                id: favoriteButton
                width: 36
                height: 36
                radius: Style.labelRadius
                iconCharacter: "\uf0c8"
                iconColor: Theme.textColor
                buttonColor: Theme.sideColor
                tipText: "收藏"
                onClicked: {
                    if (FavoritePlaylists.isFavorite(root.id, "playlist", root.songSource)) {
                        FavoritePlaylists.removeFavorite(root.id, "playlist", root.songSource);
                        Options.warned("已取消收藏", 0);
                        iconColor = Theme.textColor
                    } else {
                        FavoritePlaylists.addFavorite(root.id, root.title, root.artist, root.cover, root.songSource, root.duration, "playlist");
                        Options.warned("已收藏", 1);
                        iconColor = Theme.themeColor
                    }
                }
            }
        }
    }

    Loader {
        id: loadWidget
        active: false
        asynchronous: true
        onLoaded: {
            root.visible = true;
            root.animeOnList[root.animeType].start();
        }
    }
}
