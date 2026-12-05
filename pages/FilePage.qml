// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Templates
import QtQuick.Dialogs
import Qt.labs.folderlistmodel
import QueMusic 1.0
Item {
    id: filePage

    property int folderNumber: 0
    property int setMode: 0
    property list<var> chooseIndex: []            // 混合存 folderId(int) 与 fileUrl(string)
    property int localSortField: FolderListModel.Unsorted
    property bool localSortReversed: false
    readonly property list<var> localSortOptions: [
        { label: "默认顺序", field: FolderListModel.Unsorted, desc: false },
        { label: "文件名 A→Z", field: FolderListModel.Name, desc: false },
        { label: "文件名 Z→A", field: FolderListModel.Name, desc: true },
        { label: "修改时间 旧→新", field: FolderListModel.Time, desc: false },
        { label: "修改时间 新→旧", field: FolderListModel.Time, desc: true },
        { label: "大小 小→大", field: FolderListModel.Size, desc: false },
        { label: "大小 大→小", field: FolderListModel.Size, desc: true }
    ]
    readonly property int localSortMenuIndex: {
        for (let i = 0; i < localSortOptions.length; i++)
            if (localSortOptions[i].field === localSortField && localSortOptions[i].desc === localSortReversed) return i
        return 0
    }
    // 右键当前行：由 delegate 在弹菜单前写入，避免按 index 反查排序代理
    property var menuRow: ({})

    // 移入回收站；结果由 onDeleteFinished 提示
    function deleteLocalFile(path: string, title: string): void {
        Options.dialog.openSimpleDialog("删除本地文件", "这将把「" + title + "」移入回收站，是否继续？",
            function() { localFileModel.deleteFiles([path]) })
    }

    function playLocalEntry(path: string, title: string, artist: string): void {
        console.log("播放本地音乐 path:",path," name:",title," artist:",artist);
        Playback.playItem(title, path, artist, -1);
    }

    function enqueueLocalEntry(path: string, title: string, artist: string): void {
        Options.warned(Playback.enqueue(title, path, artist, -1) ? "已加入播放列表" : "已在播放列表中", 1)
    }

    function toggleChoose(key: var, index: int): void {
        const on = filePage.chooseIndex.indexOf(key) === -1
        filePage.chooseIndex = on
            ? filePage.chooseIndex.concat([key])
            : filePage.chooseIndex.filter(value => value !== key);
        const rows = filePage.chosenRows.filter(value => value !== index)
        if (on)
            rows.push(index)
        filePage.chosenRows = rows
    }

    function clearChoose(): void {
        filePage.dragEnd();          // 拖动中退出选择：先把顺序落库
        filePage.chooseIndex = [];
        filePage.chosenRows = [];
        filePage.setMode = 0;
    }

    // 当前列表里被选中的行号：连续选中段直接按行号判断，
    // 和收藏页 QListView 的 selectedIndices 一样是纯数据驱动，增删都即时生效。
    property var chosenRows: []
    onSetModeChanged: filePage.chosenRows = []

    // ── 连续选中段：与收藏页的选中样式共用同一套判断 ──
    // 行是否需要把上/下圆角收平，取决于相邻行是否也被选中。

    // ── 文件夹拖动排序（仅选择模式）──
    // 同一时刻只拖一行，状态放页面上，两个列表共用一套，不用给每项再加覆盖层
    property Item dragRow: null       // 正在拖的行
    property var dragModel: null      // 该行所属的模型
    property real dragTop: 0          // 被拖行的视觉顶边（content 坐标）
    property real dragGrab: 0         // 按下时指针在行内的 y
    property real dragOrigin: 0       // 行 0 的 content y（换位不会改变它）
    property bool dragDirty: false    // 顺序是否真的变过

    function dragBegin(view: ListView, row: var, localY: real, mode: int): void {
        if (setMode !== mode) return
        dragRow = row
        dragModel = view.model
        dragGrab = localY
        dragTop = row.y
        dragOrigin = row.y - row.index * row.height
        dragDirty = false
    }

    // localY 是 MouseArea 的局部坐标，不受行位移影响，据此换算出新的视觉顶边
    function dragMove(view: ListView, row: var, localY: real): void {
        if (dragRow !== row) return
        dragTop = localY + dragTop - dragGrab
        // 目标行只由拖到的高度决定：不读 row.y / row.index，重复调用不会连环换位
        const target = Math.round((dragTop - dragOrigin) / row.height)
        const to = Math.max(0, Math.min(view.count - 1, target))
        const from = row.index
        if (to !== from) {
            dragModel.moveFolder(from, to)
            filePage.moveChosenRow(from, to)
            dragDirty = true
        }
    }

    // 拖动换位后，选中行号跟着一起平移，连续选中段不会错位
    function moveChosenRow(from: int, to: int): void {
        if (from === to) return
        const rows = []
        for (let i = 0; i < filePage.chosenRows.length; i++) {
            let idx = filePage.chosenRows[i]
            if (idx === from) {
                idx = to
            } else if (from < to && idx > from && idx <= to) {
                idx -= 1
            } else if (to < from && idx >= to && idx < from) {
                idx += 1
            }
            rows.push(idx)
        }
        filePage.chosenRows = rows
    }

    function dragEnd(): void {
        if (!dragRow) return
        const model = dragModel
        dragRow = null
        dragModel = null
        if (dragDirty) {
            dragDirty = false
            model.commitFolderOrder()
        }
    }

    // 导入在 DB 线程执行，数量由信号回报
    Connections {
        target: Songs
        function onSongsAdded(count: int): void {
            if (count > 0)
                Options.warned("已导入 " + count + " 首音乐", 1);
        }
    }

    function chooseTotal(): int {
        if (filePage.setMode === 3) return folderMusic.searching ? Songs.searchResults.count : Songs.rowCount();
        if (filePage.setMode === 4) return localFolderMusic.searching ? localFileModel.searchResults.count : localFileModel.count;
        return 0;
    }

    function isAllChosen(): bool {
        const total = filePage.chooseTotal();
        return total > 0 && filePage.chooseIndex.length >= total;
    }

    function toggleAllChoose(): void {
        if (filePage.isAllChosen()) {
            filePage.chooseIndex = [];
            filePage.chosenRows = [];
            return;
        }
        const all = [];
        let i = 0;
        if (filePage.setMode === 3) {
            if (folderMusic.searching) {
                for (i = 0; i < Songs.searchResults.count; i++) all.push(Songs.searchResults.getRow(i).songId);
            } else {
                for (i = 0; i < Songs.rowCount(); i++) all.push(Songs.get(i).songId);
            }
        } else if (filePage.setMode === 4) {
            if (localFolderMusic.searching) {
                for (i = 0; i < localFileModel.searchResults.count; i++) all.push(localFileModel.searchResults.getRow(i).fileUrl.toString());
            } else {
                for (i = 0; i < localFileModel.count; i++) all.push(localFileModel.get(i, "fileUrl").toString());
            }
        }
        const rows = [];
        for (let k = 0; k < all.length; k++) rows.push(k);
        filePage.chooseIndex = all;
        filePage.chosenRows = rows;
    }

    function addChosenToList(): void {
        const count = filePage.chooseIndex.length;
        if (count === 0) {
            Options.warned("请先选择歌曲", 0);
            return;
        }
        const rows = [];
        if (filePage.setMode === 3) {
            for (let i = 0; i < Songs.rowCount(); i++) {
                const song = Songs.get(i);
                if (!song || !song.path || filePage.chooseIndex.indexOf(song.songId) === -1) continue;
                rows.push({ name: song.name, path: song.path, artist: song.artist || "", source: -1 });
            }
        } else if (filePage.setMode === 4) {
            for (let j = 0; j < localFileModel.count; j++) {
                const path = localFileModel.get(j, "fileUrl").toString();
                if (filePage.chooseIndex.indexOf(path) === -1) continue;
                // 标题/歌手由 LocalMusicScanner 后台解析，不再同步开 TagLib
                const title = localFileModel.get(j, "title") || "";
                const artist = localFileModel.get(j, "artist") || "";
                rows.push({ name: title || localFileModel.get(j, "fileName"), path: path, artist: artist, source: -1 });
            }
        }
        // 一次批量追加，逐条 append 会触发 N 次插入与信号
        const added = rows.length > 0 ? Options.queue.appendBatch(rows) : 0;
        Options.warned(added === 0 ? "所选歌曲都已在播放列表中" : "已加入播放列表 " + added + " 首", added === 0 ? 0 : 1);
    }

    function deleteChosen(): void {
        const count = filePage.chooseIndex.length;
        if (count === 0) {
            Options.warned(filePage.setMode < 3 ? "请先选择文件夹" : "请先选择歌曲", 0);
            return;
        }

        // 一次性批量处理：逐个调用会每删一条整表 reset + 全量重跑 TAG
        const keys = [];
        for (let i = 0; i < count; i++)
            keys.push(filePage.chooseIndex[i]);

        switch (filePage.setMode) {
        case 1:
            MyFolders.deleteFolders(keys);
            break;
        case 2:
            LocalFolders.deleteFolders(keys);
            break;
        case 3:
            Songs.deleteSongs(keys);
            break;
        case 4:
            // 移入回收站较慢，交给工作线程执行并显示进度，结果由 onDeleteFinished 提示
            deleteProgressDialog.processed = 0;
            deleteProgressDialog.total = keys.length;
            deleteProgressDialog.open();
            localFileModel.deleteFiles(keys);
            filePage.chooseIndex = [];
            filePage.chosenRows = [];
            return;
        default:
            return;
        }

        filePage.chooseIndex = [];
        filePage.chosenRows = [];
        Options.warned("已删除 " + count + (filePage.setMode < 3 ? " 个文件夹" : " 首音乐"), 1);
    }

    // 把「我的文件夹」歌曲模型里的歌全部加入播放列表，play=true 时立即播放
    function addAllSongModelToList(play: bool): void {
        const searching = folderMusic.searching;
        const total = searching ? Songs.searchResults.count : Songs.rowCount();
        if (total === 0) {
            Options.warned("当前文件夹没有歌曲", 0);
            return;
        }
        const rows = [];
        for (let i = 0; i < total; i++) {
            const item = searching ? Songs.searchResults.getRow(i) : Songs.get(i);
            if (item === undefined || item === null) continue;
            if (!item.name || !item.path) continue;
            rows.push({ name: item.tagTitle || item.name, path: item.path, artist: item.tagArtist || item.artist || "", source: -1 });
        }
        // 批量接口内部去重，并只发一次插入信号
        const added = rows.length > 0 ? Options.queue.appendBatch(rows) : 0;
        if (added === 0) {
            Options.warned("列表中的歌曲都已在播放列表中", 0);
        } else {
            Options.warned("已加入播放列表 " + added + " 首", 1);
        }
        if (play && added > 0) {
            Playback.playIndex(Options.queue.count - added);
        }
    }

    // 把「本地文件夹」里扫描到的音频文件全部加入播放列表，play=true 时立即播放
    function addAllLocalFilesToList(play: bool): void {
        const searching = localFolderMusic.searching;
        const total = searching ? localFileModel.searchResults.count : localFileModel.count;
        if (total === 0) {
            Options.warned("当前文件夹没有音频文件", 0);
            return;
        }
        const rows = [];
        for (let i = 0; i < total; i++) {
            const row = searching ? localFileModel.searchResults.getRow(i) : null;
            const name = row ? (row.title || row.name) : localFileModel.get(i, "fileName");
            const path = row ? row.fileUrl.toString() : localFileModel.get(i, "fileUrl").toString();
            if (!name || !path) continue;
            rows.push({ name: name, path: path, artist: row ? (row.artist || "") : "", source: -1 });
        }
        const added = rows.length > 0 ? Options.queue.appendBatch(rows) : 0;
        if (added === 0) {
            Options.warned("列表中的歌曲都已在播放列表中", 0);
        } else {
            Options.warned("已加入播放列表 " + added + " 首", 1);
        }
        if (play && added > 0) {
            Playback.playIndex(Options.queue.count - added);
        }
    }

    // 打开某个歌曲文件的所在文件夹（本地浏览器）
    function openSongFolder(songPath: string): void {
        let p = songPath || "";
        if (p.startsWith("file:///"))
            p = p.substring(8);
        const idx = Math.max(p.lastIndexOf('/'), p.lastIndexOf('\\'));
        const dir = idx > 0 ? p.substring(0, idx) : p;
        if (dir) {
            Qt.openUrlExternally(dir);
        } else {
            Options.warned("无法定位所在文件夹", 0);
        }
    }

    // 首页面
    Item {
        id: fileMain
        x: 0
        y: 0
        width: filePage.width
        height: filePage.height
        visible: true

        // 顶部标题
        Item {
            x: 24
            y: 24
            height: 40
            width: fileMain.width - 48
            z: 10
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "本地音乐"
                font.weight: Font.DemiBold
                font.pixelSize: Style.pageTitle
                color: Theme.fontColor
            }
        }

        QBlurTapBar {
            x: 24
            y: 80
            z: 5
            model: ["我的文件夹","本地文件夹","WebDAV"]
            tabWidth: 110
            width: 336
            rectXy: Qt.rect(0, 12, 358, 40)
            blurSource: fileChildPage
            onTabChange: (index) => {
                fileChildPage.stack(index);
                filePage.clearChoose();
            }
        }

        QPages {
            x: 24
            y: 68
            width: fileMain.width - 32
            height: fileMain.height - 68
            id: fileChildPage
            pageList: [myFile,localFile,webDav]
            // WebDAV（云端网盘目录）
            WebDavPage {
                id: webDav
                width: fileChildPage.width
                height: fileChildPage.height
                visible: false
            }
            // 我的文件夹
            Item {
                id: myFile
                width: fileChildPage.width
                height: fileChildPage.height
                visible: true

                // 右侧操作区：普通态 / 选择态分组，组内宽度固定，出现时缩放淡入
                QButton {
                    id: newFolderBtn
                    anchors.right: parent.right
                    anchors.rightMargin: 16
                    y: 13
                    z: 2
                    height: 38
                    text: "新建文件夹"
                    iconCharacter: "\uf0f8"
                    QAlertDialog {
                        id: dialog
                        title: "新建文件夹"
                        message: "为文件夹设定一个名称："
                        isInput: true
                        onConfirm: {
                            if(input!=="") {
                                MyFolders.addFolder(input, "my", "");
                                Options.warned("已添加文件夹", 1);
                            } else {
                                Options.warned("请输入文件名",0);
                            }
                        }
                    }
                    onClicked: dialog.open()
                }
                Row {
                    anchors.right: newFolderBtn.left
                    anchors.rightMargin: 8
                    y: 13
                    z: 2
                    height: 38
                    spacing: 8
                    visible: filePage.setMode !== 1
                    opacity: visible ? 1 : 0
                    scale: visible ? 1 : 0.9
                    transformOrigin: Item.Right
                    Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                    QButton {
                        height: 38
                        radius: 19
                        borderWidth: 1
                        text: "选择"
                        iconCharacter: "\uf09f"
                        buttonColor: Theme.primaryColor
                        onClicked: filePage.setMode = 1
                    }
                }
                Row {
                    anchors.right: newFolderBtn.left
                    anchors.rightMargin: 8
                    y: 13
                    z: 2
                    height: 38
                    spacing: 8
                    visible: filePage.setMode === 1
                    opacity: visible ? 1 : 0
                    scale: visible ? 1 : 0.9
                    transformOrigin: Item.Right
                    Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                    Text {
                        height: 38
                        text: "已选择:" + filePage.chooseIndex.length + "项"
                        color: Theme.textColor
                        font.pixelSize: Style.textmain
                        verticalAlignment: Text.AlignVCenter
                    }
                    QButton {
                        height: 38
                        radius: 19
                        borderWidth: 1
                        text: "取消选择"
                        iconCharacter: "\uf09f"
                        buttonColor: Theme.containColor
                        onClicked: filePage.clearChoose()
                    }
                }

                QLocalView {
                    id: folderView
                    anchors.fill: parent
                    bottomMargin: filePage.setMode !== 0 ? 80 : 24
                    model: MyFolders
                    clip: true
                    topMargin: 60
                    headerModel: ["标题","","","菜单"]
                    function openFilePage(title: string, image: string): void {
                        folderMusic.opened(title,image)
                    }
                    rebound: Transition {
                        NumberAnimation {
                            properties: "y"
                            duration: 480
                            easing.type: Easing.Bezier
                            easing.bezierCurve: [ 0.32, 0.12, 0.00, 1.00, 1, 1 ]
                        }
                    }
                    QAlertDialog {
                        id: editDialog
                        title: "重命名"
                        message: "为文件夹重新命名新名称："
                        isInput: true
                        property int folderId
                        onConfirm: {
                            if(input!=="") {
                                MyFolders.renameFolder(editDialog.folderId, input);
                                Options.warned("文件夹已重命名", 1);
                            } else {
                                Options.warned("请输入文件名",0);
                            }
                        }
                    }
                    delegate: Rectangle {
                        required property int folderId
                        required property string name
                        required property string path
                        required property int index
                        id: listfolder
                        height: 64
                        width: folderView.width - 16
                        property bool chosen: filePage.setMode === 1 && filePage.chooseIndex.indexOf(listfolder.folderId) !== -1
                        // 连续选中段：与收藏页一致，相邻选中行之间不收圆角
                        readonly property bool joinTop: listfolder.chosen
                                && filePage.chosenRows.indexOf(listfolder.index - 1) !== -1
                        readonly property bool joinBottom: listfolder.chosen
                                && filePage.chosenRows.indexOf(listfolder.index + 1) !== -1
                        color: "transparent"
                        // 拖动排序：被拖的行浮到上层并跟随指针（translate 不动 ListView 的布局 y）
                        readonly property bool dragging: filePage.dragRow === listfolder
                        z: listfolder.dragging ? 2 : 0
                        transform: Translate {
                            y: listfolder.dragging ? (filePage.dragTop - listfolder.y) : 0
                            Behavior on y {
                                NumberAnimation { duration: listfolder.dragging ? 0 : 180; easing.type: Easing.OutCubic }
                            }
                        }

                        QSelectRow {
                            id: selectFolderBg
                            anchors.fill: parent
                            z: 0
                            selected: listfolder.chosen
                            joinTop: listfolder.joinTop
                            joinBottom: listfolder.joinBottom
                        }

                        Rectangle {
                            anchors.fill: parent
                            topLeftRadius: listfolder.joinTop ? 0 : Style.cubeRadius
                            topRightRadius: listfolder.joinTop ? 0 : Style.cubeRadius
                            bottomLeftRadius: listfolder.joinBottom ? 0 : Style.cubeRadius
                            bottomRightRadius: listfolder.joinBottom ? 0 : Style.cubeRadius
                            color: Theme.hoverColor
                            opacity: !listfolder.chosen && foldArea.containsMouse ? 1 : 0
                            z: 1
                            Behavior on opacity { NumberAnimation { duration: 80 } }
                            Text {
                                text: "\uf074"
                                color: Theme.fontColor
                                visible: filePage.setMode === 1
                                font.family: Fonts.icon
                                font.pixelSize: Style.texticon
                                anchors.centerIn: parent
                            }
                        }

                        Rectangle {
                            y: 8
                            x: 8
                            z: 4
                            width: 48
                            height: 48
                            color: Theme.containColor
                            radius: 10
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
                            x: 72
                            y: 0
                            z: 3
                            width: 140
                            height: 64
                            text: listfolder.name
                            color: Theme.fontColor
                            font.bold: true
                            font.pixelSize: Style.textmain
                            verticalAlignment: Text.AlignVCenter
                            visible: true
                            Behavior on color { ColorAnimation { duration: 120 } }
                        }

                        MouseArea {
                            id: foldArea
                            anchors.fill: parent
                            hoverEnabled: true
                            property real pressY: 0
                            property bool dragged: false
                            onPressed: (mouse) => {
                                dragged = false
                                pressY = mouse.y
                                filePage.dragBegin(folderView, listfolder, mouse.y, 1)
                            }
                            onPositionChanged: (mouse) => {
                                if (filePage.dragRow !== listfolder) return
                                if (!dragged) {
                                    if (Math.abs(mouse.y - pressY) < 4) return
                                    dragged = true
                                }
                                filePage.dragMove(folderView, listfolder, mouse.y)
                            }
                            onReleased: filePage.dragEnd()
                            onCanceled: filePage.dragEnd()
                            onClicked: {
                                if (dragged) return
                                if(filePage.setMode === 1) {
                                    selectFolderBg.flash();
                                    filePage.toggleChoose(listfolder.folderId, listfolder.index);
                                } else {
                                    filePage.folderNumber = listfolder.index;
                                    Options.exitIndex = 1;
                                    Songs.folderId = listfolder.folderId;
                                    Songs.clearSearch();
                                    folderMusic.searching = false;
                                    folderView.openFilePage(listfolder.name,"");
                                }
                            }
                            Row {
                                anchors.right: parent.right
                                anchors.rightMargin: 20
                                spacing: 2
                                z: 2
                                y: 12
                                height: 36
                                SButton {
                                    iconCharacter: "\uf050"
                                    width: 36
                                    height: 36
                                    radius: 18
                                    buttonColor: "transparent"
                                    tipText: listfolder.path ? "打开文件夹位置" : "应用逻辑文件夹（无磁盘路径）"
                                    onClicked: {
                                        if (listfolder.path) {
                                            Qt.openUrlExternally(listfolder.path);
                                        } else {
                                            Options.warned("「我的文件夹」没有关联的磁盘路径", 0);
                                        }
                                    }
                                }
                                SButton {
                                    iconCharacter: "\uf005"
                                    width: 36
                                    height: 36
                                    radius: 18
                                    buttonColor: "transparent"
                                    tipText: "重命名文件夹"

                                    onClicked: {
                                        if(listfolder.folderId !== 1) {
                                            editDialog.input = listfolder.name;
                                            editDialog.folderId = listfolder.folderId;
                                            editDialog.open();
                                        } else {
                                            Options.warned("无法修改默认文件夹名称",0);
                                        }
                                    }
                                }
                                SButton {
                                    iconCharacter: "\uf08e"
                                    width: 36
                                    height: 36
                                    radius: 18
                                    buttonColor: "transparent"
                                    hoverColor: "#dcff9999"
                                    tipText: "删除文件夹"
                                    onClicked: {
                                        if(listfolder.folderId !== 1) {
                                            Options.dialog.openSimpleDialog("删除", "这将删除本文件夹，无法恢复，是否删除？",
                                                function() {
                                                    MyFolders.deleteFolder(listfolder.folderId);
                                                    Options.warned("已删除「我的文件夹」", 1);
                                                }
                                            );
                                        } else {
                                            Options.warned("无法删除默认文件夹",0);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 本地文件夹
            Item {
                id: localFile
                width: fileChildPage.width
                height: fileChildPage.height
                visible: false
                LocalMusicScanner {
                    id: localFileModel
                    nameFilters: ["*.mp3","*.wav","*.aac","*.flac","*.ogg","*.eac3","*.wma","*.ac3","*.alac","*.mkv","*.wmv","*.avi","*.mpeg4","*.m4a"]
                    recursive: Config.recursive
                    showDirs: false
                    sortField: filePage.localSortField
                    sortReversed: filePage.localSortReversed
                    onScanFinished: function(count) {
                        if (count > 0)
                            Options.warned("已加载 " + count + " 个音频文件", 1);
                    }
                }

                FolderDialog {
                    id: folderDialog
                    title: "选择音乐的文件夹"
                    onAccepted: {
                        // 获取选中的文件夹URL（file:// 格式）
                        const folderUrl = folderDialog.selectedFolder;
                        const folderPath = folderUrl.toString();
                        const folderName = folderPath.split('/').pop(); // 使用 '/' 分割，取最后一部分
                        LocalFolders.addFolder(folderName, "local", folderPath);
                        Options.warned("已定位本地文件夹", 1);

                    }
                }

                // 右侧操作区：普通态 / 选择态分组，组内宽度固定，出现时缩放淡入
                QButton {
                    id: importFolderBtn
                    anchors.right: parent.right
                    anchors.rightMargin: 16
                    y: 13
                    z: 2
                    height: 38
                    text: "导入目录"
                    iconCharacter: "\uf0f1"
                    onClicked: folderDialog.open()
                }
                Row {
                    anchors.right: importFolderBtn.left
                    anchors.rightMargin: 8
                    y: 13
                    z: 2
                    height: 38
                    spacing: 8
                    visible: filePage.setMode !== 2
                    opacity: visible ? 1 : 0
                    scale: visible ? 1 : 0.9
                    transformOrigin: Item.Right
                    Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                    QButton {
                        height: 38
                        radius: 19
                        borderWidth: 1
                        text: "选择"
                        iconCharacter: "\uf09f"
                        buttonColor: Theme.primaryColor
                        onClicked: filePage.setMode = 2
                    }
                }
                Row {
                    anchors.right: importFolderBtn.left
                    anchors.rightMargin: 8
                    y: 13
                    z: 2
                    height: 38
                    spacing: 8
                    visible: filePage.setMode === 2
                    opacity: visible ? 1 : 0
                    scale: visible ? 1 : 0.9
                    transformOrigin: Item.Right
                    Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                    Text {
                        height: 38
                        text: "已选择:" + filePage.chooseIndex.length + "项"
                        color: Theme.textColor
                        font.pixelSize: Style.textmain
                        verticalAlignment: Text.AlignVCenter
                    }
                    QButton {
                        height: 38
                        radius: 19
                        borderWidth: 1
                        text: "取消选择"
                        iconCharacter: "\uf09f"
                        buttonColor: Theme.containColor
                        onClicked: filePage.clearChoose()
                    }
                }

                QLocalView {
                    id: localFolderView
                    anchors.fill: parent
                    bottomMargin: filePage.setMode !== 0 ? 80 : 24
                    model: LocalFolders
                    clip: true
                    topMargin: 60
                    headerModel: ["标题","目录","","菜单"]

                    rebound: Transition {
                        NumberAnimation {
                            properties: "y"
                            duration: 480
                            easing.type: Easing.Bezier
                            easing.bezierCurve: [ 0.32, 0.12, 0.00, 1.00, 1, 1 ]
                        }
                    }
                    QAlertDialog {
                        id: editLocalDialog
                        title: "重命名"
                        message: "为文件夹重新命名新名称："
                        isInput: true
                        property int index
                        onConfirm: {
                            if(input!=="") {
                                LocalFolders.renameFolder(editLocalDialog.index, input);
                            } else {
                                Options.warned("请输入文件名",0);
                            }
                        }
                    }
                    delegate: Rectangle {
                        required property int folderId
                        required property string name
                        required property string path
                        required property int index
                        id: listLocalfolder
                        height: 64
                        width: localFolderView.width - 16
                        property bool chosen: filePage.setMode === 2 && filePage.chooseIndex.indexOf(listLocalfolder.folderId) !== -1
                        // 连续选中段：与收藏页一致，相邻选中行之间不收圆角
                        readonly property bool joinTop: listLocalfolder.chosen
                                && filePage.chosenRows.indexOf(listLocalfolder.index - 1) !== -1
                        readonly property bool joinBottom: listLocalfolder.chosen
                                && filePage.chosenRows.indexOf(listLocalfolder.index + 1) !== -1
                        color: "transparent"
                        // 拖动排序：被拖的行浮到上层并跟随指针
                        readonly property bool dragging: filePage.dragRow === listLocalfolder
                        z: listLocalfolder.dragging ? 2 : 0
                        transform: Translate {
                            y: listLocalfolder.dragging ? (filePage.dragTop - listLocalfolder.y) : 0
                            Behavior on y {
                                NumberAnimation { duration: listLocalfolder.dragging ? 0 : 180; easing.type: Easing.OutCubic }
                            }
                        }

                        QSelectRow {
                            id: selectLocalFolderBg
                            anchors.fill: parent
                            z: 0
                            selected: listLocalfolder.chosen
                            joinTop: listLocalfolder.joinTop
                            joinBottom: listLocalfolder.joinBottom
                        }

                        Rectangle {
                            anchors.fill: parent
                            topLeftRadius: listLocalfolder.joinTop ? 0 : Style.cubeRadius
                            topRightRadius: listLocalfolder.joinTop ? 0 : Style.cubeRadius
                            bottomLeftRadius: listLocalfolder.joinBottom ? 0 : Style.cubeRadius
                            bottomRightRadius: listLocalfolder.joinBottom ? 0 : Style.cubeRadius
                            color: Theme.hoverColor
                            opacity: !listLocalfolder.chosen && foldersArea.containsMouse ? 1 : 0
                            z: 1
                            Behavior on opacity { NumberAnimation { duration: 80 } }
                        }

                        Rectangle {
                            y: 8
                            x: 8
                            z: 4
                            width: 48
                            height: 48
                            color: Theme.containColor
                            radius: 10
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
                            x: 72
                            z: 3
                            width: parent.width / 2 - 108
                            height: 64
                            text: listLocalfolder.name
                            color: Theme.fontColor
                            font.bold: true
                            elide: Text.ElideRight
                            font.pixelSize: Style.textmain
                            verticalAlignment: Text.AlignVCenter
                        }
                        Text {
                            height: 60
                            z: 2
                            x: parent.width / 2 - 24
                            width: parent.width / 2 - 120
                            text: listLocalfolder.path.substring(8)
                            color: Theme.textColor
                            font.pixelSize: Style.textTip
                            elide: Text.ElideRight
                            verticalAlignment: Text.AlignVCenter
                        }

                        MouseArea {
                            id: foldersArea
                            anchors.fill: parent
                            hoverEnabled: true
                            // 选择模式下按住本行即可上下拖动，复用这个 MouseArea，不再加覆盖层
                            property real pressY: 0
                            property bool dragged: false
                            onPressed: (mouse) => {
                                dragged = false
                                pressY = mouse.y
                                filePage.dragBegin(localFolderView, listLocalfolder, mouse.y, 2)
                            }
                            onPositionChanged: (mouse) => {
                                if (filePage.dragRow !== listLocalfolder) return
                                if (!dragged) {
                                    if (Math.abs(mouse.y - pressY) < 4) return
                                    dragged = true
                                }
                                filePage.dragMove(localFolderView, listLocalfolder, mouse.y)
                            }
                            onReleased: filePage.dragEnd()
                            onCanceled: filePage.dragEnd()
                            onClicked: {
                                if (dragged) return
                                if(filePage.setMode === 2) {
                                    selectLocalFolderBg.flash();
                                    filePage.toggleChoose(listLocalfolder.folderId, listLocalfolder.index);
                                } else {
                                    localFileModel.folder = listLocalfolder.path;
                                    Options.exitIndex = 1
                                    localFileModel.clearSearch();
                                    localFolderMusic.searching = false;
                                    localFolderMusic.opened(listLocalfolder.name,"");
                                }
                            }

                            Row {
                                anchors.right: parent.right
                                anchors.rightMargin: 20
                                spacing: 2
                                z: 2
                                y: 12
                                height: 36
                                SButton {
                                    iconCharacter: "\uf050"
                                    width: 36
                                    height: 36
                                    radius: 18
                                    buttonColor: "transparent"
                                    tipText: "打开文件夹位置"
                                    onClicked: {
                                        if (listLocalfolder.path) {
                                            Qt.openUrlExternally(listLocalfolder.path);
                                        } else {
                                            Options.warned("无法定位文件夹", 0);
                                        }
                                    }
                                }
                                SButton {
                                    iconCharacter: "\uf005"
                                    width: 36
                                    height: 36
                                    radius: 18
                                    buttonColor: "transparent"
                                    tipText: "重命名文件夹"

                                    onClicked: {
                                        editLocalDialog.input = listLocalfolder.name
                                        editLocalDialog.index = listLocalfolder.folderId
                                        editLocalDialog.open()
                                    }
                                }
                                SButton {
                                    iconCharacter: "\uf08e"
                                    width: 36
                                    height: 36
                                    radius: 18
                                    buttonColor: "transparent"
                                    hoverColor: "#dcff9999"
                                    tipText: "删除文件夹"
                                    onClicked: {
                                        Options.dialog.openSimpleDialog("删除", "这将移除本文件夹，是否删除？",
                                            function() {
                                                LocalFolders.deleteFolder(listLocalfolder.folderId);
                                                Options.warned("已移除本地文件夹", 1);
                                            }
                                        );
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    AnimatorWindow {
        id: folderMusic
        mainTarget: fileMain
        winIndex: 1
        property bool searching: false

        content: Item {
            // 显式跟随窗口尺寸：AnimatorWindow 的 Loader 没有尺寸，内容项若用
            // anchors.fill: parent 会退化成 0×0，右侧按钮（取消选择/导入）就会被
            // 锚到负坐标，飞到左侧栏上。
            width: folderMusic.width
            height: folderMusic.height

            FileDialog {
                id: musicfileDialog
                title: "选择音乐文件"
                fileMode: FileDialog.OpenFiles
                nameFilters: ["音频文件 (*.mp3 *.wav *.aac *.flac *.ogg *.eac3 *.wma *.ac3 *.alac *.mkv *.wmv *.avi *.mpeg4 *.m4a)"]
                onAccepted: {
                    // 获取选中的文件URL（file:// 格式）
                    const fileUrls = musicfileDialog.selectedFiles;

                    // 先批量转换为本地路径，再一次交给 C++ 侧事务写入，
                    // 避免上千首歌曲重复打开DB/刷新列表导致界面假死。
                    const importList = [];
                    for (let i = 0; i < fileUrls.length; i++) {
                        let filePath = fileUrls[i].toString();
                        if (filePath.startsWith("file:///")) {
                            filePath = filePath.substring(8);// 去前8字符：file:///
                        }
                        const fileName = filePath.split('/').pop(); // 使用 '/' 分割，取最后一部分
                        if (fileName && filePath) {
                            importList.push({ name: fileName, path: filePath, artist: "" });
                        }
                    }

                    if (importList.length > 0)
                        Songs.addSongs(Songs.folderId, importList);
                }
                onRejected: {
                    console.log("操作取消");
                }
            }

            QSortModel {
                id: songSort
                model: Songs
                options: [
                    { label: "默认顺序", mode: 0, desc: false },
                    { label: "文件名 A→Z", mode: 1, desc: false },
                    { label: "文件名 Z→A", mode: 1, desc: true }
                ]
                nameRole: "name"
            }

            QSortModel {
                id: songSearchSort
                model: Songs.searchResults
                options: songSort.options
                nameRole: "name"
            }

            // 顶栏
            Row {
                id: filePlayRow3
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
                    tipText: "播放当前文件夹全部歌曲"
                    onClicked: {
                        filePage.addAllSongModelToList(true);
                    }
                }
                SButton {
                    width: 36
                    height: 36
                    radius: Style.labelRadius
                    iconCharacter: "\uf095"
                    buttonColor: Theme.sideColor
                    tipText: "全部加入播放列表"
                    onClicked: {
                        filePage.addAllSongModelToList(false);
                    }
                }
                SButton {
                    width: 36
                    height: 36
                    radius: Style.labelRadius
                    iconCharacter: "\uf10c"
                    buttonColor: Theme.sideColor
                    tipText: "重新解析标签并刷新"
                    onClicked: {
                        Songs.clearSearch();
                        folderMusic.searching = false;
                        filterInput1.text = "";
                        // 丢弃 TAG 缓存重读（普通刷新只读库）
                        Songs.rescanTags();
                        fileView.scrollTop();
                        Options.warned("已刷新当前列表", 1);
                    }
                }
                SButton {
                    id: songSortBtn
                    width: 48
                    height: 36
                    radius: Style.labelRadius
                    iconCharacter: "\uf10b"
                    buttonColor: Theme.sideColor
                    tipText: "排序方式（再次点击反向）"
                    onClicked: songSortMenu.popup(1, songSortBtn.height + 6)

                    QMenu {
                        id: songSortMenu
                        model: songSort.options.map(o => o.label)
                        parent: songSortBtn
                        current: songSort.menuIndex
                        onClicked: (i) => {
                            songSort.selectMenu(i);
                            songSearchSort.selectMenu(i);
                            fileView.scrollTop();
                        }
                    }
                }
            }

            QButton {
                id: importSongBtn
                anchors.right: parent.right
                anchors.rightMargin: 24
                y: 26
                z: 2
                height: 40
                width: 100
                radius: 20
                iconCharacter: "\uf10d"
                text: "导入"
                onClicked: musicfileDialog.open()
            }
            Row {
                anchors.right: importSongBtn.left
                anchors.rightMargin: 8
                y: 26
                z: 2
                height: 40
                spacing: 8
                visible: filePage.setMode !== 3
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
                    onClicked: filePage.setMode = 3
                }
            }
            Row {
                anchors.right: importSongBtn.left
                anchors.rightMargin: 8
                y: 26
                z: 2
                height: 40
                spacing: 8
                visible: filePage.setMode === 3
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
                    buttonColor: filePage.isAllChosen() ? Theme.themeColor : Theme.primaryColor
                    textColor: filePage.isAllChosen() ? Theme.primaryColor : Theme.fontColor
                    tipText: filePage.isAllChosen() ? "取消全选" : "全选"
                    onClicked: filePage.toggleAllChoose()
                }
                QButton {
                    id: songCancelBtn
                    height: 40
                    radius: 20
                    borderWidth: 1
                    text: "取消选择"
                    iconCharacter: "\uf09f"
                    buttonColor: Theme.containColor
                    onClicked: filePage.clearChoose()
                }
            }

            QTextField {
                id: filterInput1
                x: folderMusic.width - width - 24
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
                onTextChanged: filterDebounce1.restart()
                background: Rectangle {
                    radius: Style.labelRadius
                    color: Theme.primaryColor
                    border.width: 2
                    border.color: filterInput1.focus ? Theme.themeColor : Theme.sideColor
                }
                SButton {
                    visible: filterInput1.text !== ""
                    y: 2
                    x: parent.width - 34
                    width: 32
                    height: 32
                    radius: Style.labelRadius
                    iconCharacter: "\uf025"
                    iconSize: 15
                    buttonColor: "transparent"
                    onClicked: {
                        filterInput1.text = "";
                        Songs.clearSearch();
                        folderMusic.searching = false;
                    }
                }
                Timer {
                    id: filterDebounce1
                    interval: 250
                    onTriggered: {
                        const t = filterInput1.text.trim();
                        if (t === "") {
                            Songs.clearSearch();
                            folderMusic.searching = false;
                        } else {
                            folderMusic.searching = true;
                            Songs.startSearch(t);
                        }
                    }
                }
            }

            // 已选择数量：贴在搜索框左侧，与搜索框同一行
            Text {
                visible: opacity > 0
                x: filterInput1.x - width - 12
                width: Math.max(0, Math.min(implicitWidth,
                    filterInput1.x - 12 - (filePlayRow3.x + filePlayRow3.width) - 12))
                y: filterInput1.y
                height: filterInput1.height
                text: "已选择:" + filePage.chooseIndex.length + "项"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
                opacity: filePage.setMode === 3 ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                Behavior on x { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
            }

            QLocalView {
                id: fileView
                x: 24
                y: 128
                width: folderMusic.width - 32
                height: folderMusic.height - 128
                model: folderMusic.searching ? songSearchSort : songSort
                clip: true
                bottomMargin: filePage.setMode !== 0 ? 80 : 24
                // 委托已处理 onReused/onPooled，可复用
                reuseItems: true
                property int transY: 0
                transform: Translate { y: fileView.transY }
                populate: Transition {
                    id: localFileLoadAnime2
                    enabled: Style.premiumAnime
                    SequentialAnimation {
                        NumberAnimation {
                            properties: "opacity"
                            from: 0
                            to: 0
                            duration: Math.min(localFileLoadAnime2.ViewTransition.index, 12) * 40
                        }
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
                }
                // 0 立即播放 / 1 下一首播放 / 2 加入列表 / 3 音频详情 / 4 编辑元数据 / 5 从文件夹移除
                onMenuClicked: (index, choice) => {
                    const r = filePage.menuRow
                    if (!r || !r.path) return
                    if (choice === 0) {
                        Playback.playItem(r.title, r.path, r.artist, -1)
                    } else if (choice === 1) {
                        Playback.playNext(r.title, r.path, r.artist, -1)
                        Options.warned("已设为下一首播放", 1)
                    } else if (choice === 2) {
                        const added = Playback.enqueue(r.title, r.path, r.artist, -1)
                        Options.warned(added ? "已加入播放列表" : "已在播放列表中", added ? 1 : 0)
                    } else if (choice === 3) {
                        audioInfoDialog.showInfo(r.path)
                    } else if (choice === 4) {
                        metaDialog.edit(r.path, 0)
                    } else if (choice === 5) {
                        Songs.deleteSong(r.songId)
                        Options.warned("已从文件夹移除", 1)
                    }
                }
                delegate: Rectangle {
                    required property int songId
                    required property string name
                    required property string path
                    required property string artist
                    required property string tagTitle
                    required property string tagArtist
                    required property string tagCoverUrl
                    required property int duration
                    required property int index
                    id: listfile
                    height: 60
                    width: fileView.width - 16
                    radius: Style.cubeRadius
                    property bool chosen: filePage.setMode === 3 && filePage.chooseIndex.indexOf(listfile.songId) !== -1
                    // 连续选中段：与收藏页一致，相邻选中行之间不收圆角
                    readonly property bool joinTop: listfile.chosen
                                                    && filePage.chosenRows.indexOf(listfile.index - 1) !== -1
                    readonly property bool joinBottom: listfile.chosen
                                                    && filePage.chosenRows.indexOf(listfile.index + 1) !== -1
                    color: Playback.player.source === listfile.path ? Theme.containColor : "transparent"
                    property int transY: 0
                    transform: Translate { y: listfile.transY }

                    ListView.onReused: { listfile.transY = 0; listfile.opacity = 1; selectSongBg.reset(); }
                    ListView.onPooled: { listfile.transY = 0; listfile.opacity = 1; selectSongBg.reset(); }

                    QSelectRow {
                        id: selectSongBg
                        anchors.fill: parent
                        z: 0
                        selected: listfile.chosen
                        joinTop: listfile.joinTop
                        joinBottom: listfile.joinBottom
                    }

                    readonly property string coverUrl: {
                        if (listfile.tagCoverUrl !== "") return listfile.tagCoverUrl;
                        if (!listfile.path) return "";
                        return MusicApi.readLocalCoverHint(listfile.path);
                    }
                    property string songTitle: listfile.tagTitle || listfile.name
                    property string artistName: listfile.tagArtist || listfile.artist || ""

                    Behavior on color { ColorAnimation { duration: 120 } }

                    QPicture {
                        y: 8
                        x: 8
                        z: 4
                        width: 44
                        height: 44
                        image: listfile.coverUrl
                        radius: 10
                    }

                    Text {
                        height: 60
                        x: 72
                        z: 3
                        width: parent.width / 2 - 108
                        text: listfile.songTitle
                        color: Theme.fontColor
                        font.bold: true
                        font.pixelSize: Style.textmain
                        elide: Text.ElideRight
                        verticalAlignment: Text.AlignVCenter
                        Behavior on color { ColorAnimation { duration: 120 } }
                    }
                    Text {
                        height: 60
                        x: parent.width / 2 - 24
                        width: parent.width / 2 - 120
                        z: 2
                        visible: listfile.artistName !== ""
                        text: listfile.artistName
                        color: Theme.textColor
                        font.pixelSize: Style.textTip
                        elide: Text.ElideRight
                        verticalAlignment: Text.AlignVCenter
                    }
                    Text {
                        x: fileView.width - 92
                        y: 16
                        width: 60
                        height: 28
                        text: listfile.duration > 0 ? Playback.fmt(listfile.duration * 1000) : ""
                        color: Theme.textColor
                        font.bold: false
                        elide: Text.ElideRight
                        font.pixelSize: Style.text
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignHCenter
                    }
                    Rectangle {
                        width: listfile.width
                        height: 60
                        topLeftRadius: listfile.joinTop ? 0 : Style.cubeRadius
                        topRightRadius: listfile.joinTop ? 0 : Style.cubeRadius
                        bottomLeftRadius: listfile.joinBottom ? 0 : Style.cubeRadius
                        bottomRightRadius: listfile.joinBottom ? 0 : Style.cubeRadius
                        color: Theme.hoverColor
                        opacity: !listfile.chosen && fileArea.hovered ? 1 : 0
                        Behavior on opacity { NumberAnimation { duration: 128; easing.type: Easing.OutCubic } }
                        TapHandler {
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onTapped: (a,button) => {
                                if (button === Qt.LeftButton) {
                                    if(filePage.setMode === 3) {
                                        selectSongBg.flash();
                                        filePage.toggleChoose(listfile.songId, listfile.index);
                                    } else {
                                        filePage.playLocalEntry(listfile.path, listfile.songTitle, listfile.artistName);
                                    }
                                } else {
                                    fileView.menu.index = listfile.index;
                                    filePage.menuRow = { path: listfile.path, title: listfile.songTitle, artist: listfile.artistName, songId: listfile.songId };
                                    fileView.menu.popup();
                                }
                                filePage.forceActiveFocus();
                            }
                        }
                        HoverHandler {
                            id: fileArea
                        }
                        SButton {
                            id: fileListAdd
                            iconCharacter: "\uf095"
                            x: fileView.toolX
                            y: 12
                            width: 36
                            height: 36
                            radius: 18
                            buttonColor: "transparent"
                            tipText: "加入播放列表"
                            onClicked: filePage.enqueueLocalEntry(listfile.path, listfile.songTitle,
                                                                  listfile.artistName)
                        }
                        SButton {
                            id: fileOpen
                            iconCharacter: "\uf107"
                            x: fileView.toolX + 38
                            y: 12
                            width: 36
                            height: 36
                            radius: 18
                            buttonColor: "transparent"
                            tipText: "打开所在文件夹"
                            onClicked: {
                                filePage.openSongFolder(listfile.path);
                            }
                        }
                        SButton {
                            id: fileDelete
                            iconCharacter: "\uf08e"
                            x: fileView.toolX + 76
                            y: 12
                            width: 36
                            height: 36
                            radius: 18
                            buttonColor: "transparent"
                            hoverColor: "#dcff9999"
                            tipText: "从当前文件夹移除"
                            onClicked: {
                                Songs.deleteSong(listfile.songId);
                                Options.warned("已从文件夹移除", 1);
                            }
                        }
                    }
                }
            }
        }
    }

    AnimatorWindow {
        id: localFolderMusic
        mainTarget: fileMain
        winIndex: 1
        property bool searching: false

        content: Item {
            width: localFolderMusic.width
            height: localFolderMusic.height

            // 顶栏
            Row {
                id: filePlayRow4
                x: 136
                y: 76
                height: 36
                spacing: 6
                QButton {
                    height: 36; width: 96
                    radius: Style.labelRadius
                    iconCharacter: "\uf00e"
                    text: "播放"
                    buttonColor: Theme.sideColor
                    tipText: "播放当前文件夹全部歌曲"
                    onClicked: {
                        filePage.addAllLocalFilesToList(true);
                    }
                }
                SButton {
                    width: 36
                    height: 36
                    radius: Style.labelRadius
                    iconCharacter: "\uf095"
                    buttonColor: Theme.sideColor
                    tipText: "全部加入播放列表"
                    onClicked: {
                        filePage.addAllLocalFilesToList(false);
                    }
                }
                SButton {
                    width: 36
                    height: 36
                    radius: Style.labelRadius
                    iconCharacter: "\uf10c"
                    buttonColor: Theme.sideColor
                    tipText: "刷新当前文件夹"
                    onClicked: {
                        localFileModel.clearSearch();
                        localFolderMusic.searching = false;
                        filterInput2.text = "";
                        localFileModel.rescan();
                        localFileView.scrollTop();
                        Options.warned("已刷新当前列表", 1);
                    }
                }
                SButton {
                    id: localSortBtn
                    width: 48
                    height: 36
                    radius: Style.labelRadius
                    iconCharacter: "\uf10b"
                    buttonColor: Theme.sideColor
                    tipText: "排序方式"
                    onClicked: localSortMenu.popup(1, localSortBtn.height + 6)
                    QMenu {
                        id: localSortMenu
                        model: filePage.localSortOptions.map(o => o.label)
                        current: filePage.localSortMenuIndex
                        parent: localSortBtn
                        onClicked: (i) => {
                            filePage.localSortField = filePage.localSortOptions[i].field;
                            filePage.localSortReversed = filePage.localSortOptions[i].desc;
                            localFileView.scrollTop();
                        }
                    }
                }
            }

            QButton {
                id: showInFolderBtn
                anchors.right: parent.right
                anchors.rightMargin: 24
                y: 26
                z: 2
                height: 40
                radius: 20
                text: "文件夹中显示"
                iconCharacter: "\uf0fb"
                onClicked: Qt.openUrlExternally(localFileModel.folder)
            }
            Row {
                anchors.right: showInFolderBtn.left
                anchors.rightMargin: 8
                y: 26
                z: 2
                height: 40
                spacing: 8
                visible: filePage.setMode !== 4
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
                    onClicked: filePage.setMode = 4
                }
            }
            Row {
                anchors.right: showInFolderBtn.left
                anchors.rightMargin: 8
                y: 26
                z: 2
                height: 40
                spacing: 8
                visible: filePage.setMode === 4
                opacity: visible ? 1 : 0
                scale: visible ? 1 : 0.9
                transformOrigin: Item.Right
                Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                Behavior on scale { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                QButton {
                    width: localCancelBtn.width
                    height: 40
                    radius: 20
                    borderWidth: 1
                    text: "全选"
                    buttonColor: filePage.isAllChosen() ? Theme.themeColor : Theme.primaryColor
                    textColor: filePage.isAllChosen() ? Theme.primaryColor : Theme.fontColor
                    tipText: filePage.isAllChosen() ? "取消全选" : "全选"
                    onClicked: filePage.toggleAllChoose()
                }
                QButton {
                    id: localCancelBtn
                    height: 40
                    radius: 20
                    borderWidth: 1
                    text: "取消选择"
                    iconCharacter: "\uf09f"
                    buttonColor: Theme.containColor
                    onClicked: filePage.clearChoose()
                }
            }

            QTextField {
                id: filterInput2
                x: localFolderMusic.width - width - 24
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
                onTextChanged: filterDebounce2.restart()
                background: Rectangle {
                    radius: Style.labelRadius
                    color: Theme.primaryColor
                    border.width: 2
                    border.color: filterInput2.focus ? Theme.themeColor : Theme.sideColor
                }
                SButton {
                    visible: filterInput2.text !== ""
                    y: 2
                    x: parent.width - 34
                    width: 32
                    height: 32
                    radius: Style.labelRadius
                    iconCharacter: "\uf025"
                    iconSize: 15
                    buttonColor: "transparent"
                    onClicked: {
                        filterInput2.text = "";
                        localFileModel.clearSearch();
                        localFolderMusic.searching = false;
                    }
                }
                Timer {
                    id: filterDebounce2
                    interval: 250
                    onTriggered: {
                        const t = filterInput2.text.trim();
                        if (t === "") {
                            localFileModel.clearSearch();
                            localFolderMusic.searching = false;
                        } else {
                            localFolderMusic.searching = true;
                            localFileModel.startSearch(t);
                        }
                    }
                }
            }

            // 已选择数量：贴在搜索框左侧，与搜索框同一行
            Text {
                visible: opacity > 0
                x: filterInput2.x - width - 12
                width: Math.max(0, Math.min(implicitWidth,
                    filterInput2.x - 12 - (filePlayRow4.x + filePlayRow4.width) - 12))
                y: filterInput2.y
                height: filterInput2.height
                text: "已选择:" + filePage.chooseIndex.length + "项"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
                opacity: filePage.setMode === 4 ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                Behavior on x { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
            }

            QLocalView {
                id: localFileView
                x: 24
                y: 128
                width: localFolderMusic.width - 32
                height: localFolderMusic.height - 128
                model: localFolderMusic.searching ? localFileModel.searchResults : localFileModel
                clip: true
                bottomMargin: filePage.setMode !== 0 ? 80 : 24
                // 委托已处理 onReused/onPooled，可复用
                reuseItems: true
                populate: Transition {
                    id: localFileLoadAnime
                    enabled: Style.premiumAnime
                    SequentialAnimation {
                        NumberAnimation {
                            properties: "opacity"
                            from: 0
                            to: 0
                            duration: Math.min(localFileLoadAnime.ViewTransition.index, 12) * 40
                        }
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
                }
                // 0 立即播放 / 1 下一首播放 / 2 加入列表 / 3 音频详情 / 4 编辑元数据 / 5 移入回收站
                onMenuClicked: (index, choice) => {
                    const r = filePage.menuRow
                    if (!r || !r.path) return
                    if (choice === 0) {
                        Playback.playItem(r.title, r.path, r.artist, -1)
                    } else if (choice === 1) {
                        Playback.playNext(r.title, r.path, r.artist, -1)
                        Options.warned("已设为下一首播放", 1)
                    } else if (choice === 2) {
                        const added = Playback.enqueue(r.title, r.path, r.artist, -1)
                        Options.warned(added ? "已加入播放列表" : "已在播放列表中", added ? 1 : 0)
                    } else if (choice === 3) {
                        audioInfoDialog.showInfo(r.path)
                    } else if (choice === 4) {
                        metaDialog.edit(r.path, 1)
                    } else if (choice === 5) {
                        filePage.deleteLocalFile(r.path, r.title)
                    }
                }
                delegate: Rectangle {
                    required property url fileUrl
                    required property string fileName
                    required property string title
                    required property string artist
                    required property int duration
                    required property int index
                    required property string cover
                    id: listLocalFile
                    height: 60
                    width: localFileView.width - 16
                    radius: Style.cubeRadius
                    property bool chosen: filePage.setMode === 4 && filePage.chooseIndex.indexOf(listLocalFile.fileUrl.toString()) !== -1
                    // 连续选中段：与收藏页一致，相邻选中行之间不收圆角
                    readonly property bool joinTop: listLocalFile.chosen
                            && filePage.chosenRows.indexOf(listLocalFile.index - 1) !== -1
                    readonly property bool joinBottom: listLocalFile.chosen
                            && filePage.chosenRows.indexOf(listLocalFile.index + 1) !== -1
                    color: Playback.player.source === listLocalFile.fileUrl ? Theme.containColor : "transparent"
                    property int transY: 0
                    transform: Translate { y: listLocalFile.transY }

                    // reuseItems 下非 model 提供的属性不会随复用自动恢复，按官方建议手动复位
                    ListView.onReused: { listLocalFile.transY = 0; listLocalFile.opacity = 1; selectFileBg.reset(); }
                    ListView.onPooled: { listLocalFile.transY = 0; listLocalFile.opacity = 1; selectFileBg.reset(); }

                    QSelectRow {
                        id: selectFileBg
                        anchors.fill: parent
                        z: 0
                        selected: listLocalFile.chosen
                        joinTop: listLocalFile.joinTop
                        joinBottom: listLocalFile.joinBottom
                    }

                    readonly property string rowPath: listLocalFile.fileUrl ? listLocalFile.fileUrl.toString() : ""
                    property string songTitle: listLocalFile.title || listLocalFile.fileName
                    property string artistName: listLocalFile.artist || ""

                    Behavior on color { ColorAnimation { duration: 120 } }

                    QPicture {
                        y: 8
                        x: 8
                        z: 4
                        width: 44
                        height: 44
                        image: {
                            if (listLocalFile.cover !== "") return listLocalFile.cover;
                            if (!listLocalFile.rowPath) return "";
                            return MusicApi.readLocalCoverHint(listLocalFile.rowPath);
                        }
                        radius1: 10
                        radius2: 10
                        radius3: 10
                        radius4: 10
                    }

                    Text {
                        height: 60
                        x: 72
                        z: 3
                        width: parent.width / 2 - 108
                        text: listLocalFile.songTitle
                        color: Theme.fontColor
                        font.bold: true
                        font.pixelSize: Style.textmain
                        elide: Text.ElideRight
                        verticalAlignment: Text.AlignVCenter
                        Behavior on color { ColorAnimation { duration: 120 } }
                    }
                    Text {
                        x: parent.width / 2 - 24
                        height: 60
                        z: 2
                        width: parent.width / 2 - 120
                        visible: listLocalFile.artistName !== ""
                        text: listLocalFile.artistName
                        color: Theme.textColor
                        font.pixelSize: Style.textTip
                        elide: Text.ElideRight
                        verticalAlignment: Text.AlignVCenter
                    }
                    Text {
                        x: localFileView.width - 92
                        y: 16
                        width: 60
                        height: 28
                        text: Playback.fmt(listLocalFile.duration * 1000) || ""
                        color: Theme.textColor
                        font.bold: false
                        elide: Text.ElideRight
                        font.pixelSize: Style.text
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignHCenter
                    }

                    Rectangle {
                        width: listLocalFile.width
                        height: 60
                        topLeftRadius: listLocalFile.joinTop ? 0 : Style.cubeRadius
                        topRightRadius: listLocalFile.joinTop ? 0 : Style.cubeRadius
                        bottomLeftRadius: listLocalFile.joinBottom ? 0 : Style.cubeRadius
                        bottomRightRadius: listLocalFile.joinBottom ? 0 : Style.cubeRadius
                        color: Theme.hoverColor
                        opacity: !listLocalFile.chosen && localFileArea.hovered ? 1 : 0
                        Behavior on opacity { NumberAnimation { duration: 128; easing.type: Easing.OutCubic } }
                        TapHandler {
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onTapped: (a,button) => {
                                if (button === Qt.LeftButton) {
                                    if(filePage.setMode === 4) {
                                        selectFileBg.flash();
                                        filePage.toggleChoose(listLocalFile.fileUrl.toString(), listLocalFile.index);
                                    } else {
                                        filePage.playLocalEntry(listLocalFile.fileUrl.toString(), listLocalFile.songTitle, listLocalFile.artistName);
                                    }
                                } else {
                                    localFileView.menu.index = listLocalFile.index;
                                    filePage.menuRow = { path: listLocalFile.fileUrl.toString(), title: listLocalFile.songTitle, artist: listLocalFile.artistName, songId: -1 };
                                    localFileView.menu.popup();
                                }
                                filePage.forceActiveFocus();
                            }
                        }
                        HoverHandler {
                            id: localFileArea
                        }
                        SButton {
                            iconCharacter: "\uf095"
                            x: localFileView.toolX
                            y: 12
                            width: 36
                            height: 36
                            radius: 18
                            buttonColor: "transparent"
                            tipText: "加入播放列表"
                            onClicked: filePage.enqueueLocalEntry(listLocalFile.fileUrl.toString(), listLocalFile.songTitle, listLocalFile.artistName)
                        }
                        SButton {
                            iconCharacter: "\uf107"
                            x: localFileView.toolX + 38
                            y: 12
                            width: 36
                            height: 36
                            radius: 18
                            buttonColor: "transparent"
                            tipText: "打开所在文件夹"
                            onClicked: filePage.openSongFolder(listLocalFile.fileUrl.toString());
                        }
                        SButton {
                            iconCharacter: "\uf08e"
                            x: localFileView.toolX + 76
                            y: 12
                            width: 36
                            height: 36
                            radius: 18
                            buttonColor: "transparent"
                            hoverColor: "#dcff9999"
                            tipText: "从本地文件夹移除（移入回收站）"
                            onClicked: filePage.deleteLocalFile(listLocalFile.fileUrl.toString(), listLocalFile.fileName)
                        }
                    }
                }
            }
        }
    }

    // 批量删除进度提示
    Popup {
        id: deleteProgressDialog
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        focus: true
        closePolicy: Popup.NoAutoClose
        width: 380
        height: deleteContentCol.implicitHeight + 40
        property int processed: 0
        property int total: 0

        background: Rectangle {
            color: Theme.primaryColor
            radius: Style.cubeRadius
            border.width: 1
            border.color: Theme.sideColor
        }

        contentItem: Column {
            id: deleteContentCol
            anchors.fill: parent
            anchors.margins: 20
            spacing: 12

            Text {
                text: "正在移入回收站"
                font.pixelSize: 18
                font.bold: true
                color: Theme.fontColor
            }

            Text {
                text: deleteProgressDialog.total > 0
                      ? "已处理 " + deleteProgressDialog.processed + " / " + deleteProgressDialog.total
                      : "正在准备…"
                font.pixelSize: 13
                color: Theme.fontColor
            }

            Rectangle {
                width: parent.width
                height: 8
                radius: 4
                color: Theme.sideColor

                Rectangle {
                    width: parent.width * (deleteProgressDialog.total > 0
                                           ? Math.min(1, deleteProgressDialog.processed / deleteProgressDialog.total)
                                           : 0)
                    height: parent.height
                    radius: 4
                    color: Theme.themeColor
                    Behavior on width { NumberAnimation { duration: 120 } }
                }
            }

            Text {
                width: parent.width
                text: "删除过程中请勿关闭程序"
                font.pixelSize: 12
                color: Theme.fontColor
                opacity: 0.7
            }
        }
    }

    Connections {
        target: localFileModel
        function onDeleteProgress(processed: int, total: int): void {
            deleteProgressDialog.processed = processed;
            deleteProgressDialog.total = total;
        }
        function onDeleteFinished(removed: int, failedCount: int): void {
            deleteProgressDialog.close();
            if (failedCount > 0)
                Options.warned("已移入回收站 " + removed + " 个，失败 " + failedCount + " 个", 0);
            else
                Options.warned("已将 " + removed + " 个文件移入回收站", 1);
        }
    }

    Connections {
        target: folderMusic
        function onVisibleChanged(): void {
            if (!folderMusic.visible) filePage.clearChoose();
        }
    }
    Connections {
        target: localFolderMusic
        function onVisibleChanged(): void {
            if (!localFolderMusic.visible) filePage.clearChoose();
        }
    }

    // 选择模式：批量动作收成右下角紧凑胶囊
    QSelectBar {
        id: chooseArea
        width: barRow.implicitWidth + 2 * chooseArea.padding
        x: filePage.width - width - 24
        y: filePage.height - height - 12
        z: 21
        opacity: filePage.setMode !== 0 ? 1 : 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
        transform: Translate {
            y: filePage.setMode !== 0 ? 0 : 14
            Behavior on y { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
        }
        Row {
            id: barRow
            anchors.centerIn: parent
            spacing: 6
            QButton {
                shadowEnabled: false
                height: 32
                radius: 16
                borderWidth: 1
                buttonColor: Theme.themeColor
                textColor: Theme.primaryColor
                text: "加入播放列表"
                // 用宽度收起而不是 visible：Row 对子项显隐不会立即重排
                width: filePage.setMode >= 3 ? implicitContentWidth + 32 : 0
                opacity: filePage.setMode >= 3 ? 1 : 0
                enabled: filePage.setMode >= 3
                onClicked: filePage.addChosenToList()
            }
            QButton {
                shadowEnabled: false
                height: 32
                radius: 16
                borderWidth: 1
                buttonColor: "#fa4642"
                textColor: "#ffffff"
                text: "删除"
                onClicked: {
                    const tip = filePage.setMode === 4 ? "这将把这些文件移入回收站，是否删除？"
                            : filePage.setMode === 3 ? "这将从文件夹移除这些歌曲，无法恢复，是否删除？"
                            : "这将删除这些文件夹，无法恢复，是否删除？";
                    Options.dialog.openSimpleDialog("删除", tip,
                        function() {
                            filePage.deleteChosen();
                        }
                    );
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
                onClicked: filePage.clearChoose()
            }
        }
    }

    AudioInfoDialog {
        id: audioInfoDialog
    }

    MetaEditorDialog {
        id: metaDialog
        onSaved: (filePath, source) => {
            if (source === 0)
                Songs.rescanTags(filePath)
            else
                localFileModel.rescan()
        }
    }
}
