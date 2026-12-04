pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../canvas/widgets"
import "../kit"
import "../apps"
import "../settings"
import "../kit/KitKeys.js" as KitKeys

// Fugue beside PhotoCraft (#847, docs/photocraft-panel.md): a compact window that runs the companion (`fugue-photocraft`) and shows what it
// says. Everything it shows is PhotoCraftPanel's (photocraft/photocraft_panel.h): the status line, the action picker, the models, the run's
// words, the last result. This file draws that and sends what the person does: Start PhotoCraft, a choice of action, Get ready, Generate
// (Enter in the prompt), Cancel (Escape). The form follows the chosen action's row of the companion's list and holds no branch per action:
// the prompt, the seed and one chooser for each input show or not as the row says. The look is the Canvas task bar's (docs/canvas-look.md, the
// task bar's own comment): the Canvas view's tone for the choosers (`kitTone`, so the accent is Generate's alone), one gap inside a chunk and
// more between chunks, a prompt that names itself in its own field, and nothing said when there is nothing to say (models that are here).
// While PhotoCraft cannot be reached (checking, not running, starting, unavailable) the window is that one notice and its Start PhotoCraft:
// a form with nothing to run on says the same thing three times.
//
// Made by `fugue photocraft` (main.cpp, alone: closing it ends the program) and by File > PhotoCraft panel… of the full window (Main.qml,
// kept, a transient child of it as Settings is). About 90u wide (360px at text size 12), fixed in width and as tall as its parts: a window of
// a fixed width floats in sway and Hyprland with no rule, and the panel is a strip to keep beside PhotoCraft. Its title is a fixed English one,
// "Fugue PhotoCraft", for a window rule (the app id is one for every window of the program).
//
// Keys (the main window's shortcuts are not active here, as in Settings: `ownKeys`): Enter in the prompt generates, Shift+Enter is a new
// line; Up and Down in the prompt walk the earlier prompts (the task bar's own history); Escape cancels a run that is going and otherwise does nothing,
// it never closes the window; Ctrl+W closes it, Ctrl+Q quits.
ApplicationWindow {
    id: win
    objectName: "photoCraftWindow"

    readonly property PhotoCraftPanel panel: App.photoCraft
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    property bool ownKeys: true // no shortcut of another window fires here (modal_guard.h)

    readonly property real availableHeight: Screen.desktopAvailableHeight > 0 ? Screen.desktopAvailableHeight : 900
    width: Math.round(90 * u)
    minimumWidth: width
    maximumWidth: width
    minimumHeight: Math.round(12 * u) // the notice alone is short: no empty room under it
    height: Math.min(availableHeight, Math.max(minimumHeight, Math.ceil(content.implicitHeight + 2 * pad)))
    readonly property real pad: 3 * u

    title: "Fugue PhotoCraft"
    color: roundedCard ? "transparent" : App.theme.background
    font.pixelSize: App.theme.textSize
    visible: true

    Material.theme: App.theme.light ? Material.Light : Material.Dark
    Material.accent: App.theme.accent
    Material.background: App.theme.background
    Material.foreground: App.theme.foreground

    readonly property bool roundedCard: GraphicsInfo.api !== GraphicsInfo.Software && look.params.areaLayout !== "panes"
    readonly property real cardRadius: roundedCard ? Math.min(look.params.cornerCard * u, 0.25 * Math.min(width, height)) : 0

    KitOverlayMirror { window: win }
    ToolTipStyle { look: win.look; windowWidth: win.width }
    PhotoCraftPlaceQuestion { places: win.panel ? win.panel.places : null }

    // The poll runs only while the window is on screen.
    readonly property bool shown: visible && visibility !== Window.Minimized
    onShownChanged: if (win.panel) win.panel.active = win.shown
    Component.onCompleted: {
        if (win.panel)
            win.panel.active = win.shown
        Qt.callLater(prompt.focusEdit)
    }

    // The choosers are rebuilt only when what they list changes, not at each change of the panel (a keystroke in the prompt, a status).
    readonly property string actionRowsKey: win.panel ? JSON.stringify(win.panel.actionOptions) : "[]"
    readonly property var actionRows: JSON.parse(actionRowsKey)
    readonly property string inputRowsKey: win.panel ? JSON.stringify(win.panel.inputs.map(row => ({name: row.name, label: row.label, options: row.options, numeric: row.numeric, low: row.low, high: row.high, advanced: row.advanced}))) : "[]"
    readonly property var allInputRows: JSON.parse(inputRowsKey)
    readonly property var inputRows: allInputRows.filter(row => !row.advanced) // the choosers
    readonly property var advancedRows: allInputRows.filter(row => row.advanced) // under the Advanced fold
    // The list a chooser with many choices opens (the canvas task bar's menu).
    Component {
        id: listComponent
        WidgetMenu {
            look: win.look
            parent: Overlay.overlay
            onClosed: destroy()
        }
    }
    // The Model of the chosen action (Fill, Expand, Create), under the Advanced fold: what the panel says of it, and the list it opens (Fugue's).
    readonly property var modelInput: win.panel ? win.panel.modelInput : ({})
    readonly property bool hasModel: win.modelInput.name !== undefined
    function sizeText(bytes) {
        const gb = bytes / 1e9
        return gb >= 1 ? qsTr("%1 GB").arg(gb.toFixed(1)) : qsTr("%1 MB").arg(Math.max(1, Math.round(bytes / 1e6)))
    }
    // The Model's list: the action's own and the files that are here, then what Fugue's catalog has of the same family that is not here yet (choosing
    // one is the choice, and the models line above says what it needs, with Get ready: nothing is fetched until then). The folders are read again first.
    function openModelMenu(button) {
        win.panel.readinessChanged()
        const rows = win.panel.modelChoices()
        const entries = []
        for (const row of rows.filter(r => r.here || r.own))
            entries.push({text: row.own ? qsTr("%1 (default)").arg(row.title) : row.title, detail: row.detail, value: row.value, checked: row.checked})
        const more = rows.filter(r => !r.here && !r.own)
        if (more.length > 0)
            entries.push({text: qsTr("Not on this computer"), heading: true, enabled: false})
        for (const row of more)
            entries.push({text: row.title, detail: row.detail, note: row.note, value: row.value, checked: row.checked})
        const at = button.mapToItem(Overlay.overlay, 0, button.height)
        const menu = listComponent.createObject(win, {wantX: at.x, wantY: at.y, anchorWidth: button.width, anchorHeight: button.height, entries: entries,
                                                      searchable: entries.length >= 10}) as WidgetMenu
        menu.objectName = "photoCraftModelMenu"
        menu.picked.connect(value => win.panel.setInput(win.modelInput.name, value))
        menu.open()
    }
    // Fugue's own Model library, in a window of its own (made the first time, then raised).
    property Window modelLibraryWindow: null
    function openModelLibrary() {
        if (!win.modelLibraryWindow) {
            const made = modelLibraryComponent.createObject(win) as Window
            made.transientParent = win
            win.modelLibraryWindow = made
        }
        win.modelLibraryWindow.show()
        win.modelLibraryWindow.requestActivate() // a window already shown comes forward; raise() is not offered everywhere (Wayland)
    }
    Component {
        id: modelLibraryComponent
        ModelLibraryWindow {}
    }
    // Where it can run (Run on): rebuilt when the list changes, not at each change of the panel.
    readonly property string placeRowsKey: win.panel ? JSON.stringify(win.panel.places.options) : "[]"
    readonly property var placeRows: JSON.parse(placeRowsKey)
    property bool advancedOpen: false // closed at first, and again each time the window opens
    // The strip of the variations that wait for a choice: rebuilt when what it lists changes (a pick moves the mark).
    readonly property string variationRowsKey: win.panel ? JSON.stringify(win.panel.variationRows) : "[]"
    readonly property var variationRows: JSON.parse(variationRowsKey)
    // The form waits while a run goes and while variations wait for a choice.
    readonly property bool busy: win.panel !== null && (win.panel.running || win.panel.deciding)
    readonly property string phase: win.panel ? win.panel.phase : "checking"
    readonly property bool problemPhase: phase === "unavailable" || phase === "not-running" || phase === "starting"
    // The form has something to run on: PhotoCraft has answered, and its list of actions is read.
    readonly property bool formShown: win.panel !== null && win.panel.actionsKind === "ready" && !problemPhase && phase !== "checking"
    // The form's labels stand at the left of their choosers, all as wide as the widest (a share of the width at most), so the choosers line up.
    readonly property real labelWidth: Math.min(labelMeasure.implicitWidth, 0.4 * content.width)

    Rectangle {
        anchors.fill: parent
        radius: win.cardRadius
        color: App.theme.background
    }

    FocusScope {
        id: keys
        anchors.fill: parent
        focus: true
        Keys.onEscapePressed: event => {
            // Cancel a run that is going, and nothing else: Escape never closes this window.
            if (win.panel && win.panel.running) {
                win.panel.cancel()
                event.accepted = true
            } else {
                event.accepted = true
            }
        }
        Keys.onPressed: event => {
            if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_W) {
                win.close()
            } else if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_Q) {
                App.commands.trigger("app.quit")
            } else {
                return
            }
            event.accepted = true
        }

        ColumnLayout {
            id: content
            x: win.pad
            y: win.pad
            width: parent.width - 2 * win.pad
            spacing: 3 * win.u // between chunks; inside one it is 1u, as the task bar's rows
            // The Canvas view's tone: the chosen action and the choosers' thumbs are in it, and the accent stays Generate's (ui-ergonomics D7, KitTone.js).
            readonly property string kitTone: "sea"
            LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
            LayoutMirroring.childrenInherit: true

            Text { // measures the widest label; never seen
                id: labelMeasure
                visible: false
                text: win.allInputRows.map(row => row.label).concat([qsTr("Seed"), qsTr("Variations")]).join("\n")
                font.pixelSize: win.look.labelSize
                textFormat: Text.PlainText
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: win.u

                // 1. The status line, or the reason there is none, and Start PhotoCraft.
                KitNotice {
                    id: problem
                    objectName: "photoCraftProblem"
                    Layout.fillWidth: true
                    visible: win.problemPhase
                    look: win.look
                    tone: win.phase === "unavailable" ? "attention" : "info"
                    title: win.panel ? win.panel.statusLine : ""
                    body: win.panel ? win.panel.statusHint : ""
                    dismissible: false
                    copyText: win.phase === "unavailable" && win.panel ? win.panel.statusLine : ""
                    // Only while PhotoCraft can be started: an empty slot takes no room from the words.
                    actions: win.panel !== null && win.panel.canStart ? startButton : null
                }
                Component {
                    id: startButton
                    ViewButton {
                        objectName: "photoCraftStart"
                        look: win.look
                        enabled: win.panel !== null && !win.panel.starting
                        primary: true
                        glyph: "play"
                        text: win.panel && win.panel.starting ? qsTr("Starting…") : qsTr("Start PhotoCraft")
                        tip: qsTr("Start PhotoCraft with its control channel on, for Fugue")
                        onTapped: win.panel.start()
                    }
                }
                Text {
                    horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                    objectName: "photoCraftStatus"
                    Layout.fillWidth: true
                    visible: !win.problemPhase
                    text: win.panel ? win.panel.statusLine : ""
                    color: win.look.text
                    font.pixelSize: win.look.textSize
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    Accessible.role: Accessible.StaticText
                    Accessible.name: text
                }

                // 2. The action: the companion's list as the Settings window shows a choice (a few short texts a segmented chooser, more of them raised
                // chips that wrap): one press, every action in sight. A companion that offers one action shows no picker.
                Choices {
                    id: picker
                    objectName: "photoCraftActions"
                    Layout.fillWidth: true
                    visible: win.formShown && win.actionRows.length > 1
                    name: "photoCraftAction"
                    markCurrent: true
                    options: win.actionRows
                    current: win.panel ? win.panel.action : ""
                    enabled: !win.busy
                    opacity: enabled ? 1 : 0.6
                    onPicked: value => win.panel.selectAction(value)
                }
                KitNotice {
                    id: actionsProblem
                    objectName: "photoCraftActionsProblem"
                    Layout.fillWidth: true
                    visible: win.panel !== null && (win.panel.actionsKind === "failed" || win.panel.actionsKind === "none")
                    look: win.look
                    tone: "attention"
                    title: win.panel ? win.panel.actionsProblem : ""
                    dismissible: false
                    copyText: win.panel ? win.panel.actionsProblem : ""
                    actions: win.panel !== null && win.panel.actionsKind === "failed" ? tryAgain : null
                }
                Component {
                    id: tryAgain
                    ViewButton {
                        objectName: "photoCraftActionsAgain"
                        look: win.look
                        compact: true
                        glyph: "refresh-cw"
                        text: qsTr("Try again")
                        tip: qsTr("Read what the companion can do again")
                        onTapped: win.panel.refreshActions()
                    }
                }

                // 3. The models of the chosen action and Get ready.
                RowLayout {
                    id: models
                    objectName: "photoCraftModels"
                    Layout.fillWidth: true
                    // Nothing when they are here: the task bar says nothing then either.
                    visible: win.formShown && win.panel !== null && win.panel.modelsKind !== "unknown" && win.panel.modelsKind !== "ready"
                    spacing: win.u
                    Glyph {
                        look: win.look
                        name: win.panel && win.panel.modelsKind === "downloading" ? "download" : "triangle-alert"
                        color: win.panel && win.panel.modelsKind === "broken" ? win.look.error : win.look.text
                        Layout.alignment: Qt.AlignTop
                    }
                    Text {
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        objectName: "photoCraftModelsText"
                        Layout.fillWidth: true
                        text: win.panel ? win.panel.modelsText : ""
                        color: win.panel && win.panel.modelsKind === "broken" ? win.look.error : win.look.label
                        font.pixelSize: win.look.labelSize
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                    ViewButton {
                        objectName: "photoCraftGetReady"
                        look: win.look
                        compact: true
                        Layout.alignment: Qt.AlignTop
                        visible: win.panel !== null && win.panel.canGetReady
                        glyph: "download"
                        text: qsTr("Get ready")
                        tip: qsTr("Download the models this action needs")
                        onTapped: win.panel.getReady()
                    }
                }

            }

            ColumnLayout {
                objectName: "photoCraftForm"
                Layout.fillWidth: true
                // An action with nothing to ask (Remove background) has no form: no empty chunk and its gaps.
                visible: win.formShown && win.panel !== null && (win.panel.showsPrompt || win.panel.showsSeed || win.panel.showsVariations || win.allInputRows.length > 0)
                spacing: win.u

                // 4. What the chosen action takes: the prompt (its words in the field, as the task bar's), a chooser for each input, the seed.
                AppTextArea {
                    id: prompt
                    objectName: "photoCraftPrompt"
                    Layout.fillWidth: true
                    visible: win.panel !== null && win.panel.showsPrompt
                    look: win.look
                    label: qsTr("Prompt")
                    placeholder: win.panel ? win.panel.promptLabel : ""
                    minLines: 2
                    enterAccepts: true
                    stepHistory: older => win.panel ? win.panel.stepHistory(older) : false // Up and Down: the task bar's earlier prompts
                    enabled: !win.busy
                    opacity: enabled ? 1 : 0.6
                    text: win.panel ? win.panel.prompt : ""
                    onEdited: value => { if (win.panel) win.panel.prompt = value }
                    onAccepted: win.generate()
                }
                Repeater {
                    model: win.inputRows
                    delegate: RowLayout {
                        id: chooser
                        required property var modelData
                        objectName: "photoCraftInputRow-" + modelData.name
                        Layout.fillWidth: true
                        spacing: 2 * win.u
                        readonly property string current: {
                            const rows = win.panel ? win.panel.inputs : []
                            const row = rows.find(r => r.name === chooser.modelData.name)
                            return row ? row.current : ""
                        }
                        Text {
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            Layout.preferredWidth: win.labelWidth
                            text: chooser.modelData.label
                            color: win.look.label
                            font.pixelSize: win.look.labelSize
                            wrapMode: Text.Wrap
                            textFormat: Text.PlainText
                        }
                        // More choices than fit side by side (Expand's seven shapes) are a menu on one button: the segmented chooser would stack them.
                        readonly property bool listed: chooser.modelData.options.length > 5
                        readonly property var picked: chooser.modelData.options.find(o => o.value === chooser.current)
                        ViewButton {
                            objectName: "photoCraftInputMenuButton-" + chooser.modelData.name
                            visible: chooser.listed
                            look: win.look
                            Layout.fillWidth: true
                            text: chooser.picked ? chooser.picked.text : ""
                            trailingGlyph: "chevron-down"
                            enabled: !win.busy
                            tip: chooser.modelData.label
                            onTapped: {
                                const at = mapToItem(Overlay.overlay, 0, height)
                                const menu = listComponent.createObject(win, {wantX: at.x, wantY: at.y, anchorWidth: width, anchorHeight: height,
                                                                              entries: chooser.modelData.options.map(o => ({text: o.text, value: o.value, checked: o.value === chooser.current}))}) as WidgetMenu
                                menu.objectName = "photoCraftInputMenu-" + chooser.modelData.name
                                menu.picked.connect(value => win.panel.setInput(chooser.modelData.name, value))
                                menu.open()
                            }
                        }
                        KitSegmented {
                            objectName: "photoCraftInput-" + chooser.modelData.name
                            visible: !chooser.listed
                            look: win.look
                            Layout.fillWidth: true
                            options: chooser.modelData.options.map(o => o.text)
                            optionNames: chooser.modelData.options.map(o => "photoCraftInput-" + chooser.modelData.name + "-" + o.value)
                            currentIndex: Math.max(0, chooser.modelData.options.findIndex(o => o.value === chooser.current))
                            text: chooser.modelData.label
                            enabled: !win.busy
                            onMoved: index => win.panel.setInput(chooser.modelData.name, chooser.modelData.options[index].value)
                        }
                    }
                }
                // How many variations one Generate makes: only for an action whose row takes a count (Fill).
                RowLayout {
                    objectName: "photoCraftVariationsRow"
                    Layout.fillWidth: true
                    visible: win.panel !== null && win.panel.showsVariations
                    spacing: 2 * win.u
                    Text {
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        Layout.preferredWidth: win.labelWidth
                        text: qsTr("Variations")
                        color: win.look.label
                        font.pixelSize: win.look.labelSize
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                    KitSegmented {
                        objectName: "photoCraftVariations"
                        look: win.look
                        Layout.fillWidth: true
                        readonly property var counts: win.panel ? Array.from({length: win.panel.variationsMax}, (_, i) => i + 1) : []
                        options: counts.map(n => String(n))
                        optionNames: counts.map(n => "photoCraftVariations-" + n)
                        currentIndex: win.panel ? Math.max(0, win.panel.variationCount - 1) : 0
                        text: qsTr("Variations")
                        enabled: !win.busy
                        onMoved: index => win.panel.setVariationCount(index + 1)
                    }
                }
                PhotoCraftSeed {
                    objectName: "photoCraftSeedRow"
                    Layout.fillWidth: true
                    visible: win.panel !== null && win.panel.showsSeed
                    panel: win.panel
                    look: win.look
                    labelWidth: win.labelWidth
                }
                // The inputs the companion calls advanced (Repaint margin, for Fill and Remove) wait under a fold, closed at first.
                ViewButton {
                    objectName: "photoCraftAdvanced"
                    look: win.look
                    visible: win.advancedRows.length > 0 || win.hasModel
                    flat: true
                    compact: true
                    Layout.alignment: Qt.AlignLeft
                    glyph: win.advancedOpen ? "chevron-up" : "chevron-down"
                    text: qsTr("Advanced")
                    tip: win.advancedOpen ? qsTr("Hide the advanced settings") : qsTr("Show the advanced settings")
                    onTapped: win.advancedOpen = !win.advancedOpen
                }
                Repeater {
                    model: win.advancedOpen ? win.advancedRows : []
                    delegate: RowLayout {
                        id: advanced
                        required property var modelData
                        objectName: "photoCraftInputRow-" + modelData.name
                        Layout.fillWidth: true
                        spacing: 2 * win.u
                        readonly property string current: {
                            const rows = win.panel ? win.panel.inputs : []
                            const row = rows.find(r => r.name === advanced.modelData.name)
                            return row ? row.current : ""
                        }
                        Text {
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            Layout.preferredWidth: win.labelWidth
                            text: advanced.modelData.label
                            color: win.look.label
                            font.pixelSize: win.look.labelSize
                            wrapMode: Text.Wrap
                            textFormat: Text.PlainText
                        }
                        KitSlider {
                            objectName: "photoCraftInput-" + advanced.modelData.name
                            look: win.look
                            Layout.fillWidth: true
                            from: advanced.modelData.low
                            to: advanced.modelData.high
                            stepSize: 1
                            showValue: true
                            suffix: "%"
                            value: Number(advanced.current)
                            text: advanced.modelData.label
                            enabled: !win.busy
                            onMoved: v => win.panel.setInput(advanced.modelData.name, String(Math.round(v)))
                        }
                    }
                }
                // The Model of an action that runs a diffusion model (Fill, Expand, Create): a list from Fugue, which files fit it and which it can download.
                RowLayout {
                    objectName: "photoCraftModelRow"
                    Layout.fillWidth: true
                    visible: win.advancedOpen && win.hasModel
                    spacing: 2 * win.u
                    Text {
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        Layout.preferredWidth: win.labelWidth
                        text: win.modelInput.label ?? ""
                        color: win.look.label
                        font.pixelSize: win.look.labelSize
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                    ViewButton {
                        objectName: "photoCraftModelButton"
                        Layout.fillWidth: true
                        look: win.look
                        text: win.modelInput.text ?? ""
                        trailingGlyph: "chevron-down"
                        enabled: !win.busy
                        tip: qsTr("Choose the model this action runs")
                        onTapped: win.openModelMenu(this)
                    }
                }
                ViewButton {
                    objectName: "photoCraftModelLibrary"
                    look: win.look
                    visible: win.advancedOpen && win.hasModel
                    flat: true
                    compact: true
                    Layout.alignment: Qt.AlignLeft
                    glyph: "folder"
                    text: qsTr("Model library…")
                    tip: qsTr("Open Fugue's Model library")
                    onTapped: win.openModelLibrary()
                }
            }

            // Where a select action looks: in the selection when there is one, else the whole picture.
            Text {
                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                objectName: "photoCraftScope"
                Layout.fillWidth: true
                visible: win.formShown && win.panel !== null && win.panel.scopeHint !== ""
                text: win.panel ? win.panel.scopeHint : ""
                color: win.look.label
                font.pixelSize: win.look.labelSize
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }

            // 4b. Run on: where the action goes (this computer, a paired or SSH host, a RunPod pod, a cloud service that can run all of it), as Fugue says it
            // (`canvas places`): whether it answers, whether it has the models, what the run costs there and the month's budget. Only when there is a choice.
            ColumnLayout {
                id: placeBox
                objectName: "photoCraftPlace"
                Layout.fillWidth: true
                visible: win.formShown && win.panel !== null && win.panel.places.shown
                spacing: win.u
                RowLayout {
                    Layout.fillWidth: true
                    spacing: 2 * win.u
                    Text {
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        Layout.preferredWidth: win.labelWidth
                        Layout.alignment: Qt.AlignTop
                        text: qsTr("Run on")
                        color: win.look.label
                        font.pixelSize: win.look.labelSize
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                    Choices {
                        objectName: "photoCraftPlaces"
                        Layout.fillWidth: true
                        name: "photoCraftPlace"
                        markCurrent: true
                        options: win.placeRows
                        current: win.panel ? win.panel.places.current : "auto"
                        enabled: !win.busy
                        opacity: enabled ? 1 : 0.6
                        onPicked: value => win.panel.places.select(value)
                    }
                }
                RowLayout {
                    objectName: "photoCraftPlaceRow"
                    Layout.fillWidth: true
                    visible: win.panel !== null && win.panel.places.line !== ""
                    spacing: win.u
                    Glyph {
                        look: win.look
                        name: {
                            const places = win.panel ? win.panel.places : null
                            if (!places)
                                return "server"
                            if (places.tone !== "")
                                return "triangle-alert"
                            return places.kind === "local" ? "monitor" : places.kind === "host" ? "server" : "cloud"
                        }
                        color: win.panel && win.panel.places.tone === "error" ? win.look.error : win.look.text
                        Layout.alignment: Qt.AlignTop
                    }
                    Text {
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        objectName: "photoCraftPlaceLine"
                        Layout.fillWidth: true
                        text: win.panel ? win.panel.places.line : ""
                        color: win.panel && win.panel.places.tone === "error" ? win.look.error : win.look.label
                        font.pixelSize: win.look.labelSize
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                    ViewButton {
                        objectName: "photoCraftPlaceAgain"
                        look: win.look
                        compact: true
                        Layout.alignment: Qt.AlignTop
                        visible: win.panel !== null && win.panel.places.tone === "error"
                        glyph: "refresh-cw"
                        text: qsTr("Check again")
                        tip: qsTr("Ask where this can run again")
                        onTapped: win.panel.places.refresh()
                    }
                }
            }

            RowLayout {
                id: generateRow
                Layout.fillWidth: true
                visible: win.formShown && !win.panel.running && !win.panel.deciding
                spacing: 2 * win.u
                Text {
                    horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                    objectName: "photoCraftBlocker"
                    Layout.fillWidth: true
                    visible: win.panel !== null && !win.panel.canGenerate
                    text: win.panel ? win.panel.blocker : ""
                    color: win.look.label
                    font.pixelSize: win.look.labelSize
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                }
                Item { Layout.fillWidth: true; visible: win.panel !== null && win.panel.canGenerate }
                ViewButton {
                    objectName: "photoCraftGenerate"
                    look: win.look
                    // The surface's one primary follows the state: Start PhotoCraft while PhotoCraft is not running, Generate once it can go.
                    primary: win.panel !== null && win.panel.canGenerate
                    enabled: win.panel !== null && win.panel.canGenerate
                    text: win.panel ? win.panel.places.generateText : qsTr("Generate")
                    tip: win.panel ? win.panel.generateTip : ""
                    onTapped: win.generate()
                }
            }

            // 5. A run is going: the state in words, the newest preview frame, Cancel.
            RowLayout {
                id: runRow
                objectName: "photoCraftRun"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.running
                spacing: 3 * win.u
                Rectangle {
                    Layout.preferredWidth: 32 * win.u
                    Layout.preferredHeight: 32 * win.u
                    radius: win.look.params.cornerWell * win.u
                    color: "transparent"
                    KitWell { look: win.look }
                    Image {
                        objectName: "photoCraftPreview"
                        anchors { fill: parent; margins: win.u }
                        source: win.panel ? win.panel.preview : ""
                        fillMode: Image.PreserveAspectFit
                        cache: false
                        asynchronous: true
                        mirror: false
                        visible: status === Image.Ready
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 2 * win.u
                    Text {
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        objectName: "photoCraftRunWords"
                        Layout.fillWidth: true
                        text: win.panel ? win.panel.runWords : ""
                        color: win.look.text
                        font.pixelSize: win.look.textSize
                        font.features: { "tnum": 1 }
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                        Accessible.role: Accessible.StaticText
                        Accessible.name: text
                    }
                    KitProgress {
                        objectName: "photoCraftProgress"
                        Layout.fillWidth: true
                        look: win.look
                        indeterminate: win.panel !== null && win.panel.progress < 0
                        value: win.panel && win.panel.progress >= 0 ? win.panel.progress : 0
                        text: qsTr("Progress")
                    }
                    ViewButton {
                        objectName: "photoCraftCancel"
                        look: win.look
                        danger: true
                        enabled: win.panel !== null && !win.panel.cancelling
                        text: qsTr("Cancel")
                        tip: qsTr("Stop and leave the picture as it was (Escape)")
                        onTapped: win.panel.cancel()
                    }
                }
            }
            KitNotice {
                objectName: "photoCraftBadLine"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.running && win.panel.problem !== ""
                look: win.look
                tone: "attention"
                title: qsTr("The companion said something Fugue cannot read.")
                body: win.panel ? win.panel.problem : ""
                dismissible: false
                copyText: win.panel ? win.panel.problem : ""
            }

            // 5b. A run with a count above 1 left variations to choose from: one tile each, the shown one marked, a click shows another in PhotoCraft; Keep keeps
            // the shown one, Keep all the whole group, Discard takes them all back. Generate is not offered meanwhile, and Keep is the one primary.
            ColumnLayout {
                id: strip
                objectName: "photoCraftVariationsStrip"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.deciding
                spacing: win.u
                Text {
                    horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                    objectName: "photoCraftVariationsTitle"
                    Layout.fillWidth: true
                    text: win.panel ? (win.panel.settling ? win.panel.settleWords : win.panel.variationsTitle) : ""
                    color: win.look.text
                    font.pixelSize: win.look.textSize
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    Accessible.role: Accessible.StaticText
                    Accessible.name: text
                }
                RowLayout {
                    id: tiles
                    Layout.fillWidth: true
                    spacing: win.u
                    Repeater {
                        model: win.variationRows
                        delegate: Item {
                            id: tile
                            required property var modelData
                            objectName: "photoCraftVariation-" + modelData.index
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            Layout.preferredHeight: width
                            Layout.maximumHeight: 24 * win.u
                            opacity: win.panel !== null && win.panel.settling ? 0.6 : 1
                            activeFocusOnTab: true
                            Accessible.role: Accessible.Button
                            Accessible.name: tile.modelData.name
                            Accessible.onPressAction: tile.pick()
                            function pick() { if (win.panel && !win.panel.settling) win.panel.pickVariation(tile.modelData.index) }
                            Keys.onReturnPressed: event => KitKeys.press(event, () => tile.pick())
                            Keys.onEnterPressed: event => KitKeys.press(event, () => tile.pick())
                            Keys.onSpacePressed: event => KitKeys.press(event, () => tile.pick())
                            KitWell { look: win.look }
                            Image {
                                objectName: "photoCraftVariationPicture-" + tile.modelData.index
                                anchors { fill: parent; margins: win.u }
                                source: tile.modelData.preview
                                fillMode: Image.PreserveAspectFit
                                cache: false
                                asynchronous: true
                                mirror: false
                                visible: status === Image.Ready
                            }
                            Text { // its number: the only picture of a variation the companion could not make
                                anchors { left: parent.left; bottom: parent.bottom; margins: 2 * win.u }
                                text: tile.modelData.text
                                color: win.look.text
                                font.pixelSize: win.look.labelSize
                                font.features: { "tnum": 1 }
                                textFormat: Text.PlainText
                            }
                            Rectangle { // the shown one is marked: a ring in the text colour (the accent is Keep's), a hair on the others
                                anchors.fill: parent
                                radius: win.look.params.cornerWell * win.u
                                color: "transparent"
                                border.width: tile.modelData.shown ? 2 : 0
                                border.color: win.look.text
                            }
                            Rectangle { // keyboard focus, the accent's ring as the buttons have it
                                anchors { fill: parent; margins: -1 }
                                radius: win.look.params.cornerWell * win.u
                                color: "transparent"
                                border.width: 2
                                border.color: win.look.accent
                                visible: tile.activeFocus && FocusInput.keyboard
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                hoverEnabled: true
                                onClicked: tile.pick()
                            }
                            ToolTip.visible: tipArea.containsMouse && tile.modelData.tip !== ""
                            ToolTip.text: tile.modelData.tip
                            HoverHandler { id: tipArea; readonly property bool containsMouse: hovered }
                        }
                    }
                }
                KitNotice {
                    objectName: "photoCraftVariationsProblem"
                    Layout.fillWidth: true
                    visible: win.panel !== null && win.panel.variationsProblem !== ""
                    look: win.look
                    tone: "error"
                    title: win.panel ? win.panel.variationsProblem : ""
                    dismissible: false
                    copyText: win.panel ? win.panel.variationsProblem : ""
                }
                RowLayout {
                    Layout.fillWidth: true
                    spacing: 2 * win.u
                    enabled: win.panel !== null && !win.panel.settling
                    ViewButton {
                        objectName: "photoCraftDiscard"
                        look: win.look
                        danger: true
                        text: qsTr("Discard")
                        tip: qsTr("Take all the variations back: the picture is as it was")
                        onTapped: win.panel.discardVariations()
                    }
                    Item { Layout.fillWidth: true }
                    ViewButton {
                        objectName: "photoCraftKeepAll"
                        look: win.look
                        text: qsTr("Keep all")
                        tip: qsTr("Keep every variation as a group of layers")
                        onTapped: win.panel.keepAllVariations()
                    }
                    ViewButton {
                        objectName: "photoCraftKeep"
                        look: win.look
                        primary: true
                        text: qsTr("Keep")
                        tip: qsTr("Keep the shown variation as one layer")
                        onTapped: win.panel.keepVariation()
                    }
                }
            }

            // 6. The last result.
            KitNotice {
                id: result
                objectName: "photoCraftResult"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.resultKind !== ""
                look: win.look
                tone: win.panel ? (win.panel.resultKind === "done" ? "success" : win.panel.resultKind === "failed" ? "error" : "neutral") : "neutral"
                title: win.panel ? win.panel.resultText : ""
                dismissible: false
                copyText: win.panel && win.panel.resultKind === "failed" ? win.panel.resultText : ""
                actions: win.panel !== null && win.panel.savedTo !== "" ? showFile : null
            }
            Component {
                id: showFile
                ViewButton {
                    objectName: "photoCraftShowFile"
                    look: win.look
                    compact: true
                    glyph: "folder"
                    text: qsTr("Show file")
                    tip: win.panel ? win.panel.savedTo : ""
                    onTapped: win.panel.showSavedFile()
                }
            }

            // What Fugue's own store says (a download that failed, a notice the main window would show in its banner).
            KitNotice {
                objectName: "photoCraftNotice"
                Layout.fillWidth: true
                visible: App.workflows.notice.length > 0
                look: win.look
                tone: "neutral"
                title: App.workflows.notice
                copyText: App.workflows.notice
                onDismissed: App.workflows.dismissNotice()
            }
        }
    }

    function generate() {
        if (win.panel && win.panel.canGenerate)
            win.panel.generate()
    }
    // The prompt has the keyboard when the window comes up.
    onVisibleChanged: if (visible) Qt.callLater(prompt.focusEdit)
}
