// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
pragma Singleton
import QtQuick

QtObject {
    property Loader mvs: Loader {
        active: false
        visible: active
        source: "qrc:/QueMusic/layout/MvWindow.qml"
    }
    function openMv(): void {
        mvs.active = true;
    }
    function closeMv(): void {
        mvs.active = false;
    }
}
