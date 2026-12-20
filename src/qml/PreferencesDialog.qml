import QtQuick
import "ui"
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QtQuick.Dialogs as D

// Edit ▸ Preferences… (Ctrl+K): categories on the left, settings on the
// right's. Values are staged while the dialog is open;
// OK applies and stores them, Cancel drops them.
Popup {
    id: dlg
    objectName: "preferencesDialog"
    modal: true
    dim: false
    closePolicy: Popup.NoAutoClose
    padding: 14
    width: Math.min(700, parent ? parent.width - 24 : 700)
    height: Math.min(690, parent ? parent.height - 24 : 690)
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.round((parent.height - height) / 3) : 0

    property int page: 0
    signal setupRequested()
    // staged values
    property bool springLoaded: true
    property int springDelay: 200
    property int historyStates: 50
    property int interpolation: 2
    property string density: "compact"
    property bool automaticMemory: true
    property int memoryMiB: 4096
    property int diskCacheGiB: 4
    property var scratchFolders: []
    property string scratchError: ""
    function changeScratch(index, direction) {
        const next = scratchFolders.slice()
        const removed = next.splice(index, 1)[0]
        if (direction) next.splice(index + direction, 0, removed)
        scratchFolders = next
        scratchError = ""
    }
    D.FolderDialog {
        id: scratchPicker
        title: qsTr("Choose a scratch folder")
        onAccepted: {
            const path = Resources.scratchFolder(selectedFolder)
            if (!path) dlg.scratchError = qsTr("Choose a writable folder on a mounted drive.")
            else if (dlg.scratchFolders.includes(path)) dlg.scratchError = qsTr("That folder is already listed.")
            else { dlg.scratchFolders = dlg.scratchFolders.concat([path]); dlg.scratchError = "" }
        }
    }
    D.FolderDialog {
        id: serverModelPicker
        title: qsTr("Choose the local server's model folder")
        onAccepted: dlg.serverModels = selectedFolder
    }
    property int threads: 4
    property int checkerSize: 1
    property int checkerTone: 1
    property int rulerUnit: 0
    property string gpuMode: "auto"
    // Staged image server settings (applied through Engine on OK).
    property string serverUrl: ""
    property string serverToken: ""
    property bool serverLocal: false
    property string serverCommand: ""
    property string serverModels: ""

    readonly property var interpNames: [qsTr("Nearest Neighbor"), qsTr("Bilinear"), qsTr("Bicubic"), qsTr("NoHalo"), qsTr("LoHalo")]
    readonly property var densityNames: [qsTr("Compact"), qsTr("Normal"), qsTr("Comfortable")]
    readonly property var densityKeys: ["compact", "normal", "comfortable"]

    function show() {
        pressureGamma = Engine.prefPressureGamma; pressureMode = Engine.brushPressure; smoothingStart = Engine.prefSmoothingStart
        springLoaded = Engine.prefSpringLoaded; springDelay = Engine.prefSpringDelay
        historyStates = Engine.prefHistoryStates
        interpolation = Engine.prefInterpolation
        density = Engine.prefDensity
        automaticMemory = Resources.memoryMiB === 0
        memoryMiB = Resources.memoryMiB || Resources.automaticMemoryMiB
        diskCacheGiB = Resources.diskCacheGiB
        scratchFolders = Resources.scratchFolders.slice()
        scratchError = ""
        Resources.refreshCache()
        threads = Engine.prefThreads
        checkerSize = Engine.prefCheckerSize
        checkerTone = Engine.prefCheckerTone
        rulerUnit = Engine.prefRulerUnit
        gpuMode = Graphics.preference
        serverUrl = Engine.serverUrl
        serverToken = Engine.serverToken
        serverLocal = Engine.serverLocal
        serverCommand = Engine.serverCommand
        serverModels = Engine.serverModels
        shortcutsBefore = null
        open()
        body.forceActiveFocus()
    }
    function ok() {
        scratchError = Resources.setScratchFolders(scratchFolders)
        if (scratchError) { page = 2; return }
        Engine.prefPressureGamma = pressureGamma; if (Engine.brushPressure !== pressureMode) Engine.brushPressure = pressureMode; Engine.prefSmoothingStart = smoothingStart
        Engine.prefSpringLoaded = springLoaded; Engine.prefSpringDelay = springDelay
        Engine.prefHistoryStates = historyStates
        Engine.prefInterpolation = interpolation
        Engine.prefDensity = density
        Resources.apply(automaticMemory ? 0 : memoryMiB, diskCacheGiB)
        Engine.prefThreads = threads
        Engine.prefCheckerSize = checkerSize
        Engine.prefCheckerTone = checkerTone
        Engine.prefRulerUnit = rulerUnit
        Graphics.preference = gpuMode
        Engine.serverUrl = serverUrl
        Engine.serverToken = serverToken
        Engine.serverLocal = serverLocal
        Engine.serverCommand = serverCommand
        Engine.serverModels = serverModels
        shortcutsBefore = null
        close()
    }
    property double pressureGamma: 1
    property int pressureMode: 3
    property bool smoothingStart: false
    // Shortcut edits take effect at once, so the page shows the live bindings and
    // their clashes. The table as it stood is kept from the first edit, and Cancel
    // puts it back.
    property var shortcutsBefore: null
    function keepShortcuts() { if (!shortcutsBefore) shortcutsBefore = Engine.shortcutTable() }
    function restoreShortcuts() {
        const before = shortcutsBefore
        shortcutsBefore = null
        if (!before) return
        Engine.resetShortcuts()
        for (const e of before) if (e.changed && e.current !== "") Engine.setShortcut(e.id, e.current)
        // A default that had only given way to another action's binding is unassigned
        // again by now; only one cleared by hand still needs clearing.
        for (const e of before) if (e.changed && e.current === "" && Engine.shortcutFor(e.id) !== "") Engine.setShortcut(e.id, "")
    }
    function cancel() { shortcutList.recordingId = ""; restoreShortcuts(); close() }

    background: Rectangle { color: Theme.panelBg; radius: 4; border.color: Theme.windowBg }

    component Section: Text {
        Layout.topMargin: 4
        color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
    }
    component Hint: Text {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
    }
    component ComboRow: RowLayout {
        property alias caption: cap.text
        property alias model: combo.model
        property alias currentIndex: combo.currentIndex
        property string objectNameCombo: ""
        signal activated(int index)
        spacing: Theme.s2
        Layout.fillWidth: true
        Text { id: cap; Layout.preferredWidth: 130; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        DarkCombo { id: combo; objectName: parent.objectNameCombo; Layout.preferredWidth: 200; onActivated: (i) => parent.activated(i) }
        Item { Layout.fillWidth: true }
    }
    component NumRow: ColumnLayout {
        id: numberRow
        property alias caption: ncap.text
        // The row's own value, bound by its owner to the staged setting. The field is
        // written from it, never aliased: typing assigns the field's value, which
        // would remove the owner's binding and leave a cancelled number on show.
        property real value: 0
        onValueChanged: field.value = value
        property alias minimum: field.minimum
        property alias maximum: field.maximum
        property alias suffix: field.suffix
        property alias decimals: field.decimals
        property string objectNameField: ""
        property string hint: ""
        signal edited(real typed)
        spacing: Theme.s1
        Layout.fillWidth: true
        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: Theme.s2
            Text { id: ncap; Layout.preferredWidth: 130; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
            NumField { id: field; objectName: numberRow.objectNameField; Layout.preferredWidth: 96; onEdited: numberRow.edited(field.value); onEnterPressed: dlg.ok() }
            Item { Layout.fillWidth: true }
        }
        Text {
            visible: numberRow.hint !== ""
            text: numberRow.hint
            color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
            Layout.fillWidth: true; wrapMode: Text.WordWrap
        }
    }

    contentItem: ColumnLayout {
        id: body
        spacing: 8
        focus: true
        Keys.onReturnPressed: dlg.ok()
        Keys.onEnterPressed: dlg.ok()
        Keys.onEscapePressed: dlg.cancel()

        Text {
            text: qsTr("Preferences")
            color: Theme.textPrimary
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsBase; font.bold: true
        }
        Rectangle { Layout.fillWidth: true; height: 1; color: Theme.windowBg }

        RowLayout {
            Layout.fillWidth: true
            spacing: 12
            // categories
            ColumnLayout {
                Layout.preferredWidth: 140
                Layout.minimumWidth: 140
                Layout.maximumWidth: 140
                Layout.alignment: Qt.AlignTop
                spacing: 2
                Repeater {
                    model: [qsTr("General"), qsTr("Interface"), qsTr("Performance"), qsTr("Transparency"), qsTr("Units & Rulers"), qsTr("Shortcuts"), qsTr("Input")]
                    delegate: Rectangle {
                        required property int index
                        required property string modelData
                        Layout.fillWidth: true
                        height: Theme.hRow + 4
                        radius: Theme.rControl
                        color: dlg.page === index ? Theme.controlBg : "transparent"
                        Text {
                            anchors.fill: parent; anchors.leftMargin: Theme.s2
                            verticalAlignment: Text.AlignVCenter
                            text: parent.modelData
                            color: dlg.page === parent.index ? Theme.textPrimary : Theme.textSecondary
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsBase
                        }
                        TapHandler { onTapped: dlg.page = parent.index }
                    }
                }
            }
            Rectangle { Layout.fillHeight: true; width: 1; color: Theme.windowBg }
            // pages
            StackLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.minimumHeight: 200
                currentIndex: dlg.page
                ColumnLayout {   // General
                    spacing: 8
                    Section { text: qsTr("History") }
                    NumRow {
                        caption: qsTr("History States"); objectNameField: "prefHistory"
                        minimum: 1; maximum: 1000; value: dlg.historyStates
                        hint: qsTr("undo steps kept per document; very large histories keep at least 10 when memory runs short")
                        onEdited: (typed) => dlg.historyStates = Math.round(typed)
                    }
                    Section { text: qsTr("Image Size") }
                    ComboRow {
                        caption: qsTr("Resampling"); objectNameCombo: "prefInterp"
                        model: dlg.interpNames; currentIndex: dlg.interpolation
                        onActivated: (i) => dlg.interpolation = i
                    }
                    Item { Layout.fillHeight: true }
                }
                ColumnLayout {   // Interface
                    spacing: 8
                    Section { text: qsTr("Appearance") }
                    ComboRow {
                        caption: qsTr("Density"); objectNameCombo: "prefDensity"
                        model: dlg.densityNames; currentIndex: Math.max(0, dlg.densityKeys.indexOf(dlg.density))
                        onActivated: (i) => dlg.density = dlg.densityKeys[i]
                    }
                    Text {
                        Layout.fillWidth: true; wrapMode: Text.WordWrap
                        text: qsTr("Spacing and control heights only; type stays the same size.")
                        color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                    }
                    Item { Layout.fillHeight: true }
                }
                ScrollView {   // Performance
                    id: performanceScroll
                    objectName: "prefPerformanceScroll"
                    clip: true
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ColumnLayout {
                        width: performanceScroll.availableWidth - 12
                        spacing: 8
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 10
                            DlgButton {
                                objectName: "prefLocalAiSetup"
                                label: qsTr("Local AI Setup…")
                                tooltip: qsTr("Install optional image models or set up SAM 3.")
                                onClicked: dlg.setupRequested()
                            }
                            Hint { text: qsTr("Select by description or generate images on this computer.") }
                        }
                        Section { text: qsTr("Memory allocation") }
                        ComboRow {
                            caption: qsTr("Allocation"); objectNameCombo: "prefMemoryMode"
                            model: [qsTr("Automatic"), qsTr("Custom")]
                            currentIndex: dlg.automaticMemory ? 0 : 1
                            onActivated: i => dlg.automaticMemory = i === 0
                        }
                        SliderField {
                            objectName: "prefMemoryBudget"
                            Layout.fillWidth: true
                            label: qsTr("Image memory"); labelWidth: 130; readoutWidth: 100
                            from: 64; to: Resources.maximumMemoryMiB; stepSize: 64; decimals: 0; suffix: "MiB"
                            value: dlg.automaticMemory ? Resources.automaticMemoryMiB : dlg.memoryMiB
                            enabled: !dlg.automaticMemory
                            onEdited: v => dlg.memoryMiB = Math.round(v)
                        }
                        Hint {
                            text: qsTr("%1 GiB RAM detected · %2 GiB currently allocated")
                                .arg((Resources.systemMemoryMiB / 1024).toFixed(1))
                                .arg((Resources.effectiveMemoryMiB / 1024).toFixed(1))
                        }
                        Hint { text: qsTr("Controls image data kept in memory before using temporary disk space. Processing, undo and graphics can use additional RAM. Automatic uses up to a quarter of RAM, capped at 8 GiB.") }
                        Section { text: qsTr("Scratch folders") }
                        Hint { text: qsTr("When image tiles exceed the memory budget, try these folders in order, then the default cache folder. Keep drives connected while editing.") }
                        Repeater {
                            model: dlg.scratchFolders
                            RowLayout {
                                id: scratchRow
                                required property int index
                                required property string modelData
                                Layout.fillWidth: true
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Hint { text: (scratchRow.index+1) + "  " + scratchRow.modelData; textFormat: Text.PlainText; wrapMode: Text.WrapAnywhere; color: Theme.textPrimary }
                                    Hint { text: Resources.scratchInfo(scratchRow.modelData) }
                                }
                                IconButton { iconName: "chevron-up"; text: qsTr("Move up"); enabled: scratchRow.index>0; onClicked: dlg.changeScratch(scratchRow.index,-1) }
                                IconButton { iconName: "chevron-down"; text: qsTr("Move down"); enabled: scratchRow.index+1<dlg.scratchFolders.length; onClicked: dlg.changeScratch(scratchRow.index,1) }
                                IconButton { iconName: "x"; text: qsTr("Remove folder"); onClicked: dlg.changeScratch(scratchRow.index,0) }
                            }
                        }
                        DlgButton { objectName: "prefScratchAdd"; label: qsTr("Add scratch folder…"); onClicked: scratchPicker.open() }
                        Hint { text: dlg.scratchError; visible: text.length>0; color: Theme.textPrimary }
                        Section { text: qsTr("Image server") }
                        Hint { text: qsTr("Generate and edit images through a stable-diffusion.cpp server. Set its address, or start a local server from your model folder.") }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.s2
                            Text { Layout.preferredWidth: 130; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; text: qsTr("Server address") }
                            EntryField {
                                objectName: "prefServerUrl"; Layout.preferredWidth: 260
                                placeholderText: "http://host:8080"; placeholderTextColor: Theme.textMuted
                                color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; selectByMouse: true
                                text: dlg.serverUrl
                                onEditingFinished: dlg.serverUrl = text
                                background: Rectangle { color: Theme.controlBg; radius: Theme.rControl; implicitHeight: Theme.hControl }
                            }
                            Item { Layout.fillWidth: true }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.s2
                            Text { Layout.preferredWidth: 130; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; text: qsTr("Server token") }
                            EntryField {
                                objectName: "prefServerToken"; Layout.preferredWidth: 260
                                echoMode: TextInput.Password; placeholderTextColor: Theme.textMuted
                                color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; selectByMouse: true
                                text: dlg.serverToken
                                onEditingFinished: dlg.serverToken = text
                                background: Rectangle { color: Theme.controlBg; radius: Theme.rControl; implicitHeight: Theme.hControl }
                            }
                            Item { Layout.fillWidth: true }
                        }
                        Toggle {
                            objectName: "prefServerLocal"; label: qsTr("Start a local server when no address is set")
                            checked: dlg.serverLocal; onToggled: dlg.serverLocal = checked
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.s2
                            Text { Layout.preferredWidth: 130; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; text: qsTr("Local command") }
                            EntryField {
                                objectName: "prefServerCommand"; Layout.preferredWidth: 260
                                placeholderText: qsTr("sd-server"); placeholderTextColor: Theme.textMuted
                                color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; selectByMouse: true
                                text: dlg.serverCommand
                                onEditingFinished: dlg.serverCommand = text
                                enabled: dlg.serverLocal
                                background: Rectangle { color: Theme.controlBg; radius: Theme.rControl; implicitHeight: Theme.hControl }
                            }
                            Item { Layout.fillWidth: true }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.s2
                            Text { Layout.preferredWidth: 130; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; text: qsTr("Model folder") }
                            EntryField {
                                objectName: "prefServerModels"; Layout.preferredWidth: 260
                                placeholderText: qsTr("folder with model files"); placeholderTextColor: Theme.textMuted
                                color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; selectByMouse: true
                                text: dlg.serverModels
                                onEditingFinished: dlg.serverModels = text
                                enabled: dlg.serverLocal
                                background: Rectangle { color: Theme.controlBg; radius: Theme.rControl; implicitHeight: Theme.hControl }
                            }
                            DlgButton { label: qsTr("Choose…"); enabled: dlg.serverLocal; onClicked: serverModelPicker.open() }
                            Item { Layout.fillWidth: true }
                        }
                        Section { text: qsTr("Disk cache") }
                        SliderField {
                            objectName: "prefDiskCacheBudget"
                            Layout.fillWidth: true
                            label: qsTr("Cache size"); labelWidth: 130; readoutWidth: 100
                            from: 1; to: 1024; stepSize: 1; decimals: 0; suffix: "GiB"
                            value: dlg.diskCacheGiB
                            onEdited: v => dlg.diskCacheGiB = Math.round(v)
                        }
                        Hint { text: Resources.cacheUsage; color: Theme.textSecondary }
                        Hint { text: qsTr("Reusable Smart Object and RAW images. Older files are removed when no longer in use. Open documents and copied layers can exceed this size; temporary image storage and recovery files are separate.") }
                        Hint { text: Resources.cachePath; wrapMode: Text.WrapAnywhere }
                        RowLayout {
                            spacing: 8
                            DlgButton { objectName: "prefClearCache"; label: qsTr("Clear cache now"); enabled: !Resources.cacheBusy; onClicked: Resources.clearCache() }
                            DlgButton { objectName: "prefOpenCache"; label: qsTr("Open folder"); onClicked: Resources.revealCache() }
                        }
                        Hint { visible: text !== ""; text: Resources.cacheBusy ? qsTr("Checking disk cache…") : Resources.cacheStatus }
                        Section { text: qsTr("Processing") }
                        NumRow {
                            caption: qsTr("Threads"); objectNameField: "prefThreads"
                            minimum: 1; maximum: 64; value: dlg.threads
                            hint: qsTr("processor threads the engine may use")
                            onEdited: (typed) => dlg.threads = Math.round(typed)
                        }
                        Section { text: qsTr("Graphics") }
                        ComboRow {
                            caption: qsTr("Acceleration");objectNameCombo: "prefGpu"
                            model: [qsTr("Automatic (GPU)"),qsTr("CPU only")];currentIndex: dlg.gpuMode==="cpu" ? 1 : 0
                            onActivated: i => dlg.gpuMode=i===1 ? "cpu" : "auto"
                        }
                        Text {
                            Layout.fillWidth: true;wrapMode: Text.WordWrap
                            text: qsTr("Colour previews use the GPU when a benchmark shows a benefit. CPU fallback is automatic. Interface rendering changes on the next launch.")
                            color: Theme.textMuted;font.pixelSize: Theme.fsLabel
                        }
                        Text {
                            Layout.fillWidth: true;wrapMode: Text.WordWrap
                            text: qsTr("Interface: %1\n%2").arg(Graphics.interfaceBackend).arg(Graphics.status)
                            color: Theme.textSecondary;font.pixelSize: Theme.fsLabel
                        }
                        Hint { text: qsTr("Memory, cache size and thread changes apply when you choose OK and are saved for future launches.") }
                    }
                }
                ColumnLayout {   // Transparency
                    spacing: 8
                    Section { text: qsTr("Transparency Settings") }
                    ComboRow {
                        caption: qsTr("Grid Size"); objectNameCombo: "prefCheckerSize"
                        model: [qsTr("Small"), qsTr("Medium"), qsTr("Large")]; currentIndex: dlg.checkerSize
                        onActivated: (i) => dlg.checkerSize = i
                    }
                    ComboRow {
                        caption: qsTr("Grid Colors"); objectNameCombo: "prefCheckerTone"
                        model: [qsTr("Light"), qsTr("Medium"), qsTr("Dark")]; currentIndex: dlg.checkerTone
                        onActivated: (i) => dlg.checkerTone = i
                    }
                    Row {   // preview of the checker
                        Layout.topMargin: 4
                        spacing: 0
                        Repeater {
                            model: 8
                            Rectangle {
                                required property int index
                                width: [8, 16, 32][dlg.checkerSize]; height: width
                                color: (index % 2 === 0) ? ["#c8c8cc", "#3c3c40", "#202024"][dlg.checkerTone]
                                                         : ["#ffffff", "#303034", "#101014"][dlg.checkerTone]
                            }
                        }
                    }
                    Item { Layout.fillHeight: true }
                }
                ColumnLayout {   // Units & Rulers
                    spacing: 8
                    Section { text: qsTr("Units") }
                    ComboRow {
                        caption: qsTr("Rulers"); objectNameCombo: "prefRulerUnit"
                        model: [qsTr("Pixels"), qsTr("Inches"), qsTr("Centimeters"), qsTr("Millimeters")]; currentIndex: dlg.rulerUnit
                        onActivated: (i) => dlg.rulerUnit = i
                    }
                    Text {
                        Layout.fillWidth: true; wrapMode: Text.WordWrap
                        text: qsTr("Physical units follow each document's resolution (Image Size).")
                        color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                    }
                    Item { Layout.fillHeight: true }
                }
                            ColumnLayout {   // Shortcuts
                    spacing: 6
                    Section { text: qsTr("Keyboard shortcuts") }
                    RowLayout {
                        Layout.fillWidth: true
                        EntryField {
                            id: shortcutSearch; objectName: "prefShortcutSearch"; Layout.fillWidth: true
                            placeholderText: qsTr("Find an action…"); placeholderTextColor: Theme.textMuted
                            color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; selectByMouse: true
                            background: Rectangle { color: Theme.controlBg; radius: Theme.rControl; implicitHeight: Theme.hControl }
                        }
                        DlgButton { label: qsTr("Reset all"); onClicked: { dlg.keepShortcuts(); Engine.resetShortcuts() } }
                    }
                    ListView {
                        id: shortcutList
                        objectName: "prefShortcutList"
                        Layout.fillWidth: true; Layout.fillHeight: true; Layout.minimumHeight: 240
                        clip: true
                        property string recordingId: ""
                        model: { Engine.shortcutsRevision; const q = shortcutSearch.text.trim().toLowerCase(); return Engine.shortcutTable().filter(e => q === "" || e.label.toLowerCase().indexOf(q) >= 0 || e.current.toLowerCase().indexOf(q) >= 0) }
                        ScrollBar.vertical: ScrollBar {}
                        delegate: Rectangle {
                            required property int index
                            required property var modelData
                            readonly property bool recording: shortcutList.recordingId === modelData.id
                            width: shortcutList.width; height: 28; radius: Theme.rControl
                            color: recording ? Theme.controlBg : "transparent"
                            RowLayout {
                                anchors.fill: parent; anchors.leftMargin: 6; anchors.rightMargin: 6; spacing: 8
                                Text { text: modelData.label; color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; Layout.fillWidth: true; elide: Text.ElideRight }
                                Text {
                                    text: recording ? qsTr("Press keys…") : (modelData.current || qsTr("Unassigned"))
                                    color: modelData.changed ? Theme.accent : Theme.textSecondary
                                    font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel
                                }
                                DlgButton { label: recording ? qsTr("Cancel") : qsTr("Change"); onClicked: { shortcutList.recordingId = recording ? "" : modelData.id; if (!recording) recorder.forceActiveFocus() } }
                                DlgButton { visible: modelData.current !== "" && !recording; label: qsTr("Clear"); onClicked: { dlg.keepShortcuts(); Engine.setShortcut(modelData.id, "") } }
                                DlgButton { visible: modelData.changed && !recording; label: qsTr("Default"); onClicked: { dlg.keepShortcuts(); Engine.resetShortcut(modelData.id) } }
                            }
                        }
                    }
                    Item {
                        id: recorder
                        objectName: "prefShortcutRecorder"
                        Layout.preferredHeight: 1
                        focus: shortcutList.recordingId !== ""
                        Keys.onShortcutOverride: (e) => { if (shortcutList.recordingId !== "") e.accepted = true }
                        Keys.onPressed: (e) => {
                            if (shortcutList.recordingId === "") return
                            if (e.key === Qt.Key_Escape) { shortcutList.recordingId = ""; e.accepted = true; return }
                            const name = Engine.keySequenceName(e.key, e.modifiers)
                            if (name === "") return
                            const owner = Engine.shortcutOwner(name, shortcutList.recordingId)
                            dlg.keepShortcuts()
                            Engine.setShortcut(shortcutList.recordingId, name)
                            if (owner !== "") Engine.notify(1, qsTr("%1 reassigned from %2").arg(name).arg(owner), "")
                            shortcutList.recordingId = ""
                            e.accepted = true
                        }
                    }
                    Text { text: qsTr("Click Change, then press the keys. Escape keeps the old binding."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                }
                ColumnLayout {   // Input
                    spacing: 8
                    Section { text: qsTr("Temporary tools") }
                    ComboRow {
                        caption: qsTr("Hold tool key"); objectNameCombo: "prefSpringLoaded"
                        model: [qsTr("Off"), qsTr("On")]
                        currentIndex: dlg.springLoaded ? 1 : 0
                        onActivated: (i) => dlg.springLoaded = i === 1
                    }
                    NumRow {
                        caption: qsTr("Hold delay (ms)"); objectNameField: "prefSpringDelay"
                        minimum: 50; maximum: 2000; decimals: 0; value: dlg.springDelay
                        onEdited: (typed) => dlg.springDelay = typed
                        hint: qsTr("Tap to select; hold and release to return to the previous tool")
                    }
                    Section { text: qsTr("Stylus") }
                    NumRow {
                        caption: qsTr("Pressure response"); objectNameField: "prefPressureGamma"
                        minimum: 0.25; maximum: 4; decimals: 2; value: dlg.pressureGamma
                        onEdited: (typed) => dlg.pressureGamma = typed
                        hint: qsTr("1 leaves the stylus alone; below 1 a light touch counts for more, above 1 for less")
                    }
                    ComboRow {
                        caption: qsTr("Pressure affects"); objectNameCombo: "prefPressureMode"
                        model: [qsTr("Nothing"), qsTr("Size"), qsTr("Opacity"), qsTr("Size and opacity")]
                        currentIndex: dlg.pressureMode
                        onActivated: (i) => dlg.pressureMode = i
                    }
                    ComboRow {
                        caption: qsTr("Smoothing at start"); objectNameCombo: "prefSmoothingStart"
                        model: [qsTr("Off"), qsTr("On")]
                        currentIndex: dlg.smoothingStart ? 1 : 0
                        onActivated: (i) => dlg.smoothingStart = i === 1
                    }
                    RowLayout { DlgButton { label: qsTr("Pressure curves…"); onClicked: Engine.requestDialog("pressure-curves") } }
                    Text { text: qsTr("Pressure and smoothing here are the defaults a session starts with; Tool Options changes them for the moment."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                }
}
        }

        Rectangle { Layout.fillWidth: true; height: 1; color: Theme.windowBg }
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Item { Layout.fillWidth: true }
            DlgButton { objectName: "prefCancel"; label: qsTr("Cancel"); onClicked: dlg.cancel() }
            DlgButton { objectName: "prefOk"; label: qsTr("OK"); primary: true; onClicked: dlg.ok() }
        }
    }
}
