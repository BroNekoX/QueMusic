// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
import QtQuick
import QueMusic 1.0

Item {
    id: root
    width: 36
    height: 36
    property bool loader: false
    visible: false
    function loadAction(): void {
        root.visible = true;
        loadAnime.running = true;
    }
    function finish(): void {
        loadAnime.running = false;
        finishAnime.running = true;
    }
    Connections {
        target: MusicApi
        function onFinished(): void {
            root.finish()
        }
        function onLoaded(): void {
            root.loadAction()
        }
    }

    ParallelAnimation {
        id: loadAnime
        NumberAnimation {
            target: loadImage
            property: "scale"
            from: 0.5
            to: 1.0
            duration: 240
            easing.type: Easing.OutExpo
        }
        NumberAnimation {
            target: loadImage
            property: "opacity"
            from: 0.0
            to: 1.0
            duration: 240
            easing.type: Easing.OutExpo
        }
    }

    ParallelAnimation {
        id: finishAnime
        NumberAnimation {
            target: loadImage
            property: "scale"
            to: 0.5
            duration: 240
        }
        NumberAnimation {
            target: loadImage
            property: "opacity"
            to: 0.0
            duration: 240
        }
        onFinished: root.visible = false
    }
    AnimatedImage {
        id: loadImage
        x: 6
        y: 6
        width: root.width - 12
        height: root.height - 12
        source: Options.darkis ? "qrc:/QueMusic/resources/loader-light.gif" : "qrc:/QueMusic/resources/loader-dark.gif"
        playing: root.visible
    }
}