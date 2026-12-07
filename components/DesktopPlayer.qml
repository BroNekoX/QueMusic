// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Templates
import QueMusic 1.0

Popup {
    id: desktopPlayer
    parent: Overlay.overlay
    padding: 0
    margins: -1
    width: 360
    height: parent.height - 180
    x: parent.width - 380
    y: 80

    background: QBlurCard {
        anchors.fill: parent
        borderRadius: Style.cubeRadius
        clip: false
        blurSource: Options.mainLayout
        shadowEffect: true
        rectXy: Qt.rect(desktopPlayer.x, desktopPlayer.y, 360, desktopPlayer.height)
    }
    contentItem: Item {
        anchors.fill: parent
        Text {
            y: 12
            x: 18
            height: 36
            text: "桌面部件"
            font.bold: true
            font.pixelSize: Style.textH2
            verticalAlignment: Text.AlignVCenter
            color: Theme.fontColor
        }
        SButton {
            iconCharacter: "\uf025"
            x: parent.width - 50
            y: 12
            width: 36
            height: 36
            radius: 36
            iconSize: Style.texticon + 2
            buttonColor: "transparent"
            onClicked: {
                desktopPlayer.close()
            }
        }
        Column {
            id: desktopSet
            x: 18
            y: 60
            z: 2
            width: parent.width - 36
            height: parent.height - 60
            spacing: 16

            SettingItem {
                label: "小窗播放器"
                controlWidth: 120
                width: parent.width
                QSwitch {
                    text: Config.desktopMiniPlayerOn ? "已开启" : "已关闭"
                    height: 36; width: 120
                    anchors.right: parent.right
                    switchTrue: Config.desktopMiniPlayerOn
                    onToggled: Config.desktopMiniPlayerOn = !Config.desktopMiniPlayerOn
                }
            }

            SettingItem {
                label: "桌面歌词"
                controlWidth: 120
                width: parent.width
                QSwitch {
                    text: Config.desktopLyricsOn ? "已开启" : "已关闭"
                    height: 36; width: 120
                    anchors.right: parent.right
                    switchTrue: Config.desktopLyricsOn
                    onToggled: Config.desktopLyricsOn = !Config.desktopLyricsOn
                }
            }

            Rectangle {
                width: parent.width
                height: 1
                color: Theme.sideColor
                opacity: 0.6
            }

            SettingItem {
                label: App.mediaControlsName.length > 0
                       ? App.mediaControlsName + " 系统媒体控制"
                       : "系统媒体控制"
                controlWidth: 120
                width: parent.width
                QSwitch {
                    text: !App.mediaControlsEnabled
                          ? "已关闭"
                          : (App.mediaControlsAvailable ? "工作中" : "初始化中")
                    height: 36; width: 120
                    anchors.right: parent.right
                    switchTrue: App.mediaControlsEnabled
                    onToggled: App.mediaControlsEnabled = !App.mediaControlsEnabled
                }
            }
        }
    }

    enter: Transition {
        NumberAnimation { property: "x"; duration: 450; from: desktopPlayer.parent.width; to: desktopPlayer.parent.width - 380; easing.type: Easing.OutExpo }
    }
    exit: Transition {
        NumberAnimation { property: "x"; duration: 240; to: desktopPlayer.parent.width; easing.type: Easing.OutCubic }
    }
}
