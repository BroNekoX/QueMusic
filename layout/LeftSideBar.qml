// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
pragma ComponentBehavior: Bound
import QtQuick
import QueMusic 1.0

// 左侧边栏
Rectangle {
    z: 1
    id: sidebar
    width: Options.barWidth
    property alias sidebarBottom: sidebarBottomSlot
    property color choiceColor: Theme.hoverColor
    property color choiceTextColor: Theme.fontColor
    property int choiceIndex: 0
    property real labelOpacity: Options.isSmall ? 0 : 1
    Behavior on labelOpacity { NumberAnimation { duration: 120; easing.type: Easing.OutCubic } }
    required property Item mainCont
    color: Theme.secondaryColor

    Connections {
        target: Options
        function onChangeTheme(): void {
            if(Style.sidebarStyle === 0) {
                sidebar.choiceColor = Theme.hoverColor;
                sidebar.choiceTextColor = Theme.fontColor;
                choicebar.x = 18;
                choicebar.radius = 2;
            } else if(Style.sidebarStyle === 1) {
                sidebar.choiceColor = Theme.themeColor;
                sidebar.choiceTextColor = Theme.primaryColor;
                choicebar.x = 0;
                choicebar.radius = 0;
            }
        }
        function onExit(): void {
            if(sidebar.mainCont.pageIndex === 6 && Options.exitIndex <= 1 ) {
                sidebar.mainCont.contentIndexed(sidebar.choiceIndex)
                MusicApi.searchSongsResults.clear()
            }
        }
    }

    function indexed(choice: int): void {
        choicebar.willBarY = choice > 1 ? 44 * choice + 110 : 44 * choice + 80;
        sidebar.choiceIndex = choice;
        if(choice > choicebar.indexOld) {
            downBar.stop();
            upBar.stop();
            downBar.running = true;
        } else if(choice < choicebar.indexOld) {
            upBar.stop();
            downBar.stop();
            upBar.running = true;
        } else {
            Options.exit();
        }
        choicebar.indexOld = choice;
        switch(choice) {
        case 0:
            break;
        case 1:
            if(MusicApi.recommendSongs.count === 0) MusicApi.getRecommendSongs(1,24);
            break;
        }
    }

    // 选择动画条
    Rectangle {
        id: choicebar
        x: 18
        width: 4
        height: barBottom - y//22
        radius: 2
        topRightRadius: 2
        bottomRightRadius: 2
        color: Theme.themeColor
        y: 80
        property int barBottom: 102
        property int willBarY: 80
        property int indexOld: 0

        ParallelAnimation {
            id: downBar
            NumberAnimation {
                property: "barBottom"
                target: choicebar
                to: choicebar.willBarY + 22
                easing.type: Easing.Bezier
                easing.bezierCurve: [ 0.50, 0.00, 0.00, 1.00, 1, 1 ]
                duration: 280
            }
            NumberAnimation {
                property: "y"
                target: choicebar
                to: choicebar.willBarY
                easing.type: Easing.Bezier
                easing.bezierCurve: [ 1.00, 0.00, 0.50, 1.00, 1, 1 ]
                duration: 280
            }
        }
        ParallelAnimation {
            id: upBar
            NumberAnimation {
                property: "barBottom"
                target: choicebar
                to: choicebar.willBarY + 22
                easing.type: Easing.Bezier
                easing.bezierCurve: [ 1.00, 0.00, 0.50, 1.00, 1, 1 ]
                duration: 280
            }
            NumberAnimation {
                property: "y"
                target: choicebar
                to: choicebar.willBarY
                easing.type: Easing.Bezier
                easing.bezierCurve: [ 0.50, 0.00, 0.00, 1.00, 1, 1 ]
                duration: 280
            }
        }
    }

    Item {
        x: 10
        y: 10
        width: 180
        height: 40
        visible: !Options.isMacOS
        Image {
            y: 8
            x: 15
            width: 24
            height: 24
            source: "qrc:/QueMusic/resources/icon.png"
            sourceSize: Qt.size(48, 48)
        }
        Text {
            id: appText
            y: 9
            x: 51
            height: 20
            text: "QueMusic"
            font.family: Fonts.text
            font.pixelSize: 17
            font.bold: true
            verticalAlignment: Text.AlignVCenter
            color: Theme.fontColor
            opacity: sidebar.labelOpacity
            visible: opacity !== 0
        }
        Rectangle {
            x: 140
            y: 10
            width: 40
            height: 20
            color: Theme.themeColor
            radius: 6
            opacity: sidebar.labelOpacity
            visible: opacity !== 0
            Text {
                anchors.centerIn: parent
                text: "Beta"
                font.family: Fonts.text
                font.pixelSize: 13
                font.weight: Font.DemiBold
                color: Theme.fullColor
            }
        }
    }

    //分隔条
    Rectangle {
        x: 20
        width: 34 + sidebar.labelOpacity * 136//Options.isSmall ? 34 : 170
        height: 1
        color: Theme.sideColor
        y: 173
    }

    // 左侧导航栏
    ListModel {
        id: navModel
        ListElement { display: "推荐"; iconChar: "\uf0bf" }
        ListElement { display: "分类"; iconChar: "\uf044" }
        ListElement { display: "收藏"; iconChar: "\uf0c1" }
        ListElement { display: "本地"; iconChar: "\uf0f5" }
        ListElement { display: "下载"; iconChar: "\uf00f" }
        ListElement { display: "账户"; iconChar: "\uf055" }
    }

    Repeater {
        model: navModel

        delegate: Rectangle {
            id: navDelegate
            required property int index
            required property var model
            x: 15
            width: sidebar.width - 30//sidebar.isSmall ? 44 : 180
            height: 42
            radius: Style.labelRadius
            Component.onCompleted: {
                if(index > 1) {
                    y = 100 + index * 44
                } else {
                    y = 70 + index * 44
                }
            }
            color: isSelected ? sidebar.choiceColor : "transparent"

            readonly property bool isSelected: sidebar.choiceIndex === index

            scale: tapArea.pressed ? 0.96 : 1.0
            Behavior on color { ColorAnimation { duration: 120; easing.type: Easing.OutCubic } }
            Behavior on scale { NumberAnimation { duration: 80; easing.type: Easing.OutCubic } }
            //Behavior on width { NumberAnimation { duration: 240; easing.type: Easing.OutExpo } }


            // Hover Background (fades in/out)
            Rectangle {
                anchors.fill: parent
                radius: Style.labelRadius
                color: Theme.hoverColor
                opacity: hoverArea.hovered ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: 80 } }
            }

            Text {
                x: 1 + sidebar.labelOpacity * 5
                y: 0
                z: 1
                width: 42
                height: 42
                text: navDelegate.model.iconChar
                font.family: Fonts.icon
                font.pixelSize: Style.texticon
                color: navDelegate.isSelected ? sidebar.choiceTextColor : Theme.textColor
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }

            Text {
                x: 52
                y: 0
                z: 2
                width: 140
                height: 42
                text: navDelegate.model.display
                opacity: sidebar.labelOpacity
                visible: opacity !== 0
                color: navDelegate.isSelected ? sidebar.choiceTextColor : Theme.textColor
                font.bold: navDelegate.isSelected
                font.pixelSize: Style.textmain
                verticalAlignment: Text.AlignVCenter
            }

            TapHandler {
                id: tapArea
                onTapped: {
                    sidebar.indexed(navDelegate.index);
                    sidebar.mainCont.contentIndexed(navDelegate.index);
                    sidebar.forceActiveFocus();
                }
            }
            HoverHandler {
                id: hoverArea
            }
        }
    }

    // 插件容器：侧边栏底部
    Column {
        id: sidebarBottomSlot
        x: 15
        width: 180
        spacing: 4
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
    }
}
