// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
pragma ComponentBehavior: Bound
import QtQuick
import QueMusic 1.0

Item {
    id: favouritePage
    property int setMode: 0                 // 歌单选择：0 无 | 2 选择歌单
    property list<int> chooseIndex: []
    property var favSortOptions: [
        { label: "默认顺序", mode: 0, desc: false },
        { label: "标题 A→Z", mode: 1, desc: false },
        { label: "标题 Z→A", mode: 1, desc: true },
        { label: "歌手 A→Z", mode: 2, desc: false },
        { label: "歌手 Z→A", mode: 2, desc: true },
        { label: "时长 小→大", mode: 3, desc: false },
        { label: "时长 大→小", mode: 3, desc: true }
    ]
    signal scrollTop

    QSortModel {
        id: listSort
        model: FavoritePlaylists
        options: favouritePage.favSortOptions
        nameRole: "title"
    }

    function showRemovalResult(removedCount: int, error: string, unit: string): void {
        if (error !== "")
            Options.warned(error, 0)
        else if (removedCount > 0)
            Options.warned("已取消收藏 " + removedCount + " " + unit, 1)
        else
            Options.warned("没有需要取消收藏的项目", 0)
    }

    Connections {
        target: FavoritePlaylists
        function onCountChanged(): void { favouritePage.chooseIndex = [] }
        function onRemoveFavoritesFinished(removedCount: int, error: string): void {
            favouritePage.showRemovalResult(removedCount, error, "个歌单")
        }
    }

    // 打开收藏夹：切到该夹歌曲并滑出歌曲窗口
    function openFavoriteFolder(folderId: int, name: string): void {
        FavoriteSongs.folderId = folderId
        FavoriteSongs.searchText = ""
        songFavListMusic.setMode = 0
        songFavListMusic.chooseIndex = []
        songFavListMusic.opened(name, "")
    }

    function chooseTotal(): int {
        return FavoritePlaylists.count;
    }

    function isAllChosen(): bool {
        const total = favouritePage.chooseTotal();
        return total > 0 && favouritePage.chooseIndex.length >= total;
    }

    function toggleAllChoose(): void {
        const total = favouritePage.chooseTotal();
        if (total === 0) return;
        if (favouritePage.isAllChosen()) {
            favouritePage.chooseIndex = [];
            return;
        }
        const all = [];
        for (let i = 0; i < total; i++) all.push(i);
        favouritePage.chooseIndex = all;
    }

    QPages {
        id: favouriteChildPage
        x: 24
        y: 68
        width: parent.width - 48
        height: parent.height - 68
        pageList: [songsLoader,listsLoader,singer,historyLoader]

        // 顶部常驻显示
        Item {
            x: 0
            y: -44
            height: 40
            width: favouriteChildPage.width
            z: 10
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "收藏内容"
                font.weight: Font.DemiBold
                font.pixelSize: Style.pageTitle
                color: Theme.fontColor
            }
        }

        QBlurTapBar {
            x: 0
            y: 12
            z: 5
            model: ["歌曲","歌单","歌手","历史"]
            tabWidth: 75
            width: 306
            rectXy: Qt.rect(0, 12, width, 40)
            blurSource: favouriteChildPage.pageList[favouriteChildPage.lastIndex]
            onTabChange: (index) => {
                favouriteChildPage.stack(index);
                favouritePage.setMode = 0;
                favouritePage.chooseIndex = [];
            }
        }

        // 右侧操作区：按“标签页 + 选择态”拆成互斥分组，各自锚定右上角。
        // 不能把所有按钮塞进同一个 Row：Row 不会因为子项显隐而重新排布，
        // 切标签/进选择态时按钮会叠在一起。每个分组内部按钮始终可见，布局稳定。
        QButton {
            visible: favouriteChildPage.lastIndex === 0
            anchors.right: parent.right
            y: 13
            z: 2
            height: 38
            text: "新建收藏夹"
            iconCharacter: "\uf0f8"
            buttonColor: Theme.primaryColor
            QAlertDialog {
                id: newFavDialog
                title: "新建收藏夹"
                message: "为收藏夹设定一个名称："
                isInput: true
                onConfirm: {
                    if (input !== "") {
                        FavoriteFolders.addFolder(input)
                        Options.warned("已新建收藏夹", 1)
                    } else {
                        Options.warned("请输入名称", 0)
                    }
                }
            }
            onClicked: newFavDialog.open()
        }

        // 歌单页·普通态：排序 + 选择
        Row {
            anchors.right: parent.right
            y: 13
            z: 2
            height: 38
            spacing: 8
            visible: favouriteChildPage.lastIndex === 1 && favouritePage.setMode !== 2
            opacity: visible ? 1 : 0
            scale: visible ? 1 : 0.9
            transformOrigin: Item.Right
            Behavior on opacity { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
            Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
            QButton {
                id: sortBtn
                height: 38
                text: "排序"
                iconCharacter: "\uf10b"
                buttonColor: Theme.primaryColor
                onClicked: sortMenu.popup(1, sortBtn.height + 6)
                QMenu {
                    id: sortMenu
                    model: favouritePage.favSortOptions.map(o => o.label)
                    current: listSort.menuIndex
                    parent: sortBtn
                    onClicked: (i) => {
                        listSort.selectMenu(i);
                        favouritePage.setMode = 0;
                        favouritePage.chooseIndex = [];
                        favouritePage.scrollTop;
                    }
                }
            }
            QButton {
                height: 38
                radius: 19
                borderWidth: 1
                text: "选择"
                iconCharacter: "\uf09f"
                buttonColor: Theme.primaryColor
                onClicked: favouritePage.setMode = 2
            }
        }

        // 歌单页·选择态：已选择 + 全选（占住排序的位置）+ 取消选择
        Row {
            anchors.right: parent.right
            y: 13
            z: 2
            height: 38
            spacing: 8
            visible: favouriteChildPage.lastIndex === 1 && favouritePage.setMode === 2
            opacity: visible ? 1 : 0
            scale: visible ? 1 : 0.9
            transformOrigin: Item.Right
            Behavior on opacity { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
            Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
            Text {
                height: 38
                text: "已选择:" + favouritePage.chooseIndex.length + "项"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                verticalAlignment: Text.AlignVCenter
            }
            QButton {
                width: listCancelBtn.width
                height: 38
                radius: 19
                borderWidth: 1
                text: "全选"
                buttonColor: favouritePage.isAllChosen() ? Theme.themeColor : Theme.primaryColor
                textColor: favouritePage.isAllChosen() ? Theme.primaryColor : Theme.fontColor
                tipText: favouritePage.isAllChosen() ? "取消全选" : "全选"
                onClicked: favouritePage.toggleAllChoose()
            }
            QButton {
                id: listCancelBtn
                height: 38
                radius: 19
                borderWidth: 1
                text: "取消选择"
                iconCharacter: "\uf09f"
                buttonColor: Theme.containColor
                onClicked: {
                    favouritePage.setMode = 0;
                    favouritePage.chooseIndex = [];
                }
            }
        }

        // 历史页：清空历史
        QButton {
            visible: favouriteChildPage.lastIndex === 3
            anchors.right: parent.right
            y: 13
            z: 2
            height: 38
            text: "清空历史"
            iconCharacter: "\uf08e"
            onClicked: Options.dialog.openSimpleDialog("清空", "将清空全部播放历史，是否继续？",
                function() {
                    Playback.clearHistory()
                    Options.warned("已清空播放历史", 1)
                })
        }

        // 歌曲收藏夹列表（与本地音乐「我的文件夹」同款双栏样式）
        Loader {
            id: songsLoader
            asynchronous: true
            active: visible
            visible: true
            sourceComponent: QLocalView {
                id: favFolderView
                width: favouriteChildPage.width + 16
                height: favouriteChildPage.height
                model: FavoriteFolders
                clip: true
                topMargin: 72
                headerModel: ["收藏夹","","","操作"]

                QAlertDialog {
                    id: editFavDialog
                    title: "重命名"
                    message: "为收藏夹重新命名："
                    isInput: true
                    property int folderId
                    onConfirm: {
                        if (input !== "") {
                            FavoriteFolders.renameFolder(editFavDialog.folderId, input)
                        } else {
                            Options.warned("请输入名称", 0)
                        }
                    }
                }

                delegate: Rectangle {
                    id: favFolderRow
                    required property int folderId
                    required property string name
                    required property bool isDefault
                    height: 64
                    width: favFolderView.width - 16
                    radius: Style.labelRadius
                    color: "#00000000"

                    Rectangle {
                        anchors.fill: parent
                        radius: Style.labelRadius
                        color: Theme.hoverColor
                        opacity: favFolderArea.containsMouse ? 1 : 0
                        Behavior on opacity { NumberAnimation { duration: 80 } }
                    }
                    Rectangle {
                        y: 8; x: 8; z: 2; width: 48; height: 48
                        color: Theme.containColor; radius: 10
                        Text {
                            anchors.fill: parent
                            text: "\uf0f5"
                            font.family: Fonts.icon
                            font.pixelSize: Style.texticon
                            color: Theme.fontColor
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                        }
                    }
                    Text {
                        x: 72; y: 0; z: 2
                        width: favFolderView.width - 150
                        height: 64
                        text: favFolderRow.name
                        color: Theme.fontColor
                        font.bold: true
                        font.pixelSize: Style.textmain
                        elide: Text.ElideRight
                        verticalAlignment: Text.AlignVCenter
                    }
                    MouseArea {
                        id: favFolderArea
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: favouritePage.openFavoriteFolder(favFolderRow.folderId, favFolderRow.name)
                        Row {
                            anchors.right: parent.right
                            anchors.rightMargin: 20
                            y: 12
                            height: 36
                            spacing: 2
                            z: 3
                            SButton {
                                iconCharacter: "\uf005"
                                width: 36; height: 36; radius: 18
                                buttonColor: "transparent"
                                tipText: "重命名收藏夹"
                                onClicked: {
                                    if (favFolderRow.isDefault) { Options.warned("无法修改默认收藏夹名称", 0); return }
                                    editFavDialog.input = favFolderRow.name
                                    editFavDialog.folderId = favFolderRow.folderId
                                    editFavDialog.open()
                                }
                            }
                            SButton {
                                iconCharacter: "\uf08e"
                                width: 36; height: 36; radius: 18
                                buttonColor: "transparent"
                                hoverColor: Qt.rgba(1.0,0.5,0.5,0.8)
                                tipText: "删除收藏夹"
                                onClicked: {
                                    if (favFolderRow.isDefault) { Options.warned("无法删除默认收藏夹", 0); return }
                                    Options.dialog.openSimpleDialog("删除",
                                        "将删除收藏夹「" + favFolderRow.name + "」及其中的歌曲收藏，是否继续？",
                                        function() {
                                            FavoriteFolders.deleteFolder(favFolderRow.folderId)
                                            Options.warned("已删除收藏夹", 1)
                                        })
                                }
                            }
                        }
                    }
                }
                Text {
                    anchors.centerIn: parent
                    visible: FavoriteFolders.count === 0
                    text: "还没有收藏夹"
                    color: Theme.textColor
                    font.pixelSize: 14
                }
            }
        }

        Loader {
            id: listsLoader
            asynchronous: true
            active: visible
            visible: false
            sourceComponent: QListView {
                id: lists
                width: favouriteChildPage.width + 16
                height: favouriteChildPage.height
                model: listSort
                clip: true
                isList: true
                topMargin: 72
                // 选择态给底部浮条留出空间，最后一行不会被胶囊挡住
                bottomMargin: favouritePage.setMode === 2 ? 84 : 24
                selectMode: favouritePage.setMode === 2
                selectedIndices: favouritePage.chooseIndex
                Connections {
                    target: favouritePage
                    function onScrollTop(): void { lists.scrollTop() }
                }

                onClicked: (index) => {
                    if (favouritePage.setMode === 2) {
                        const idx = favouritePage.chooseIndex.indexOf(index);
                        if (idx === -1) {
                            favouritePage.chooseIndex = favouritePage.chooseIndex.concat([index]);
                        } else {
                            favouritePage.chooseIndex = favouritePage.chooseIndex.filter(v => v !== index);
                        }
                    } else {
                        const r = listSort.at(index);
                        MusicApi.playlistSong.clear();
                        MusicApi.globalid = r.id;
                        MusicApi.getPlaylistSongs(r.id,1,20,r.source);
                        playListSongsWindow.opened(r, r.source);
                        Options.exitIndex = 1;
                    }
                }
                AnimatedImage {
                    anchors.centerIn: parent
                    visible: FavoritePlaylists.loading
                    playing: visible
                    source: Options.darkis ? "qrc:/QueMusic/resources/loader-light.gif" : "qrc:/QueMusic/resources/loader-dark.gif"
                }
                Text {
                    anchors.centerIn: parent
                    visible: !FavoritePlaylists.loading && FavoritePlaylists.count === 0
                    text: "没有收藏的内容？快去收藏一些歌单吧"
                    color: Theme.textColor
                    font.pixelSize: 14
                }
            }
        }
        Item {
            id: singer
            visible: false
            width: favouriteChildPage.width
            height: favouriteChildPage.height
            Text {
                anchors.centerIn: parent
                text: "喜欢的歌手"
                color: Theme.textColor
                font.pixelSize: 14
            }
        }

        Loader {
            id: historyLoader
            asynchronous: true
            active: visible
            visible: false
            sourceComponent: QListView {
                id: history
                width: favouriteChildPage.width + 16
                height: favouriteChildPage.height
                model: Playback.history
                clip: true
                topMargin: 72
                menuModel: ["加入播放列表", "收藏", "移除记录"]
                toolText0: "\uf095"
                toolText1: "\uf0c8"

                function addToQueue(e: var): void {
                    if (Options.queue.indexOfTrack(e.path, e.source) !== -1) return
                    Options.queue.append({ name: e.title, path: e.path, artist: e.artist, source: e.source })
                    Options.warned("已加入播放列表", 1)
                }
                function toggleFav(e: var): void {
                    if (e.source === -1) { Options.warned("本地歌曲请使用本地收藏", 0); return }
                    Options.favPicker.show({ id: e.path, title: e.title, artist: e.artist,
                                             cover: e.cover, source: e.source, duration: e.duration })
                }

                onClicked: (index) => {
                    const e = Playback.history.get(index)
                    Playback.playItem(e.title, e.path, e.artist, e.source)
                }
                menuHandler: true
                onMenuClicked: (choice, index) => {
                    const e = Playback.history.get(index);
                    if (!e || !e.path) return;
                    if (choice === 0) {
                        history.addToQueue(e);
                    } else if (choice === 1) {
                        history.toggleFav(e);
                    } else if (choice === 2) {
                        Playback.history.remove(index, 1);
                    }
                }
                Text {
                    anchors.centerIn: parent
                    visible: Playback.history.count === 0
                    text: "还没有播放记录，去听点什么吧"
                    color: Theme.textColor
                    font.pixelSize: 14
                }
            }
        }

        // 歌单选择操作条：同样按内容收紧，贴右下角悬浮，与歌曲窗口的操作条保持一致
        QSelectBar {
            id: chooseArea
            width: chooseBarRow.implicitWidth + 2 * chooseArea.padding
            x: favouriteChildPage.width - width - 24
            y: favouriteChildPage.height - height - 12
            z: 10
            opacity: favouritePage.setMode === 2 ? 1 : 0
            visible: opacity > 0
            Behavior on opacity { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
            transform: Translate {
                y: favouritePage.setMode === 2 ? 0 : 14
                Behavior on y { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
            }
            Row {
                id: chooseBarRow
                anchors.centerIn: parent
                spacing: 6
                QButton {
                    shadowEnabled: false
                    height: 32
                    radius: 16
                    borderWidth: 1
                    buttonColor: "#fa4642"
                    textColor: "#ffffff"
                    text: "取消收藏"
                    enabled: favouritePage.chooseIndex.length > 0 && !FavoritePlaylists.loading
                    onClicked: {
                        const entries = []
                        for (const index of favouritePage.chooseIndex) {
                            const item = listSort.at(index)
                            if (item)
                                entries.push({ id: item.id, source: item.source })
                        }
                        if (entries.length === 0)
                            return
                        Options.dialog.openSimpleDialog("取消收藏",
                            "将取消收藏选中的 " + entries.length + " 个歌单",
                            function() {
                                FavoritePlaylists.removeFavorites(entries, "playlist")
                                favouritePage.chooseIndex = []
                            })
                    }
                }
                QButton {
                    shadowEnabled: false
                    width: 60
                    height: 32
                    radius: 16
                    borderWidth: 1
                    buttonColor: Theme.themeColor
                    textColor: Theme.primaryColor
                    text: "完成"
                    onClicked: {
                        favouritePage.setMode = 0;
                        favouritePage.chooseIndex = [];
                    }
                }
            }
        }
    }

    PlayListWindow {
        id: playListSongsWindow
        mainTarget: favouriteChildPage
        winIndex: 1
        content: Item {

            QListView {
                id: playListsView
                x: 24
                y: 170
                width: playListSongsWindow.width - 32
                height: playListSongsWindow.height - 170
                model: MusicApi.playlistSong
                clip: true
                topMargin: 8
                bottomMargin: 24

                onClicked: (index) => MusicApi.playSong(model.get(index), playListSongsWindow.songSource)

                onEnded: {
                    if(MusicApi.playlistSong.count % 20 === 0 && MusicApi.playlistSong.count !== 0) {
                        const tagid = playListSongsWindow.id;
                        MusicApi.getPlaylistSongs(tagid,MusicApi.playlistSong.count / 20 + 1,20,playListSongsWindow.songSource);
                        isEnd = false;
                    } else {
                        if(MusicApi.playlistSong.count !== 0) {
                            isEnd = true;
                        }
                    }
                }
            }
        }
    }

    // 收藏夹内的歌曲：搜索 / 排序 / 刷新 / 播放全部 / 批量取消收藏
    AnimatorWindow {
        id: songFavListMusic
        mainTarget: favouriteChildPage
        winIndex: 1
        property int setMode: 0
        property list<int> chooseIndex: []

        content: Item {
            id: songFavContent
            width: songFavListMusic.width
            height: songFavListMusic.height

            QSortModel {
                id: favSongSort
                model: FavoriteSongs
                options: favouritePage.favSortOptions
                nameRole: "title"
            }

            Connections {
                target: FavoriteSongs
                function onCountChanged(): void { songFavListMusic.chooseIndex = [] }
                function onRemoveFavoritesFinished(removedCount: int, error: string): void {
                    favouritePage.showRemovalResult(removedCount, error, "首歌曲")
                }
            }

            // 全部加入播放列表，play=true 时立即播放
            function playAll(play: bool): void {
                const total = FavoriteSongs.count
                if (total === 0) { Options.warned("当前收藏夹没有歌曲", 0); return }
                const rows = []
                for (let i = 0; i < total; i++) {
                    const item = favSongSort.at(i)
                    if (item && item.songId)
                        rows.push({ name: item.title, path: item.songId, artist: item.artist, source: item.source })
                }
                const added = rows.length > 0 ? Options.queue.appendBatch(rows) : 0
                if (added === 0) {
                    Options.warned("列表中的歌曲都已在播放列表中", 0)
                } else {
                    Options.warned("已加入播放列表 " + added + " 首", 1)
                    if (play) Playback.playIndex(Options.queue.count - added)
                }
            }

            function removeChosen(): void {
                const entries = []
                for (const index of songFavListMusic.chooseIndex) {
                    const item = favSongSort.at(index)
                    if (item)
                        entries.push({ id: item.id, source: item.source })
                }
                if (entries.length === 0)
                    return
                FavoriteSongs.removeFavorites(entries, "song")
                songFavListMusic.chooseIndex = []
                songFavListMusic.setMode = 0
            }

            readonly property bool allChosen: (FavoriteSongs.count > 0
                                               && songFavListMusic.chooseIndex.length >= FavoriteSongs.count)

            function toggleAllChoose(): void {
                const total = FavoriteSongs.count
                if (total === 0) return
                if (songFavListMusic.chooseIndex.length >= total) {
                    songFavListMusic.chooseIndex = []
                } else {
                    const all = []
                    for (let i = 0; i < total; i++) all.push(i)
                    songFavListMusic.chooseIndex = all
                }
            }

            // 顶栏
            Row {
                id: songPlayRow
                x: 136
                y: 76
                height: 36
                spacing: 6
                QButton {
                    height: 36; width: 96
                    radius: Style.labelRadius
                    iconCharacter: "\uf00e"
                    text: "播放"
                    shadowEnabled: false
                    buttonColor: Theme.sideColor
                    tipText: "播放当前收藏夹全部歌曲"
                    onClicked: songFavContent.playAll(true)
                }
                SButton {
                    width: 36; height: 36; radius: Style.labelRadius
                    iconCharacter: "\uf095"
                    buttonColor: Theme.sideColor
                    tipText: "全部加入播放列表"
                    onClicked: songFavContent.playAll(false)
                }
                SButton {
                    width: 36; height: 36; radius: Style.labelRadius
                    iconCharacter: "\uf10c"
                    buttonColor: Theme.sideColor
                    tipText: "刷新收藏夹"
                    onClicked: {
                        favSearchInput.text = ""
                        FavoriteSongs.refresh()
                        Options.warned("已刷新当前收藏夹", 1)
                    }
                }
                SButton {
                    id: favSortBtn
                    width: 48; height: 36; radius: Style.labelRadius
                    iconCharacter: "\uf10b"
                    buttonColor: Theme.sideColor
                    tipText: "排序方式"
                    onClicked: favSongSortMenu.popup(1, favSortBtn.height + 6)

                    QMenu {
                        id: favSongSortMenu
                        model: favSongSort.options.map(o => o.label)
                        current: favSongSort.menuIndex
                        parent: favSortBtn
                        onClicked: (i) => {
                            favSongSort.selectMenu(i)
                            songFavListMusic.chooseIndex = []
                            favSongView.scrollTop()
                        }
                    }
                }
            }

            // 顶栏右侧：普通态 [选择]；选择态 [全选][取消选择]。
            // 两态各自成组、组内宽度固定：避免“全选”去追“取消选择”正在动画的宽度，
            // 出现时看起来会先短后长（二次变长）。出现动画统一放在整组上做缩放淡入。
            Row {
                anchors.right: parent.right
                anchors.rightMargin: 24
                y: 26
                height: 40
                spacing: 8
                visible: songFavListMusic.setMode !== 2
                opacity: visible ? 1 : 0
                scale: visible ? 1 : 0.9
                transformOrigin: Item.Right
                Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                QButton {
                    height: 40
                    radius: 20
                    borderWidth: 1
                    text: "选择"
                    iconCharacter: "\uf09f"
                    buttonColor: Theme.primaryColor
                    onClicked: songFavListMusic.setMode = 2
                }
            }
            Row {
                anchors.right: parent.right
                anchors.rightMargin: 24
                y: 26
                height: 40
                spacing: 8
                visible: songFavListMusic.setMode === 2
                opacity: visible ? 1 : 0
                scale: visible ? 1 : 0.9
                transformOrigin: Item.Right
                Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                QButton {
                    width: songCancelBtn.width
                    height: 40
                    radius: 20
                    borderWidth: 1
                    text: "全选"
                    buttonColor: songFavContent.allChosen ? Theme.themeColor : Theme.primaryColor
                    textColor: songFavContent.allChosen ? Theme.primaryColor : Theme.fontColor
                    tipText: songFavContent.allChosen ? "取消全选" : "全选"
                    onClicked: songFavContent.toggleAllChoose()
                }
                QButton {
                    id: songCancelBtn
                    height: 40
                    radius: 20
                    borderWidth: 1
                    text: "取消选择"
                    iconCharacter: "\uf09f"
                    buttonColor: Theme.containColor
                    onClicked: {
                        songFavListMusic.setMode = 0
                        songFavListMusic.chooseIndex = []
                    }
                }
            }

            QTextField {
                id: favSearchInput
                x: songFavListMusic.width - width - 24
                y: 76
                z: 3
                width: 200
                height: 36
                leftPadding: 12
                rightPadding: 38
                placeholderText: "搜索与过滤"
                placeholderTextColor: Theme.textColor
                color: Theme.textColor
                font.pixelSize: Style.text
                verticalAlignment: Text.AlignVCenter
                selectionColor: Theme.containColor
                // 防抖：每敲一个字都会重置模型
                onTextChanged: favSearchDebounce.restart()
                Timer {
                    id: favSearchDebounce
                    interval: 150
                    onTriggered: FavoriteSongs.searchText = favSearchInput.text
                }
                background: Rectangle {
                    radius: Style.labelRadius
                    color: Theme.primaryColor
                    border.width: 2
                    border.color: favSearchInput.focus ? Theme.themeColor : Theme.sideColor
                }
                SButton {
                    visible: favSearchInput.text !== ""
                    y: 2
                    x: parent.width - 34
                    width: 32; height: 32
                    radius: Style.labelRadius
                    iconCharacter: "\uf025"
                    iconSize: 15
                    buttonColor: "transparent"
                    onClicked: favSearchInput.text = ""
                }
            }

            // 已选择数量：贴在搜索框左侧，与搜索框同一行基线。
            // 窗口变窄时用 elide 收窄，避免和左侧的播放工具栏撞在一起。
            Text {
                visible: opacity > 0
                x: favSearchInput.x - width - 12
                width: Math.max(0, Math.min(implicitWidth,
                    favSearchInput.x - 12 - (songPlayRow.x + songPlayRow.width) - 12))
                y: favSearchInput.y
                height: favSearchInput.height
                text: "已选择:" + songFavListMusic.chooseIndex.length + "项"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
                opacity: songFavListMusic.setMode === 2 ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                Behavior on x { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
            }

            QListView {
                id: favSongView
                x: 24
                y: 128
                width: songFavListMusic.width - 32
                height: songFavListMusic.height - 128
                model: favSongSort
                clip: true
                topMargin: 8
                // 预留浮动操作条的高度，最后一行不会被胶囊挡住
                bottomMargin: songFavListMusic.setMode === 2 ? 84 : 24
                selectMode: songFavListMusic.setMode === 2
                selectedIndices: songFavListMusic.chooseIndex
                onClicked: (index) => {
                    if (songFavListMusic.setMode === 2) {
                        const idx = songFavListMusic.chooseIndex.indexOf(index)
                        songFavListMusic.chooseIndex = idx === -1
                            ? songFavListMusic.chooseIndex.concat([index])
                            : songFavListMusic.chooseIndex.filter(v => v !== index)
                    } else {
                        const item = favSongSort.at(index)
                        if (item) Playback.playItem(item.title, item.songId, item.artist, item.source)
                    }
                }
                Text {
                    anchors.centerIn: parent
                    visible: !FavoriteSongs.loading && FavoriteSongs.count === 0
                    text: "这个收藏夹还没有歌曲"
                    color: Theme.textColor
                    font.pixelSize: 14
                }
            }

            // 选择操作条：只保留三个批量动作，宽度按按钮内容收紧，贴右下角悬浮
            QSelectBar {
                id: selectBar
                width: songBarRow.implicitWidth + 2 * selectBar.padding
                x: songFavListMusic.width - width - 24
                y: songFavListMusic.height - height - 12
                z: 5
                opacity: songFavListMusic.setMode === 2 ? 1 : 0
                visible: opacity > 0
                Behavior on opacity { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
                // 出现时从下方滑入；用 transform 而不是改 y，窗口缩放时不会跟着晃
                transform: Translate {
                    y: songFavListMusic.setMode === 2 ? 0 : 14
                    Behavior on y { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
                }
                Row {
                    id: songBarRow
                    anchors.centerIn: parent
                    spacing: 6
                    QButton {
                        shadowEnabled: false
                        height: 32
                        radius: 16
                        borderWidth: 1
                        buttonColor: "#fa4642"
                        textColor: "#ffffff"
                        text: "取消收藏"
                        enabled: songFavListMusic.chooseIndex.length > 0 && !FavoriteSongs.loading
                        onClicked: songFavContent.removeChosen()
                    }
                    QButton {
                        shadowEnabled: false
                        height: 32
                        radius: 16
                        borderWidth: 1
                        buttonColor: Theme.containColor
                        text: "加入播放列表"
                        onClicked: songFavContent.playAll(false)
                    }
                    QButton {
                        shadowEnabled: false
                        width: 60
                        height: 32
                        radius: 16
                        borderWidth: 1
                        buttonColor: Theme.themeColor
                        textColor: Theme.primaryColor
                        text: "完成"
                        onClicked: {
                            songFavListMusic.setMode = 0
                            songFavListMusic.chooseIndex = []
                        }
                    }
                }
            }
        }
    }
}
