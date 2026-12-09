// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//

pragma ComponentBehavior: Bound
import QtQuick

import QueMusic 1.0

QScrollView {
    id: page
    property int standWidth: 0
    property int containWidth: 0
    property int containX: 0
    property color cardColor: Options.cardColor
    property string recordingAction: ""
    property bool isRecording: false
    property bool oldShortCutState: false

    y: 60
    width: parent ? parent.width : 0
    height: parent ? parent.height - 60 : 0
    visible: false
    // 页面在录制中被销毁的兜底：恢复系统菜单属性 + 卸载原生过滤器（幂等）
    Component.onDestruction: {
        if (Options.windowAgent)
            Options.windowAgent.setWindowAttribute("no-system-menu", false)
        KeyCapture.endCapture()
    }

    // 录制目标："app" 应用内快捷键 / "os" 系统全局快捷键；录制期间两种总开关都暂时关闭
    property string recordingLevel: "app"
    property bool oldOsHotkeyState: false

    // —— 系统全局快捷键 ——
    // 动作行定义（desc 文案在 QML；id/默认键位以 C++ GlobalShortcutManager::actions() 为单一事实源）
    readonly property var osDefs: Config.osHotkeyActions()
    // Config.osHotkeys JSON → JS 对象（展示/写入都基于它与缺省值合并，回退逻辑与宿主一致）
    readonly property var osBindingMap: parseOsBindings(Config.osHotkeys)
    // 宿主注册状态 {"backend": 后端名, "actions": {动作id: registered/failed/off/unset/unsupported}}
    readonly property var osStatusMap: (Config.osHotkeyStatus && Config.osHotkeyStatus.actions)
                                       ? Config.osHotkeyStatus.actions : ({})
    readonly property string osBackendName: (Config.osHotkeyStatus && Config.osHotkeyStatus.backend)
                                            ? Config.osHotkeyStatus.backend : ""

    function parseOsBindings(json: string): var {
        try {
            const obj = JSON.parse(json)
            return obj && typeof obj === "object" ? obj : {}
        } catch (e) {
            return {}
        }
    }

    function osDefaultKey(name: string): string {
        for (let i = 0; i < osDefs.length; ++i) {
            if (osDefs[i].id === name)
                return osDefs[i].defaultKey
        }
        return ""
    }

    // 缺省条目回退动作表默认键位且启用——与宿主 GlobalShortcutManager 的回退逻辑保持一致
    function osBinding(name: string): var {
        const entry = osBindingMap[name]
        return {
            key: entry && typeof entry.key === "string" ? entry.key : osDefaultKey(name),
            enabled: entry && typeof entry.enabled === "boolean" ? entry.enabled : true
        }
    }

    function writeOsBinding(name: string, patch: var): void {
        const map = {}
        for (const k in osBindingMap)
            map[k] = osBindingMap[k]
        const merged = { key: osDefaultKey(name), enabled: true }
        const entry = osBindingMap[name]
        if (entry && typeof entry === "object")
            Object.assign(merged, entry)
        Object.assign(merged, patch)
        map[name] = merged
        Config.osHotkeys = JSON.stringify(map)
    }

    // 动作中文名：应用内与全局两个模型里查找
    function actionDesc(action: string): string {
        for (let i = 0; i < actionDefs.count; ++i) {
            if (actionDefs.get(i).name === action)
                return actionDefs.get(i).desc
        }
        for (let i = 0; i < osActionDefs.count; ++i) {
            if (osActionDefs.get(i).name === action)
                return osActionDefs.get(i).desc
        }
        return action
    }

    // OS 级校验：必须带 Ctrl/Alt 修饰（裸键会劫持系统内所有正常输入）；裸 F 键允许
    function isOsSequenceValid(sequence: string): bool {
        if (!sequence) return false
        const parts = sequence.split("+")
        const mods = parts.slice(0, -1)
        if (mods.indexOf("Ctrl") >= 0 || mods.indexOf("Alt") >= 0 || mods.indexOf("Meta") >= 0)
            return true
        return /^F\d+$/.test(parts[parts.length - 1])
    }

    // 与其他全局动作的键位冲突检查：全局键在系统内拦截按键，跨动作重复会让应用内同键位失效，必须拒绝
    function osConflict(sequence: string, selfName: string): string {
        for (let i = 0; i < osActionDefs.count; ++i) {
            const def = osActionDefs.get(i)
            if (def.name !== selfName && osBinding(def.name).key === sequence)
                return def.desc
        }
        return ""
    }

    // 根据 action 名拼出 Config 里的"该功能是否全局生效"属性名
    function globalPropertyName(actionName: string): string {
        return "globalShortcut" + actionName.charAt(0).toUpperCase() + actionName.slice(1)
    }

    // 按键转字符串（辅助函数）
    function keyToString(key: int): string {
        if (key >= Qt.Key_F1 && key <= Qt.Key_F35)
            return "F" + (key - Qt.Key_F1 + 1)
        switch (key) {
            case Qt.Key_Escape: return "Esc"
            case Qt.Key_Return: return "Enter"
            case Qt.Key_Backspace: return "Backspace"
            case Qt.Key_Tab: return "Tab"
            case Qt.Key_Space: return "Space"
            case Qt.Key_Left: return "Left"
            case Qt.Key_Right: return "Right"
            case Qt.Key_Up: return "Up"
            case Qt.Key_Down: return "Down"
            case Qt.Key_Insert: return "Insert"
            case Qt.Key_Delete: return "Delete"
            case Qt.Key_Home: return "Home"
            case Qt.Key_End: return "End"
            case Qt.Key_PageUp: return "PageUp"
            case Qt.Key_PageDown: return "PageDown"
            default:
                if (key >= Qt.Key_A && key <= Qt.Key_Z)
                    return String.fromCharCode(key)
                else if (key >= Qt.Key_0 && key <= Qt.Key_9)
                    return String.fromCharCode(key)
                else
                    return "" // 不支持的键
        }
    }

    // 序列格式化单一事实源（修饰键固定 Ctrl→Alt→Shift 顺序，键名经 keyToString）：
    // QML 路径（keyEventToSequence）与 Windows 原生兜底路径（KeyCapture.captured）共用
    function modifiersAndKeyToSequence(modifiers: int, key: int): string {
        const mods = []
        if (modifiers & Qt.ControlModifier) mods.push("Ctrl")
        if (modifiers & Qt.AltModifier) mods.push("Alt")
        if (modifiers & Qt.ShiftModifier) mods.push("Shift")
        // 忽略单独的修饰键
        if (key === Qt.Key_Control || key === Qt.Key_Alt || key === Qt.Key_Shift || key === Qt.Key_Meta)
            return ""
        const keyName = keyToString(key)
        if (!keyName) return ""
        let seq = mods.join("+")
        if (seq && keyName) seq += "+"
        seq += keyName
        return seq
    }

    function keyEventToSequence(event: var): string {
        return modifiersAndKeyToSequence(event.modifiers, event.key)
    }

    // 开始录制（osLevel=false 应用内键位；true 系统全局键位）
    function startRecording(action: string, osLevel: bool): void {
        if (isRecording) return
        recordingAction = action
        recordingLevel = osLevel ? "os" : "app"
        isRecording = true
        oldShortCutState = Config.openShortCut
        oldOsHotkeyState = Config.openOsHotkey
        Config.openShortCut = false       // 录制期间屏蔽应用内快捷键（兼容旧逻辑）
        Config.openOsHotkey = false       // 同时注销系统全局注册，防止录制键触发动作
        Options.recordingShortCut = true   // 录制期间屏蔽所有全局快捷键
        keyCapture.forceActiveFocus()
        keyCapture.focus = true;
        // OS 级录制的双层防线（实测：单靠 no-system-menu 属性挡不住原生 WM_SYSCHAR 菜单，
        // 且 Alt+Space 键事件流经 Qt 时到不了 QML，必须原生层采集）：
        // ① no-system-menu 关掉 QWK 自己的整套菜单触发帧（含 Ctrl+Alt+Space、先 Space 后
        //    Alt 的顺序、WM_KEYDOWN 变体——这些是过滤器覆盖不到的缝隙）
        // ② KeyCapture 原生过滤器吞掉 Space keydown（掐死 WM_SYSCHAR 产生源，原生菜单无从
        //    出现），并经 captured 信号把键位直喂录制器；应用级不启用（死绑定，见上）
        if (osLevel && Options.windowAgent)
            Options.windowAgent.setWindowAttribute("no-system-menu", true)
        if (osLevel)
            KeyCapture.beginCapture()
        Options.warned("按下新的快捷键... (按 Esc 取消)", 0)
    }

    // 停止录制（完成或取消）
    function stopRecording(success: bool, sequence: string): void {
        const osLevel = recordingLevel === "os"
        const action = recordingAction
        isRecording = false
        Config.openShortCut = oldShortCutState
        Config.openOsHotkey = oldOsHotkeyState
        Options.recordingShortCut = false
        recordingAction = ""
        recordingLevel = "app"
        keyCapture.focus = false
        if (Options.windowAgent)
            Options.windowAgent.setWindowAttribute("no-system-menu", false)   // 幂等恢复
        KeyCapture.endCapture()   // 幂等：仅 OS 级录制期间真正安装过原生过滤器
        if (!success || !sequence) {
            Options.warned("已取消录制", 1)
            return
        }
        if (osLevel) {
            if (!isOsSequenceValid(sequence)) {
                Options.warned("全局快捷键需带 Ctrl/Alt 修饰键（裸 F 键除外）", 0)
                return
            }
            const conflict = osConflict(sequence, action)
            if (conflict) {
                Options.warned("与「" + conflict + "」的全局快捷键冲突，请换一个组合键", 0)
                return
            }
            writeOsBinding(action, { key: sequence })
            Options.warned("已设置全局快捷键: " + sequence, 1)
        } else {
            ShortCut[action] = sequence
            Options.warned("已设置快捷键: " + sequence, 1)
        }
    }

    // 动作定义（名称、显示描述、默认键位）
    ListModel {
        id: actionDefs
        ListElement { name: "play"; desc: "播放/暂停"; defau: "Space" }
        ListElement { name: "back"; desc: "上一首"; defau: "Left" }
        ListElement { name: "forward"; desc: "下一首"; defau: "Right" }
        ListElement { name: "playList"; desc: "打开/关闭播放列表"; defau: "Alt" }
        ListElement { name: "musicControl"; desc: "音乐控制面板"; defau: "Up" }
        ListElement { name: "volumeUp"; desc: "音量增大"; defau: "Ctrl+Up" }
        ListElement { name: "volumeDown"; desc: "音量减小"; defau: "Ctrl+Down" }
        ListElement { name: "seekBack"; desc: "快退"; defau: "Ctrl+Left" }
        ListElement { name: "seekForward"; desc: "快进"; defau: "Ctrl+Right" }
        ListElement { name: "mute"; desc: "静音切换"; defau: "Ctrl+M" }
        ListElement { name: "abLoop"; desc: "A-B 片段循环"; defau: "Ctrl+B" }
        ListElement { name: "favorite"; desc: "收藏当前曲目"; defau: "Ctrl+D" }
        ListElement { name: "playerOptions"; desc: "播放器选项"; defau: "Ctrl+T" }
    }

    // 系统全局快捷键动作（播放类 + 主窗口显隐；播放列表/音乐控制面板/播放器选项是
    // 窗口 UI 动作，仍仅应用内。默认键位取自 Config.osHotkeyActions()，不在此重复）
    ListModel {
        id: osActionDefs
        ListElement { name: "play"; desc: "播放/暂停" }
        ListElement { name: "back"; desc: "上一首" }
        ListElement { name: "forward"; desc: "下一首" }
        ListElement { name: "volumeUp"; desc: "音量增大" }
        ListElement { name: "volumeDown"; desc: "音量减小" }
        ListElement { name: "seekBack"; desc: "快退" }
        ListElement { name: "seekForward"; desc: "快进" }
        ListElement { name: "mute"; desc: "静音切换" }
        ListElement { name: "abLoop"; desc: "A-B 片段循环" }
        ListElement { name: "favorite"; desc: "收藏当前曲目" }
        ListElement { name: "mainWindow"; desc: "主窗口显隐" }
    }

    // 内容
    Column {
        id: shortcutContent
        spacing: 16
        padding: 24
        width: page.containWidth
        x: page.containX

        Text {
            height: 40
            color: Theme.fontColor
            verticalAlignment: Text.AlignVCenter
            text: "快捷键"
            font.pixelSize: Style.pageTitle
            font.weight: Font.DemiBold
        }

        // 全局开关
        QHead { text: "应用快捷键" }

        Rectangle {
            width: page.standWidth
            color: page.cardColor
            radius: Style.cubeRadius
            Column {
                width: parent.width
                padding: 0
                Component.onCompleted: parent.height = height

                SettingItemCard {
                    label: "启用应用快捷键"
                    tip: "开启后在本应用程序用快捷键控制播放"
                    QSwitch {
                        letRight: true
                        switchTrue: Config.openShortCut
                        onToggled: Config.openShortCut = !Config.openShortCut
                    }
                    bottomLine: false
                }
            }
        }

        // Windows 原生采集兜底：OS 级录制期间 Alt(+修饰)+Space 被 QWK 转成系统菜单、QML 收
        // 不到按键，由 RecordingKeyCapture 在原生层吞掉并上报（见 cpp/platform/RecordingKeyCapture）
        Connections {
            target: KeyCapture
            function onCaptured(modifiers: int, key: int): void {
                if (!page.isRecording || page.recordingLevel !== "os")
                    return
                const seq = page.modifiersAndKeyToSequence(modifiers, key)
                if (!seq)
                    return
                page.stopRecording(true, seq)
                Options.warned("设置已保存", 1)
            }
        }

        // 按键捕获器（录制横幅：固定悬浮在页面视口顶部，不随列表滚动、不顶开下方内容）
        Rectangle {
            id: keyCapture
            // Flickable 的直接子项会被放进 contentItem 随内容滚动；录制横幅要固定在视口顶部
            // （类似网页 fixed），创建后把父项改挂到 Flickable 本体并抬高 z 盖在内容上
            Component.onCompleted: parent = page
            z: 20
            width: page.standWidth
            height: 60
            x: (parent.width - width) / 2
            // 落点避开窗口顶部的 toast（QWarn 落在窗口 y≈70–106）：页面从窗口 y=60 起，
            // 页内 64 → 窗口 y≈124，与 toast 底部留出间距
            y: page.isRecording ? 64 : -80   // 非录制时收起到视口外，录制时从顶部滑入
            color: Theme.fontColor
            border.width: 1
            border.color: Theme.sideColor
            radius: 16
            focus: false
            visible: true          // 必须可见才能获得焦点
            opacity: page.isRecording ? 1 : 0 // 透明，不干扰界面
            enabled: page.isRecording   // 仅在录制时启用
            Behavior on opacity { NumberAnimation { duration: 120 } }
            Behavior on y { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
            Keys.onPressed: (event) => {
                if (!page.isRecording) return;
                // 按 Esc 取消
                if (event.key === Qt.Key_Escape) {
                    page.stopRecording(false)
                    event.accepted = true
                    Options.warned("已取消", 0)
                    return
                }
                const seq = page.keyEventToSequence(event)
                if (seq) {
                    page.stopRecording(true, seq)
                    Options.warned("设置已保存", 1)
                    event.accepted = true
                }
                // 如果是无效键（如单独的修饰键），不处理，等待有效组合
            }
            Row {
                anchors.centerIn: parent
                spacing: 8
                QButton {
                    width: 100
                    height: 34
                    text: "取消[Esc]"
                    buttonColor: Theme.primaryColor
                    borderWidth: 1
                    onClicked: {
                        page.stopRecording(false);
                        Options.warned("已取消", 0);
                    }
                }
                Text {
                    id: keyCaptureText
                    anchors.verticalCenter: parent.verticalCenter
                    font.pixelSize: Style.textmain
                    color: Theme.secondaryColor
                    text: "正在键位录制状态，请输入一个键来设置「" + page.actionDesc(page.recordingAction)
                          + "」的" + (page.recordingLevel === "os"
                                      ? "系统全局快捷键（需带 Ctrl/Alt 修饰键）" : "快捷键")
                }
            }
        }

        // 快捷键列表
        QHead { text: "快捷键列表" }
        Rectangle {
            width: page.standWidth
            color: page.cardColor
            radius: Style.cubeRadius
            height: shortCutColumn.height // 自适应高度

            Column {
                id: shortCutColumn
                width: parent.width
                padding: 0
                property bool displayDefau: width > 720
                Repeater {
                    model: actionDefs
                    delegate: Rectangle {
                        id: shortCutDel
                        width: shortCutColumn.width
                        height: 56
                        color: "transparent"
                        radius: Style.labelRadius
                        required property var model
                        Row {
                            spacing: 12
                            anchors.verticalCenter: parent.verticalCenter
                            x: 16

                            Text {
                                text: shortCutDel.model.desc
                                width: 150
                                font.pixelSize: Style.textmain
                                color: Theme.fontColor
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                            }

                            Text {
                                text: ShortCut[shortCutDel.model.name] || shortCutDel.model.defau
                                width: 120
                                font.pixelSize: Style.textmain
                                color: Theme.fontColor
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                            }

                            Text {
                                text: "默认: " + shortCutDel.model.defau
                                width: 120
                                visible: shortCutColumn.displayDefau
                                font.pixelSize: Style.textmain
                                color: Qt.rgba(Theme.fontColor.r, Theme.fontColor.g, Theme.fontColor.b, 0.6)
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                            }
                        }
                        QSwitch {
                            x: parent.width - 336
                            y: 10
                            width: 96
                            height: 36
                            switchTrue: ShortCut[page.globalPropertyName(shortCutDel.model.name)]
                            onToggled: {
                                const prop = page.globalPropertyName(shortCutDel.model.name);
                                ShortCut[prop] = !ShortCut[prop];
                            }
                        }

                        QButton {
                            x: parent.width - 224
                            y: 10
                            width: 96
                            height: 36
                            text: "设置"
                            shadowEnabled: false
                            radius: Style.labelRadius
                            borderWidth: 2
                            buttonColor: "transparent"
                            onClicked: page.startRecording(shortCutDel.model.name, false)
                        }

                        QButton {
                            x: parent.width - 112
                            y: 10
                            width: 96
                            height: 36
                            text: "重置"
                            shadowEnabled: false
                            radius: Style.labelRadius
                            borderWidth: 2
                            buttonColor: "transparent"
                            onClicked: {
                                ShortCut[shortCutDel.model.name] = shortCutDel.model.defau
                                Options.warned("已恢复默认快捷键", 1)
                            }
                        }
                    }
                }
            }
        }

        // —— 系统全局快捷键（其他应用聚焦 / 仅托盘播放时也能控制）——
        QHead { text: "系统全局快捷键" }

        Rectangle {
            width: page.standWidth
            color: page.cardColor
            radius: Style.cubeRadius
            Column {
                width: parent.width
                padding: 0
                Component.onCompleted: parent.height = height

                SettingItemCard {
                    label: "启用全局快捷键"
                    tip: "开启后无论本应用是否聚焦（甚至最小化到托盘），都能用快捷键控制播放；键位需带 Ctrl/Alt 等修饰键"
                    QSwitch {
                        letRight: true
                        switchTrue: Config.openOsHotkey
                        onToggled: Config.openOsHotkey = !Config.openOsHotkey
                    }
                    bottomLine: false
                }
            }
        }

        // 当前环境不支持时说明原因（Wayland / 无 X11；系统媒体键不受影响）
        Text {
            width: page.standWidth
            visible: page.osBackendName === ""
            text: "当前环境不支持系统全局快捷键（Wayland 会话请在 X11 下使用）；系统媒体键不受影响。"
            color: Theme.textColor
            font.pixelSize: 12
            wrapMode: Text.Wrap
        }

        Rectangle {
            width: page.standWidth
            color: page.cardColor
            radius: Style.cubeRadius
            height: osColumn.height // 自适应高度

            Column {
                id: osColumn
                width: parent.width
                padding: 0
                property bool displayDefau: width > 720
                Repeater {
                    model: osActionDefs
                    delegate: Rectangle {
                        id: osDel
                        width: osColumn.width
                        height: 56
                        color: "transparent"
                        radius: Style.labelRadius
                        required property var model
                        // 注册状态由宿主同步回来："failed" 表示 OS 注册被拒（键被其他程序占用）
                        readonly property string status: page.osStatusMap[model.name] || ""

                        Row {
                            spacing: 12
                            anchors.verticalCenter: parent.verticalCenter
                            x: 16

                            Text {
                                text: osDel.model.desc
                                width: 150
                                font.pixelSize: Style.textmain
                                color: Theme.fontColor
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                            }

                            Text {
                                text: page.osBinding(osDel.model.name).key || "未设置"
                                width: 110
                                font.pixelSize: Style.textmain
                                color: Theme.fontColor
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                            }

                            Text {
                                text: "默认: " + page.osDefaultKey(osDel.model.name)
                                width: 110
                                visible: osColumn.displayDefau && page.osDefaultKey(osDel.model.name) !== ""
                                font.pixelSize: Style.textmain
                                color: Qt.rgba(Theme.fontColor.r, Theme.fontColor.g, Theme.fontColor.b, 0.6)
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                            }

                            Text {
                                text: "注册失败，可能被其他程序占用"
                                width: 190
                                visible: osDel.status === "failed"
                                font.pixelSize: 12
                                color: "#e5484d"
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                            }
                        }
                        QSwitch {
                            x: parent.width - 336
                            y: 10
                            width: 96
                            height: 36
                            switchTrue: page.osBinding(osDel.model.name).enabled
                            onToggled: page.writeOsBinding(osDel.model.name,
                                                           { enabled: !page.osBinding(osDel.model.name).enabled })
                        }

                        QButton {
                            x: parent.width - 224
                            y: 10
                            width: 96
                            height: 36
                            text: "设置"
                            shadowEnabled: false
                            radius: Style.labelRadius
                            borderWidth: 2
                            buttonColor: "transparent"
                            onClicked: page.startRecording(osDel.model.name, true)
                        }

                        QButton {
                            x: parent.width - 112
                            y: 10
                            width: 96
                            height: 36
                            text: "重置"
                            shadowEnabled: false
                            radius: Style.labelRadius
                            borderWidth: 2
                            buttonColor: "transparent"
                            onClicked: {
                                page.writeOsBinding(osDel.model.name,
                                                    { key: page.osDefaultKey(osDel.model.name) })
                                Options.warned("已恢复默认全局快捷键", 1)
                            }
                        }
                    }
                }
            }
        }

        // 底部提示
        Text {
            width: page.standWidth
            text: "提示：点击「设置」后按下新的组合键（如 Ctrl+Shift+A），按 Esc 取消。"
            color: Theme.textColor
            font.pixelSize: 12
            wrapMode: Text.Wrap
        }

        Text {
            width: page.standWidth
            text: "全局快捷键在系统内拦截按键：重复键位会与其他软件冲突，设置时按应用内快捷键相同也不会重复触发（聚焦状态下由全局键接管）。"
            color: Theme.textColor
            font.pixelSize: 12
            wrapMode: Text.Wrap
        }
    }
}
