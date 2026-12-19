// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
import QtQuick
import QtQuick.Templates
import QueMusic 1.0

Popup {
    id: dialog
    property Item blurSource: Options.mainLayout // 使用父内容作为模糊源
    property rect rectXy: Qt.rect(dialog.x, dialog.y, dialog.width, dialog.height)
    property alias title: titleText.text
    property alias options: content.sourceComponent
    property alias loadItem: content.item
    property alias header: titleText.children
    property string cancelText: ""
    property string cancelIcon: "\uf10f"
    property string confirmText: "完成"
    property bool isInput: false
    property color cardColor: Theme.primaryBlurColor
    // false 时 cancel 只发信号、不关闭：调用方把左下按钮当确认按钮用时
    // （例如网易云手机号登录，失败提示要留在弹窗里）
    property bool cancelCloses: true
    property int headerHeight: 20
    signal confirm()
    signal cancel()
    anchors.centerIn: parent
    parent: Overlay.overlay
    modal: true
    focus: true
    width: 480
    height: contentCol.implicitHeight + 40
    function goTop(): void {
        dialogContent.contentY = 0;
    }
    Overlay.modal: Rectangle {
        color: "#50000000"
    }

    Connections {
        target: Options
        enabled: dialog.visible
        function onExit(): void {
            dialog.close();
        }
    }

    background: QBlurCard {
        anchors.fill: parent
        blurSource: dialog.blurSource
        rectXy: dialog.rectXy
        shadowEffect: true
        borderRadius: Style.cubeRadius
        cardColor: dialog.cardColor
    }

    contentItem: Column {
        id: contentCol
        anchors.fill: parent
        anchors.margins: 20
        spacing: 20

        Text {
            id: titleText
            text: "Title"
            z: 2
            font.pixelSize: 20
            height: dialog.headerHeight
            font.bold: true
            color: Theme.fontColor
            wrapMode: Text.WordWrap
        }

        // 弹窗浮在 Overlay 上，页面根部（SettingsView/mainLayout）的失焦 handler
        // 收不到弹窗内的点击；点弹窗空白/标题/按钮都不抢焦点，输入框（服务器地
        // 址、WebDAV 表单、字体搜索等）焦点永不释放，这里挂一个补齐
        QTapClearFocus {}

        Flickable {
            id: dialogContent
            width: contentCol.width + 10
            height: dialog.visible ? (contentHeight > dialog.parent.height - 320 ? dialog.parent.height - 320 : contentHeight) : 0
            contentHeight: contentItem.childrenRect.height
            contentWidth: width - 10
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            synchronousDrag: true
            QScrollBar.vertical: QScrollBar {
                anchors.right: dialogContent.right
                anchors.top: dialogContent.top
                anchors.bottom: dialogContent.bottom
            }
            Loader {
                id: content
                width: dialogContent.contentWidth
                visible: dialog.visible
                active: visible
                //height: children.length > 0 ? children[0].height : 0
            }
        }

        Row {
            anchors.right: contentCol.right
            spacing: 10

            QButton {
                width: 120
                height: 36
                text: dialog.cancelText
                visible: dialog.cancelText !== ""
                iconCharacter: dialog.cancelIcon // X 图标
                radius: Style.labelRadius
                shadowEnabled: false
                buttonColor: Theme.secondaryColor
                borderColor: Theme.sideColor
                borderWidth: 1
                iconSize: Style.texticon - 2
                onClicked: { dialog.cancel(); if (dialog.cancelCloses) dialog.close() }
            }
            QButton {
                width: 108
                height: 36
                text: dialog.confirmText
                buttonColor: Theme.themeColor
                textColor: Theme.primaryColor
                iconColor: Theme.primaryColor
                shadowColor: Theme.themeShadowColor
                iconCharacter: "\uf0e7" // 勾图标
                radius: Style.labelRadius
                shadowEnabled: false
                onClicked: { dialog.confirm(); dialog.close() }
            }
        }
    }
    enter: Transition {
        NumberAnimation { property: "scale"; duration: 240; from: 1.1; to: 1.0; easing.type: Easing.OutCubic }
        NumberAnimation { property: "opacity"; duration: 160; from: 0; to: 1 }
    }
    exit: Transition {
        NumberAnimation { property: "scale"; duration: 160; to: 1.1 }
        NumberAnimation { property: "opacity"; duration: 120; to: 0 }
    }
}
