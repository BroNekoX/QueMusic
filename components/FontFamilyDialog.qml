// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// 字体家族选择对话框（继承 QOptionDialog）：可搜索的家族列表，每行用它自己的字体渲染。
// 用法：currentFamily 指定初始选中项，openFamily() 打开，onAccepted 里读 selectedFamily。
// 注意：QOptionDialog 的 blurSource 默认指向 main.qml 的 Options.mainLayout，跨文件使用需调用方显式设置。
pragma ComponentBehavior: Bound
import QtQuick

import QueMusic 1.0

QOptionDialog {
    id: root

    title: "选择字体"
    cancelText: "取消"
    confirmText: "确定"

    property string currentFamily: ""
    property string selectedFamily: ""

    signal accepted()

    // 空字符串表示跟随系统默认字体，放列表首位
    readonly property list<string> families: [""].concat(Qt.fontFamilies())

    function openFamily(family: string): void {
        open();
        selectedFamily = family === "" ? families[0] : family;
    }

    onConfirm: root.accepted()

    options: Column {
        width: parent.width
        spacing: 10
        Component.onCompleted: {
            fontSearch.clear();
            familyList.currentIndex = Math.max(0, fontSearch.filteredFamilies.indexOf(root.selectedFamily));
            familyList.positionViewAtIndex(familyList.currentIndex, ListView.Center);
        }

        QTextField {
            id: fontSearch
            width: parent.width
            height: 36
            leftPadding: 12
            font.pixelSize: Style.textmain
            verticalAlignment: Text.AlignVCenter
            placeholderText: "搜索字体"
            readonly property list<string> filteredFamilies: {
                const needle = fontSearch.text.trim().toLowerCase();
                return needle === "" ? root.families
                                     : root.families.filter(name => name.toLowerCase().includes(needle));
            }
        }

        ListView {
            id: familyList
            width: parent.width
            height: 300
            clip: true
            model: fontSearch.filteredFamilies
            property int scrollToY: familyList.contentY
            onDraggingChanged: familyList.scrollToY = familyList.contentY

            QScrollBar.vertical: QScrollBar {
                id: viewBar
                parent: familyList
                anchors.top: familyList.top
                anchors.right: familyList.right
                anchors.bottom: familyList.bottom
                onPressedChanged: {
                    familyList.scrollToY = familyList.contentY
                }
            }
            WheelHandler {
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                readonly property real wheelHeightCount: Theme.wheelStep
                onWheel: (event) => {
                    listViewAnime.running = false;
                    familyList.scrollToY = Math.max(0, Math.min( familyList.scrollToY - (event.angleDelta.y * wheelHeightCount), familyList.contentHeight - familyList.height));
                    viewBar.active = true;
                    event.accepted = true;
                    listViewAnime.running = true;
                }
            }
            NumberAnimation {
                id: listViewAnime
                target: familyList
                property: "contentY"
                duration: 240
                to: familyList.scrollToY
                easing.type: Easing.OutCubic
                onFinished: viewBar.active = false
            }

            delegate: Rectangle {
                id: familyDel
                required property int index
                required property string modelData

                width: familyList.width
                height: 40
                radius: Style.labelRadius
                color: root.selectedFamily === modelData
                       ? Theme.containColor
                       : (familyHover.containsMouse ? Theme.hoverColor : "transparent")

                Text {
                    anchors.left: parent.left
                    anchors.leftMargin: 12
                    anchors.right: parent.right
                    anchors.rightMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    text: familyDel.modelData === "" ? "系统默认" : familyDel.modelData
                    font.family: familyDel.modelData
                    font.pixelSize: Style.textmain
                    color: root.selectedFamily === familyDel.modelData
                           ? Theme.themeColor
                           : Theme.fontColor
                    elide: Text.ElideRight
                }

                MouseArea {
                    id: familyHover
                    anchors.fill: parent
                    hoverEnabled: true
                    onClicked: root.selectedFamily = familyDel.modelData
                }
            }
        }
    }
}
