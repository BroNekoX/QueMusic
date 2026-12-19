// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// WebDAV 分页：服务器列表 + 目录浏览（视觉与「我的文件夹 / 本地文件夹」一致）
pragma ComponentBehavior: Bound
import QtQuick

import QueMusic 1.0

Item {
    id: root

    property bool browsing: false        // false = 服务器列表，true = 目录浏览
    property string serverName: ""
    property string editingId: ""        // 非空表示编辑既有服务器

    WebDavModel { id: browser }

    Connections {
        target: WebDav
        function onTestFinished(id, ok, message) {
            Options.warned(message, ok ? 1 : 2)
        }
    }

    Connections {
        target: browser
        function onStateChanged() {
            if (browser.serverId && browser.dirUrl)
                WebDav.rememberDir(browser.serverId, browser.dirUrl)
        }
    }

    function openServer(server: var): void {
        root.serverName = server.name || server.url;
        root.browsing = true;
        const last = WebDav.lastDir(server.id)
        browser.openServer(server.id, WebDav.authHeader(server.id), server.url,
                           last && last.indexOf(server.url) === 0 ? last : "");
    }

    function openForm(server: var): void {
        root.editingId = server ? server.id : "";
        serverDialog.nameText = server ? (server.name || "") : ""
        serverDialog.urlText = server ? (server.url || "") : ""
        serverDialog.userText = server ? WebDav.userOf(server.id) : ""
        serverDialog.passText = ""
        serverDialog.open();
    }

    function submitForm(): void {
        const url = serverDialog.urlText.trim()
        if (!url) {
            Options.warned("请填写服务器地址", 0)
            serverDialog.open();         // 校验不过就留在弹窗里
            return
        }
        if (root.editingId)
            WebDav.updateServer(root.editingId, serverDialog.nameText, url,
                                serverDialog.userText, serverDialog.passText)
        else
            WebDav.addServer(serverDialog.nameText, url, serverDialog.userText, serverDialog.passText)
    }

    function deleteServer(server: var): void {
        Options.dialog.openSimpleDialog("删除", "将移除该 WebDAV 服务器，是否删除？", function() {
            WebDav.removeServer(server.id)
            Options.warned("已移除服务器", 1)
        })
    }

    function playRow(index: int): void {
        const row = browser.at(index)
        if (!row.url || row.isDir)
            return
        WebDav.rememberSidecars(row.url, row.lyricsUrl, row.coverUrl)
        // 与本地列表一致：先入播放列表再起播（直接 playWebDav 的话队列里没有它，上一首/下一首会丢）
        Playback.playItem(row.title, row.url, row.artist || "", Playback.kSourceWebDav)
    }

    // 右侧操作区
    Row {
        x: parent.width - width - 16
        y: 13
        z: 2
        spacing: 8
        QButton {
            height: 38
            text: root.browsing ? "返回" : "新建服务器"
            iconCharacter: root.browsing ? "\uf112" : "\uf067"
            onClicked: {
                if (root.browsing)
                    root.browsing = false;
                else
                    root.openForm(null);
            }
        }
        QButton {
            height: 38
            visible: root.browsing
            enabled: browser.canGoUp
            text: "上一级"
            iconCharacter: "\uf062"
            onClicked: browser.goUp()
        }
        QButton {
            height: 38
            visible: root.browsing
            text: "刷新"
            iconCharacter: "\uf021"
            onClicked: browser.refresh()
        }
    }

    // 服务器列表
    QLocalView {
        id: serverView
        anchors.fill: parent
        topMargin: 60
        clip: true
        visible: !root.browsing
        model: WebDav.servers
        headerModel: ["名称","地址","","菜单"]
        menuModel: ["打开","编辑","删除"]

        rebound: Transition {
            NumberAnimation {
                properties: "y"
                duration: 480
                easing.type: Easing.Bezier
                easing.bezierCurve: [ 0.32, 0.12, 0.00, 1.00, 1, 1 ]
            }
        }

        onMenuClicked: (index, choice) => {
            const server = WebDav.servers[index]
            if (!server) return
            if (choice === 0)
                root.openServer(server)
            else if (choice === 1)
                root.openForm(server)
            else if (choice === 2)
                root.deleteServer(server)
        }

        delegate: Rectangle {
            id: listServer
            height: 64
            width: serverView.width - 16
            radius: Style.labelRadius
            color: "#00000000"

            required property var modelData
            // 没填名称时用主机名占位，避免与地址列重复
            readonly property string title: {
                if (listServer.modelData.name && listServer.modelData.name !== listServer.modelData.url)
                    return listServer.modelData.name;
                return listServer.modelData.url.replace(/^https?:\/\//, "").replace(/\/$/, "");
            }

            Rectangle {
                anchors.fill: parent
                radius: Style.labelRadius
                color: Theme.hoverColor
                opacity: serverArea.hovered ? 1 : 0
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
                    text: "\uf0c2"
                    font.family: Fonts.icon
                    font.pixelSize: Style.texticon
                    color: Theme.fontColor
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }

            Text {
                x: 80
                z: 3
                width: parent.width / 2 - 108
                height: 64
                text: listServer.title
                color: Theme.fontColor
                font.bold: true
                elide: Text.ElideRight
                font.pixelSize: Style.textmain
                verticalAlignment: Text.AlignVCenter
            }
            Text {
                x: parent.width / 2 - 24
                z: 2
                width: parent.width / 2 - 120
                height: 60
                text: listServer.modelData.url
                color: Theme.textColor
                font.pixelSize: Style.textTip
                elide: Text.ElideMiddle
                verticalAlignment: Text.AlignVCenter
            }

            TapHandler {
                gesturePolicy: TapHandler.WithinBounds
                onTapped: root.openServer(listServer.modelData);
            }
            HoverHandler {
                id: serverArea
            }

            Row {
                anchors.right: parent.right
                anchors.rightMargin: 20
                spacing: 2
                z: 2
                y: 12
                height: 36
                SButton {
                    iconCharacter: "\uf09e"
                    width: 36
                    height: 36
                    radius: 18
                    buttonColor: "transparent"
                    tipText: "测试连接"
                    onClicked: WebDav.testServer(listServer.modelData.id)
                }
                SButton {
                    iconCharacter: "\uf005"
                    width: 36
                    height: 36
                    radius: 18
                    buttonColor: "transparent"
                    tipText: "编辑服务器"
                    onClicked: root.openForm(listServer.modelData)
                }
                SButton {
                    iconCharacter: "\uf08e"
                    width: 36
                    height: 36
                    radius: 18
                    buttonColor: "transparent"
                    hoverColor: Qt.rgba(1.0,0.5,0.5,0.8)
                    tipText: "删除服务器"
                    onClicked: root.deleteServer(listServer.modelData)
                }
            }
        }

        Text {
            anchors.centerIn: parent
            visible: WebDav.servers.length === 0
            text: "还没有 WebDAV 服务器，点右上角「新建服务器」接入网盘音乐目录"
            color: Theme.textColor
            font.pixelSize: Style.textmain
            opacity: 0.65
        }
    }

    // 目录浏览
    QLocalView {
        id: dirView
        anchors.fill: parent
        topMargin: 60
        clip: true
        visible: root.browsing
        reuseItems: false
        model: browser
        headerModel: ["标题","歌手","","菜单"]
        menuModel: ["立即播放","下一首播放","添加到播放列表"]

        onMenuClicked: (index, choice) => {
            const row = browser.at(index)
            if (!row.url || row.isDir) return
            WebDav.rememberSidecars(row.url, row.lyricsUrl, row.coverUrl)
            if (choice === 0) {
                Playback.playItem(row.title, row.url, row.artist || "", Playback.kSourceWebDav)
            } else if (choice === 1) {
                Playback.playNext(row.title, row.url, row.artist || "", Playback.kSourceWebDav)
                Options.warned("已设为下一首播放", 1)
            } else if (choice === 2) {
                const added = Playback.enqueue(row.title, row.url, row.artist || "", Playback.kSourceWebDav)
                Options.warned(added ? "已加入播放列表" : "已在播放列表中", added ? 1 : 0)
            }
        }

        delegate: Rectangle {
            id: listDir
            required property bool isDir
            required property string fileUrl
            required property string localCover
            required property string title
            required property string fileName
            required property string artist
            required property real fileSize
            required property int index
            height: 60
            width: dirView.width - 16
            radius: Style.labelRadius
            color: !listDir.isDir && Playback.player.source === listDir.fileUrl ? Theme.containColor : "transparent"
            Behavior on color { ColorAnimation { duration: 120 } }

            QPicture {
                y: 8
                x: 8
                z: 4
                width: 44
                height: 44
                visible: !listDir.isDir
                // 落地过就有同目录封面可用；没落地先用占位图（远端封面要带鉴权头，QML 加载不了）
                image: listDir.localCover
                radius: 10
            }

            Rectangle {
                y: 8
                x: 8
                z: 4
                width: 44
                height: 44
                visible: listDir.isDir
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

            Rectangle {
                anchors.fill: parent
                radius: Style.labelRadius
                color: Theme.hoverColor
                opacity: dirArea.hovered ? 1 : 0
                z: 1
                Behavior on opacity { NumberAnimation { duration: 80 } }
            }

            Text {
                height: 60
                x: 80
                z: 3
                width: parent.width / 2 - 108
                text: listDir.title || listDir.fileName
                color: Theme.fontColor
                font.bold: true
                font.pixelSize: Style.textmain
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
            }
            Text {
                x: parent.width / 2 - 24
                height: 60
                z: 2
                width: parent.width / 2 - 120
                text: listDir.isDir ? "文件夹"
                                  : (listDir.artist !== "" ? listDir.artist
                                                         : (listDir.fileSize > 0 ? (listDir.fileSize / 1048576).toFixed(1) + " MB" : ""))
                color: Theme.textColor
                font.pixelSize: Style.textTip
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
            }

            TapHandler {
                gesturePolicy: TapHandler.WithinBounds
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                onTapped: (a,button) => {
                    if (button === Qt.RightButton) {
                        dirView.menu.index = listDir.index;
                        dirView.menu.popup();
                    } else {
                        if (listDir.isDir)
                            browser.enter(listDir.index);
                        else
                            root.playRow(listDir.index);
                    }
                }
            }
            HoverHandler {
                id: dirArea
            }

            Row {
                anchors.right: parent.right
                anchors.rightMargin: 20
                spacing: 2
                z: 2
                y: 12
                height: 36
                SButton {
                    iconCharacter: "\uf095"
                    width: 36
                    height: 36
                    radius: 18
                    visible: !listDir.isDir
                    buttonColor: "transparent"
                    tipText: "加入播放列表"
                    onClicked: {
                        const row = browser.at(listDir.index)
                        if (!row.url) return
                        WebDav.rememberSidecars(row.url, row.lyricsUrl, row.coverUrl)
                        const added = Playback.enqueue(row.title, row.url, row.artist || "", Playback.kSourceWebDav)
                        Options.warned(added ? "已加入播放列表" : "已在播放列表中", added ? 1 : 0)
                    }
                }
            }
        }

        Text {
            anchors.centerIn: parent
            visible: !browser.busy && browser.count === 0
            text: browser.error !== "" ? browser.error : "该目录下没有音频"
            color: Theme.textColor
            font.pixelSize: Style.textmain
            opacity: 0.65
        }
    }

    // 服务器表单
    QOptionDialog {
        id: serverDialog
        title: root.editingId ? "编辑服务器" : "新建服务器"
        cancelText: "取消"
        confirmText: "保存"
        onConfirm: root.submitForm()
        property string nameText: ""
        property string urlText: ""
        property string userText: ""
        property string passText: ""

        options: Column {
            width: parent.width
            spacing: 10
            Component.onCompleted: {
                fieldName.text = serverDialog.nameText;
                fieldUrl.text = serverDialog.urlText;
                fieldUser.text = serverDialog.userText;
                fieldPass.text = serverDialog.passText;
            }

            Text {
                text: "名称（可留空）"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                opacity: 0.65
            }
            QTextField {
                id: fieldName
                width: parent.width
                height: 36
                leftPadding: 12
                font.pixelSize: Style.textmain
                verticalAlignment: Text.AlignVCenter
                onTextChanged: serverDialog.nameText = text;
            }

            Text {
                text: "服务器地址"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                opacity: 0.65
            }
            QTextField {
                id: fieldUrl
                width: parent.width
                height: 36
                leftPadding: 12
                font.pixelSize: Style.textmain
                verticalAlignment: Text.AlignVCenter
                placeholderText: "https://dav.example.com/"
                onTextChanged: serverDialog.urlText = text;
            }

            Text {
                text: "账号"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                opacity: 0.65
            }
            QTextField {
                id: fieldUser
                width: parent.width
                height: 36
                leftPadding: 12
                font.pixelSize: Style.textmain
                verticalAlignment: Text.AlignVCenter
                onTextChanged: serverDialog.userText = text;
            }

            Text {
                text: root.editingId ? "密码（留空表示不改）" : "密码"
                color: Theme.textColor
                font.pixelSize: Style.textmain
                opacity: 0.65
            }
            QTextField {
                id: fieldPass
                width: parent.width
                height: 36
                leftPadding: 12
                rightPadding: 44
                font.pixelSize: Style.textmain
                verticalAlignment: Text.AlignVCenter
                echoMode: TextInput.Password
                onTextChanged: serverDialog.passText = text;
                SButton {
                    width: 36
                    height: 36
                    radius: Style.labelRadius
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    buttonColor: "transparent"
                    iconCharacter: parent.echoMode === TextInput.Password ? "\uf001" : "\uf11f"
                    onClicked: {
                        if(parent.echoMode === TextInput.Password) {
                            parent.echoMode = TextInput.Normal;
                        } else {
                            parent.echoMode = TextInput.Password;
                        }
                    }
                }
            }
        }
    }
}
