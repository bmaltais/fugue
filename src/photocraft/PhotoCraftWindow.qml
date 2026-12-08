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
import "../menu"
import "../kit/KitKeys.js" as KitKeys

// Fugue beside PhotoCraft (#847, docs/photocraft-panel.md): a compact window that runs the companion (`fugue-photocraft`) and shows what it
// says. Everything it shows is PhotoCraftPanel's (photocraft/photocraft_panel.h): the document, the action picker, the models, the run's
// words, the last result. This file draws that and sends what the person does: Start PhotoCraft, a choice of action, Get ready, Generate
// (Enter in the prompt), Cancel (Escape). The form follows the chosen action's row of the companion's list and holds no branch per action:
// the prompt, the seed and one chooser for each input show or not as the row says.
//
// The look is PhotoCraft's own, not Fugue's (owner, 2026-12-08; the spec is workbench fugue-photocraft/panel-ux-spec.md): PhotoCraftTheme's
// colours, sizes and Inter, a tool palette that reads as part of PhotoCraft beside it. Every other window keeps the Omarchy theme.
//
// The frame (spec 4.1): 290 px wide (PhotoCraft's dock column) and at least as tall as the review of the variations needs, taller when the
// form with its Options needs it (up to the screen), its least and most size always equal, so sway and Hyprland float it with no window
// rule; top to bottom a header (the
// mark, "Fugue", a dot for the link and the document's caption, ⋯), the body that scrolls (the only part whose content changes), at most
// one message (`message`: error, then blocker, then download, then place), and the footer pinned at the bottom with the one primary at its
// end in every state (Start PhotoCraft, Generate, Cancel, Keep). Its title is a fixed English one, "Fugue PhotoCraft", for a window rule.
//
// Made by `fugue photocraft` (main.cpp, alone: closing it ends the program) and by File > PhotoCraft panel… of the full window (Main.qml,
// kept, a transient child of it as Settings is).
//
// Keys (the main window's shortcuts are not active here, as in Settings: `ownKeys`; spec 4.5): Enter in the prompt runs the primary, Shift+Enter
// is a new line; Up and Down in the prompt walk the earlier prompts (the task bar's own history); Ctrl+1, 2 and 3 choose Fill, Remove and
// Expand, Ctrl+4 opens More; Escape cancels a run that is going and otherwise does nothing, it never closes the window; Ctrl+W closes it,
// Ctrl+Q quits. Tab walks the action bar, More, the prompt, the rows, the Options header and its rows, then the footer.
ApplicationWindow {
    id: win
    objectName: "photoCraftWindow"

    readonly property PhotoCraftPanel panel: App.photoCraft
    PhotoCraftTheme {
        id: theme
        textSize: App.theme.textSize
        systemDark: App.theme.systemDark
    }
    readonly property PhotoCraftTheme craft: theme
    readonly property CanvasLook look: theme.look
    readonly property var c: theme.colors
    readonly property var s: theme.sizes
    property bool ownKeys: true // no shortcut of another window fires here (modal_guard.h)

    readonly property real pad: s.padRegular
    // One label column for every action, so the choosers never move sideways (spec 4.1: 88 px at text size 12).
    readonly property real labelWidth: Math.round(88 * App.theme.textSize / 12)
    property real availableHeight: Screen.desktopAvailableHeight > 0 ? Screen.desktopAvailableHeight : 900 // a test sets a small screen
    readonly property real footerHeight: s.button + 2 * pad
    // The least height fits the review whole (spec 4.4 Variations: the action bar, which is shown and its seed, the large picture, the tiles
    // with their rings, what was asked), about 380 px at text size 12: the run, the review, the question and the problems fit in it.
    readonly property real previewHeight: (s.dockColumn - 2 - 2 * pad) * 154 / 274
    readonly property real chromeHeight: 2 + s.panelHeader + 1 + 1 + footerHeight // the border, the header and the footer with their rules
    readonly property real defaultHeight: Math.ceil(chromeHeight + 2 * pad + s.control + s.gapSection
                                                    + s.bodyLine + s.gapStack + previewHeight + s.gapStack
                                                    + Math.round(48 * App.theme.textSize / 12) + 8 + s.gapStack + s.captionLine)
    // The window grows down to the form rather than hide Options behind a scroll (owner, 2026-12-08): the action bar and the form as they are,
    // Options open or closed. The form keeps its height while a run, the variations or a question have the body, so the window changes size
    // only when Options open or close or the action has more rows. The message takes its room from the body. Past the screen, the body scrolls.
    readonly property real formHeight: formShown ? Math.ceil(chromeHeight + 2 * pad + (picker.visible ? picker.height + s.gapSection : 0)
                                                             + form.implicitHeight) : 0
    readonly property int frameHeight: Math.round(Math.min(availableHeight - 48, Math.max(defaultHeight, formHeight)))
    width: Math.round(s.dockColumn)
    minimumWidth: width
    maximumWidth: width
    // Min and max move with the height, together: a tiling compositor floats only a window whose least and most size are equal.
    height: frameHeight
    minimumHeight: frameHeight
    maximumHeight: frameHeight
    Component.onCompleted: {
        if (win.panel)
            win.panel.active = win.shown
        Qt.callLater(prompt.focusEdit)
    }

    title: "Fugue PhotoCraft"
    color: roundedCard ? "transparent" : c.surfacePanel
    font.family: craft.font
    font.pixelSize: Math.round(s.bodySize)
    visible: true

    Material.theme: craft.light ? Material.Light : Material.Dark
    Material.accent: c.accentSolid
    Material.background: c.surfacePanel
    Material.foreground: c.textNormal

    readonly property bool roundedCard: GraphicsInfo.api !== GraphicsInfo.Software
    readonly property real cardRadius: roundedCard ? s.radiusWindow : 0

    KitOverlayMirror { window: win }
    // Every tooltip takes the look of its own window (ToolTipStyle.shownLook): PhotoCraft's here, Fugue's in the others.
    ToolTipStyle { id: tipStyle; look: App.theme.look; windowWidth: win.width }
    // No tooltip over an open menu of the panel (spec 4.2): the engine's one tooltip is hidden while one is open, for this window's controls
    // only. A menu stays open when the pointer goes to another window (it closes on a press in its own), and that window's tips still show.
    property int menusOpen: 0
    Binding {
        target: tipStyle.tip
        property: "opacity"
        value: 0
        when: win.menusOpen > 0 && tipStyle.tip.parent !== null && tipStyle.tip.parent.Window.window === win
    }

    // The poll runs only while the window is on screen.
    readonly property bool shown: visible && visibility !== Window.Minimized
    onShownChanged: if (win.panel) win.panel.active = win.shown
    // A run that ends while this window has not the keyboard is also told in PhotoCraft (a notice there).
    Binding {
        target: win.panel
        property: "focused"
        value: win.active
        when: win.panel !== null
    }
    // Asked again (File > PhotoCraft panel…), or by a door in PhotoCraft (Fugue…, or an action that cannot run from there now: #847 slice 4),
    // the window comes forward, in both ways it is made. Wayland has no raise: activating is what brings it forward there.
    function comeForward() {
        if (!win.visible || win.visibility === Window.Minimized)
            win.showNormal()
        if (Qt.platform.pluginName === "xcb")
            win.raise()
        win.requestActivate()
    }
    Connections {
        target: win.panel
        function onRaiseRequested() { win.comeForward() }
    }

    // The choosers are rebuilt only when what they list changes, not at each change of the panel (a keystroke in the prompt, a status).
    readonly property string actionRowsKey: win.panel ? JSON.stringify(win.panel.actionOptions) : "[]"
    readonly property var actionRows: JSON.parse(actionRowsKey)
    readonly property string inputRowsKey: win.panel ? JSON.stringify(win.panel.inputs.map(row => ({name: row.name, label: row.label, options: row.options, numeric: row.numeric, percent: row.percent, low: row.low, high: row.high, advanced: row.advanced, file: row.file}))) : "[]"
    readonly property var allInputRows: JSON.parse(inputRowsKey)
    readonly property var inputRows: allInputRows.filter(row => !row.advanced) // the choosers
    readonly property var advancedRows: allInputRows.filter(row => row.advanced) // under Options
    // Expand's sides are arrows (spec 4.3): icons need no translation, and four of them fit the row.
    readonly property var choiceGlyphs: ({side: {left: "arrow-left", right: "arrow-right", top: "arrow-up", bottom: "arrow-down"}})
    // The action bar (spec 4.3): Fill, Remove and Expand are segments of their own, the rest are in More, grouped.
    readonly property var barActions: actionRows.filter(row => row.group === "bar")
    readonly property var menuActions: actionRows.filter(row => row.group !== "bar")
    readonly property var chosenAction: actionRows.find(row => win.panel && row.value === win.panel.action) ?? null
    readonly property bool menuActionChosen: chosenAction !== null && chosenAction.group !== "bar"
    function chooseBarAction(index) {
        if (index >= 0 && index < win.barActions.length && !win.busy && !win.asking) // Ctrl+1–3 too: a question is for the action asked about
            win.panel.selectAction(win.barActions[index].value)
    }
    function openActionMenu() {
        if (win.busy || win.asking || win.menuActions.length === 0)
            return
        const entries = []
        for (const group of [{name: "make", text: qsTr("Make")}, {name: "select", text: qsTr("Select")}, {name: "picture", text: qsTr("Whole picture")},
                             {name: "own", text: qsTr("Your workflows")}]) { // the person's own templates (slice 5 D5)
            const rows = win.menuActions.filter(row => row.group === group.name)
            if (rows.length === 0)
                continue
            entries.push({text: group.text, heading: true, enabled: false})
            for (const row of rows)
                entries.push({text: row.text, glyph: row.glyph, value: row.value, checked: win.panel.action === row.value})
        }
        win.openList(moreSegment, "photoCraftActionMenu", entries, value => win.panel.selectAction(value), Math.round(column.width * 0.66))
    }
    // Every list the panel opens (a shape, the Model, Run on, ⋯): the canvas task bar's menu, in this window's look, below its anchor.
    Component {
        id: listComponent
        WidgetMenu {
            look: win.look
            parent: Overlay.overlay
            onClosed: destroy()
        }
    }
    // `wide`: a list wider than its anchor (the More menu under its quarter segment), its end on the anchor's end.
    function openList(anchor, name, entries, picked, wide = 0) {
        const width = Math.max(anchor.width, wide)
        const at = anchor.mapToItem(Overlay.overlay, LayoutMirroring.enabled ? 0 : anchor.width - width, anchor.height)
        const menu = listComponent.createObject(win, {wantX: at.x, wantY: at.y, anchorWidth: width, anchorHeight: anchor.height, entries: entries,
                                                      searchable: entries.length >= 10}) as WidgetMenu
        menu.objectName = name
        menu.picked.connect(picked)
        win.menusOpen += 1
        menu.closed.connect(() => { win.menusOpen -= 1 })
        menu.open()
    }
    // The Model of the chosen action (Fill, Expand, Create), under the Advanced fold: what the panel says of it, and the list it opens (Fugue's).
    readonly property var modelInput: win.panel ? win.panel.modelInput : ({})
    readonly property bool hasModel: win.modelInput.name !== undefined
    // The Model's list: the action's own and the files that are here, then what Fugue's catalog has of the same family that is not here yet (choosing
    // one is the choice, and the message says what it needs, with Get ready: nothing is fetched until then). The folders are read again first.
    function openModelMenu(button) {
        win.panel.readinessChanged()
        const rows = win.panel.modelChoices()
        const entries = []
        for (const row of rows.filter(r => r.here || r.own))
            entries.push({text: row.own ? qsTr("%1 (default)").arg(row.title) : row.title, detail: row.detail, tip: row.file ?? "", value: row.value, checked: row.checked})
        const more = rows.filter(r => !r.here && !r.own)
        if (more.length > 0)
            entries.push({text: qsTr("Not on this computer"), heading: true, enabled: false})
        for (const row of more)
            entries.push({text: row.title, detail: row.detail, note: row.note, tip: row.file ?? "", value: row.value, checked: row.checked})
        win.openList(button, "photoCraftModelMenu", entries, value => win.panel.setInput(win.modelInput.name, value))
    }
    // ⋯: PhotoCraft's version and Fugue's own Model library.
    function openMoreMenu(button) {
        const entries = []
        if (win.panel && win.panel.version !== "")
            entries.push({text: qsTr("PhotoCraft %1").arg(win.panel.version), heading: true, enabled: false})
        entries.push({text: qsTr("Model library…"), value: "library"})
        win.openList(button, "photoCraftMoreMenu", entries, value => { if (value === "library") win.openModelLibrary() })
    }
    // One input's row (the form's choosers and the rows under Options): a label, then by kind a slider (a whole number, in percent where it is
    // one), a picture file (its name, Choose… and ×: an own workflow's reference, slice 5 D8), or the choices (segments, or a list when they do
    // not fit side by side: Expand's seven shapes, Create's Square, Landscape, Portrait).
    Component {
        id: inputRow
        RowLayout {
            id: row
            required property var modelData
            objectName: "photoCraftInputRow-" + modelData.name
            Layout.fillWidth: true
            spacing: 0
            readonly property var live: (win.panel ? win.panel.inputs : []).find(r => r.name === row.modelData.name) ?? ({})
            readonly property string current: row.live.current ?? ""
            readonly property bool choices: !row.modelData.numeric && !row.modelData.file
            readonly property bool listed: row.choices && (row.modelData.options.length > 4 || segments.implicitWidth > column.width - win.labelWidth)
            readonly property var picked: row.modelData.options.find(o => o.value === row.current)
            PhotoCraftLabel { craft: win.craft; text: row.modelData.label; column: win.labelWidth }
            KitSlider {
                objectName: "photoCraftInput-" + row.modelData.name
                visible: row.modelData.numeric
                look: win.look
                // The kit slider is as wide as its rail says: the rail takes what the label column and the value leave of the body's width. Not the
                // form's: the slider sets the form's least width, so a form once wider (a compositor that sized the window wider for a moment)
                // would hold itself open past the window's edge.
                railWidth: Math.max(10 * win.look.unit, column.width - win.labelWidth - endWidth - win.look.unit)
                from: row.modelData.low
                to: row.modelData.high
                stepSize: 1
                showValue: true
                suffix: row.modelData.percent ? "%" : ""
                value: Number(row.current)
                text: row.modelData.label
                enabled: !win.busy
                onMoved: v => win.panel.setInput(row.modelData.name, String(Math.round(v)))
            }
            Text {
                objectName: "photoCraftInputFile-" + row.modelData.name
                visible: row.modelData.file
                Layout.fillWidth: true
                text: row.live.fileName ? row.live.fileName : qsTr("None")
                elide: Text.ElideMiddle
                font.family: win.craft.font
                font.pixelSize: Math.round(win.s.bodySize)
                color: row.live.missing ? win.c.statusBadSolid : row.live.fileName ? win.c.textNormal : win.c.textFaint
                textFormat: Text.PlainText
                Accessible.role: Accessible.StaticText
                Accessible.name: row.modelData.label + ": " + text
                HoverHandler { id: fileHover }
                ToolTip.visible: fileHover.hovered && row.current !== ""
                ToolTip.text: row.current
                ToolTip.delay: 600
            }
            PhotoCraftButton {
                objectName: "photoCraftInputChoose-" + row.modelData.name
                visible: row.modelData.file
                craft: win.craft
                kind: "ghost"
                text: qsTr("Choose…")
                tip: qsTr("Choose a picture file")
                enabled: !win.busy
                onTapped: picker.active = true
            }
            PhotoCraftButton {
                objectName: "photoCraftInputClear-" + row.modelData.name
                visible: row.modelData.file && row.current !== ""
                craft: win.craft
                kind: "icon"
                glyph: "x"
                tip: qsTr("No picture")
                enabled: !win.busy
                onTapped: win.panel.setInput(row.modelData.name, "")
            }
            // Made when Choose… is pressed, and gone when it answers: only a file row has one.
            Loader {
                id: picker
                active: false
                sourceComponent: FilePicker {
                    objectName: "photoCraftInputPicker-" + row.modelData.name
                    title: row.modelData.label
                    fileMode: PortalFileDialog.OpenFile
                    nameFilters: [qsTr("Pictures (*.png *.jpg *.jpeg *.webp *.bmp *.gif)"), qsTr("All files (*)")]
                    onAccepted: { win.panel.setInput(row.modelData.name, String(selectedFile)); Qt.callLater(() => { picker.active = false }) }
                    onRejected: Qt.callLater(() => { picker.active = false })
                    Component.onCompleted: open()
                }
            }
            PhotoCraftSelect {
                id: listButton
                objectName: "photoCraftInputMenuButton-" + row.modelData.name
                craft: win.craft
                visible: row.listed
                Layout.fillWidth: true
                text: row.picked ? row.picked.text : ""
                tip: row.modelData.label
                enabled: !win.busy
                onTapped: win.openList(listButton, "photoCraftInputMenu-" + row.modelData.name,
                                       row.modelData.options.map(o => ({text: o.text, value: o.value, checked: o.value === row.current})),
                                       value => win.panel.setInput(row.modelData.name, value))
            }
            PhotoCraftSegmented {
                id: segments
                objectName: "photoCraftInput-" + row.modelData.name
                craft: win.craft
                visible: row.choices && !row.listed
                Layout.fillWidth: true
                options: row.modelData.options.map(o => o.text)
                glyphs: row.modelData.options.map(o => (win.choiceGlyphs[row.modelData.name] ?? {})[o.value] ?? "")
                optionNames: row.modelData.options.map(o => "photoCraftInput-" + row.modelData.name + "-" + o.value)
                currentIndex: Math.max(0, row.modelData.options.findIndex(o => o.value === row.current))
                text: row.modelData.label
                enabled: !win.busy
                onMoved: index => win.panel.setInput(row.modelData.name, row.modelData.options[index].value)
            }
        }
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
    readonly property var placeChosen: placeRows.find(row => win.panel && row.value === win.panel.places.current) ?? null
    // The strip of the variations that wait for a choice: rebuilt when what it lists changes (a pick moves the mark).
    readonly property string variationRowsKey: win.panel ? JSON.stringify(win.panel.variationRows) : "[]"
    readonly property var variationRows: JSON.parse(variationRowsKey)
    // The form waits while a run goes and while variations wait for a choice.
    readonly property bool busy: win.panel !== null && (win.panel.running || win.panel.deciding)
    // The question a run waits on (a budget, sending the picture off this computer, a host's own file): a sheet that takes the body's place
    // (spec 4.4), asked again at every run. Cancel has the focus and Enter does nothing on it: a stray key never spends or sends.
    readonly property var question: win.panel ? win.panel.places.question : ({})
    readonly property bool asking: (win.question.lines ?? []).length > 0
    onAskingChanged: Qt.callLater(() => { if (win.asking) sheetCancel.forceActiveFocus(); else win.focusPrompt() })
    readonly property string phase: win.panel ? win.panel.phase : "checking"
    readonly property bool problemPhase: phase === "unavailable" || phase === "not-running" || phase === "starting"
    // The form has something to run on: PhotoCraft has answered, and its list of actions is read.
    readonly property bool formShown: win.panel !== null && win.panel.actionsKind === "ready" && !problemPhase && phase !== "checking"
    readonly property bool modelsSay: win.panel !== null && win.panel.modelsKind !== "unknown" && win.panel.modelsKind !== "ready"

    // The one message (spec 4.4): an error first, then why the primary cannot go, then the models to download, then where it runs. Each says
    // a thing once: a blocker the models or the place say better is theirs, and the prompt's own words are its placeholder's. Its objectName
    // is the source's (photoCraftResult, photoCraftBlocker, ...), so a test or a tool reads it by what it is.
    readonly property var message: {
        const p = win.panel
        if (!p)
            return null
        if (win.asking)
            return null // the sheet is the whole question
        if (p.resultKind === "failed") // one line in plain words; the machine's words are the Details'
            return {name: "photoCraftFailure", tone: "bad", text: p.failureLine, details: p.failureDetails,
                    action: p.savedTo !== "" ? "showFile" : "", dismiss: () => p.dismissResult()}
        if (p.deciding && p.variationsProblem !== "")
            return win.said("photoCraftVariationsProblem", "bad", p.variationsProblem, qsTr("Fugue could not do that to the variations."))
        if (p.running && p.problem !== "")
            return {name: "photoCraftBadLine", tone: "bad", text: qsTr("The companion said something Fugue cannot read."), details: p.problem}
        if (!win.problemPhase && win.phase !== "checking" && (p.actionsKind === "failed" || p.actionsKind === "none"))
            return {name: "photoCraftActionsProblem", tone: "warn", details: p.actionsKind === "failed" ? p.actionsProblem : "",
                    text: p.actionsKind === "failed" ? qsTr("Fugue could not read what the companion can do.") : p.actionsProblem,
                    action: p.actionsKind === "failed" ? "actionsAgain" : ""}
        if (App.workflows.notice.length > 0)
            return {name: "photoCraftNotice", tone: "info", text: App.workflows.notice, dismiss: () => App.workflows.dismissNotice()}
        if (p.doorsProblem !== "") // a companion without `doors`: no Fugue rows in PhotoCraft's Filter menu
            return {name: "photoCraftDoorsProblem", tone: "warn", text: p.doorsProblem, dismiss: () => p.dismissDoorsProblem()}
        if (!win.formShown || p.running || p.deciding || win.phase === "finished")
            return null
        if (p.places.shown && p.places.tone === "error") // "gx10 is not answering." and the reason Fugue gives (a URL, an error) under Details
            return Object.assign(win.said("photoCraftPlaceLine", "bad", p.places.line, qsTr("The place this runs on is not answering.")), {action: "placeAgain"})
        const promptsOwn = win.phase === "ready" && p.showsPrompt && p.prompt.trim() === "" && !win.modelsSay
        if (!p.canGenerate && !win.modelsSay && !promptsOwn)
            return {name: "photoCraftBlocker", tone: "info", text: p.blocker}
        if (win.modelsSay)
            return {name: "photoCraftModelsText", tone: p.modelsKind === "broken" ? "warn" : "info", text: p.modelsText} // Download is the primary
        if (p.places.shown && p.places.line !== "")
            return {name: "photoCraftPlaceLine", tone: "info", text: p.places.line}
        return null
    }
    // A reason as a message: its first sentence when that is plain words, the rest under Details (PhotoCraftPanel::reasonWords); a reason
    // that is a machine's from its first word is said by `fallback` instead.
    function said(name, tone, reason, fallback) {
        const words = win.panel.reasonWords(reason)
        return {name: name, tone: tone, text: words.line !== "" ? words.line : fallback, details: words.details}
    }
    readonly property var messageActions: ({
        showFile: {name: "photoCraftShowFile", text: qsTr("Show file"), glyph: "folder", tip: win.panel ? win.panel.savedTo : "", run: () => win.panel.showSavedFile()},
        actionsAgain: {name: "photoCraftActionsAgain", text: qsTr("Try again"), glyph: "refresh-cw", tip: qsTr("Read what the companion can do again"), run: () => win.panel.refreshActions()},
        placeAgain: {name: "photoCraftPlaceAgain", text: qsTr("Check again"), glyph: "refresh-cw", tip: qsTr("Ask where this can run again"), run: () => win.panel.places.refresh()}
    })

    // The frame: PhotoCraft's floating surface (its panel fill, a 1 px border, the window's corner).
    Rectangle {
        anchors.fill: parent
        radius: win.cardRadius
        color: win.c.surfacePanel
        border.width: 1
        border.color: win.c.lineBorder
    }

    FocusScope {
        id: keys
        anchors { fill: parent; margins: 1 }
        focus: true
        Keys.onEscapePressed: event => {
            // Cancel a run that is going, or the question's run, and nothing else: Escape never closes this window.
            if (win.asking)
                win.panel.places.answer(false)
            else if (win.panel && win.panel.running)
                win.panel.cancel()
            event.accepted = true
        }
        Keys.onPressed: event => {
            if (win.panel && win.panel.deciding && !win.panel.settling && win.chooseByKey(event)) {
                event.accepted = true
                return
            }
            if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_W) {
                win.close()
            } else if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_Q) {
                App.commands.trigger("app.quit")
            } else if (event.modifiers === Qt.ControlModifier && event.key >= Qt.Key_1 && event.key <= Qt.Key_3 && win.formShown) {
                win.chooseBarAction(event.key - Qt.Key_1) // Fill, Remove, Expand
            } else if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_4 && win.formShown) {
                win.openActionMenu()
            } else {
                return
            }
            event.accepted = true
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 0
            LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
            LayoutMirroring.childrenInherit: true

            // The header: the mark, the name, the link's dot and the document, ⋯.
            Rectangle {
                objectName: "photoCraftHeader"
                Layout.fillWidth: true
                Layout.preferredHeight: win.s.panelHeader
                color: win.c.surfaceBackground
                topLeftRadius: win.cardRadius - 1
                topRightRadius: win.cardRadius - 1
                RowLayout {
                    anchors { fill: parent; leftMargin: win.pad; rightMargin: win.s.gapInline }
                    spacing: win.s.gapStack
                    Text {
                        text: win.look.glyph("sparkles")
                        font.family: win.look.iconFont
                        textFormat: Text.PlainText
                        font.pixelSize: Math.round(win.s.iconMd)
                        color: win.c.accentSolid
                    }
                    Text {
                        text: "Fugue" // the program's name, never translated
                        font.family: win.craft.font
                        font.pixelSize: Math.round(win.s.titleSize)
                        font.weight: Font.DemiBold
                        color: win.c.textNormal
                        textFormat: Text.PlainText
                    }
                    // The project the panel works in, as the full window's project chip says it (spec 1.4.2): `fugue photocraft` opens in the
                    // last-used project, whose workflows are the ones under Your workflows. Not shown in the Default, as the chip; a long name
                    // is elided at a quarter of the window's width, whole in the tooltip, so it never widens the fixed window.
                    Text {
                        id: projectLabel
                        objectName: "photoCraftProject"
                        visible: App.projects !== null && App.projects.indicatorShown
                        text: visible ? App.projects.indicator : ""
                        Layout.maximumWidth: Math.round(win.width / 4)
                        elide: Text.ElideRight
                        font.family: win.craft.font
                        font.pixelSize: Math.round(win.s.captionSize)
                        color: win.c.textMuted
                        textFormat: Text.PlainText
                        readonly property string tip: qsTr("Project: %1. Your workflows come from it.").arg(text)
                        Accessible.role: Accessible.StaticText
                        Accessible.name: qsTr("Project: %1").arg(text)
                        HoverHandler { id: projectHover }
                        PhotoCraftTipRule { id: projectTipRule; text: projectLabel.tip; hovered: projectHover.hovered && projectLabel.visible }
                        ToolTip.visible: projectTipRule.shown
                        ToolTip.delay: win.craft.look.tooltipDelay
                        ToolTip.text: projectLabel.tip
                    }
                    Rectangle { // the link to PhotoCraft: green when it answers, amber while it is not running, red when it cannot be reached
                        objectName: "photoCraftLinkDot"
                        Layout.leftMargin: win.s.gapInline
                        implicitWidth: Math.round(6 * App.theme.textSize / 12)
                        implicitHeight: implicitWidth
                        radius: width / 2
                        color: win.phase === "unavailable" ? win.c.statusBadSolid
                             : win.problemPhase ? win.c.statusWarnSolid
                             : win.phase === "checking" ? win.c.textDisabled : win.c.statusGoodSolid
                    }
                    Text {
                        objectName: "photoCraftStatus"
                        Layout.fillWidth: true
                        text: win.panel ? win.panel.documentLine : ""
                        elide: Text.ElideMiddle
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        font.family: win.craft.font
                        font.pixelSize: Math.round(win.s.captionSize)
                        color: win.c.textFaint
                        textFormat: Text.PlainText
                        Accessible.role: Accessible.StaticText
                        Accessible.name: text
                    }
                    PhotoCraftButton {
                        id: moreButton
                        objectName: "photoCraftMore"
                        craft: win.craft
                        kind: "icon"
                        glyph: "ellipsis"
                        tip: qsTr("More")
                        onTapped: win.openMoreMenu(moreButton)
                    }
                }
            }
            Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: win.c.lineDivider }

            // The body: the only part whose content changes. It scrolls when it is taller than the room left.
            Flickable {
                id: body
                objectName: "photoCraftBody"
                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: width
                contentHeight: column.implicitHeight + 2 * win.pad
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                interactive: contentHeight > height
                // Present whenever the body can scroll (owner's test, 2026-12-08: Run on was under a bar too faint to see): PhotoCraft's
                // thin bar, its thumb strong and its track shown at rest.
                ScrollBar.vertical: FugueScrollBar { look: win.look; restAlpha: win.look.params.thumbHover; trackAtRest: 0.4 }
                // A run and the variations strip are at the top of the body: bring them into view when they start.
                readonly property bool live: win.panel !== null && (win.panel.running || win.panel.deciding)
                onLiveChanged: if (live) contentY = 0
                // Options the person opens come into view whole, Run on included, when the window is at the screen's height and the body
                // scrolls: they are the body's last section, so the body scrolls to its end, never past the rule above Options. It follows the
                // rows as they appear and the window as it grows (back to the top when the window fits them), until the person scrolls.
                property bool revealing: false
                property bool placing: false
                function revealOptions() {
                    if (!revealing)
                        return
                    const top = column.y + optionsRule.mapToItem(column, 0, 0).y
                    placing = true
                    contentY = Math.max(0, Math.min(top, contentHeight - height))
                    placing = false
                }
                onContentHeightChanged: revealOptions()
                onHeightChanged: revealOptions()
                onContentYChanged: if (!placing) revealing = false

                ColumnLayout {
                    id: column
                    x: win.pad
                    y: win.pad
                    width: body.width - 2 * win.pad
                    spacing: win.s.gapSection

                    // While PhotoCraft cannot be used: why, and what to do, centred (the button is the footer's: Start PhotoCraft, Check again or
                    // Try again), and what a machine said under Details.
                    ColumnLayout {
                        objectName: "photoCraftProblem"
                        Layout.fillWidth: true
                        Layout.topMargin: 3 * win.s.gapSection
                        visible: win.problemPhase || win.phase === "checking"
                        spacing: win.s.gapStack
                        Text {
                            Layout.alignment: Qt.AlignHCenter
                            text: win.look.glyph(win.phase === "unavailable" ? "circle-x" : win.phase === "checking" || win.phase === "starting" ? "loader-circle"
                                                 : win.panel && win.panel.canStart ? "unplug" : "triangle-alert")
                            font.family: win.look.iconFont
                            textFormat: Text.PlainText
                            font.pixelSize: Math.round(win.s.iconMd * 1.5)
                            color: win.c.textFaint
                        }
                        Text {
                            objectName: "photoCraftProblemTitle"
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignHCenter
                            text: win.panel ? win.panel.statusLine : ""
                            wrapMode: Text.Wrap
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.titleSize)
                            font.weight: Font.DemiBold
                            color: win.c.textNormal
                            textFormat: Text.PlainText
                        }
                        Text {
                            objectName: "photoCraftProblemBody"
                            Layout.fillWidth: true
                            visible: text !== ""
                            horizontalAlignment: Text.AlignHCenter
                            text: win.panel ? win.panel.statusHint : ""
                            wrapMode: Text.Wrap
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.bodySize)
                            color: win.c.textMuted
                            textFormat: Text.PlainText
                        }
                        PhotoCraftDetails {
                            objectName: "photoCraftProblemDetails"
                            Layout.fillWidth: true
                            craft: win.craft
                            text: win.panel ? win.panel.statusDetails : ""
                        }
                    }

                    // The action bar (spec 4.3): Fill, Remove and Expand as segments, a radio group with one tab stop; More, a menu button, holds
                    // the rest and shows the one chosen from it by its glyph ("✂ ▾"). Four equal segments, 4 apart, unless More's word needs
                    // more room (a larger text size): then More is as wide as it with the chevron, and the bar's segments share the rest.
                    RowLayout {
                        id: picker
                        objectName: "photoCraftActions"
                        Layout.fillWidth: true
                        visible: win.formShown && win.actionRows.length > 1
                        spacing: win.s.gapInline
                        enabled: !win.busy && !win.asking
                        readonly property int slots: win.barActions.length + (win.menuActions.length > 0 ? 1 : 0)
                        // One quarter each, from the body's width (not the row's own: that would lay it out again and again).
                        readonly property real slot: (column.width - (slots - 1) * win.s.gapInline) / Math.max(1, slots)
                        readonly property real moreWidth: moreSegment.visible ? Math.max(slot, moreSegment.fullWidth) : 0
                        PhotoCraftSegmented {
                            objectName: "photoCraftActionBar"
                            craft: win.craft
                            visible: win.barActions.length > 0
                            Layout.preferredWidth: column.width - (moreSegment.visible ? picker.moreWidth + win.s.gapInline : 0)
                            options: win.barActions.map(row => row.short)
                            optionNames: win.barActions.map(row => "photoCraftAction-" + row.value)
                            currentIndex: win.barActions.findIndex(row => win.panel && row.value === win.panel.action)
                            text: qsTr("Action")
                            onMoved: index => win.chooseBarAction(index)
                        }
                        PhotoCraftSegment {
                            id: moreSegment
                            objectName: "photoCraftActionMore"
                            craft: win.craft
                            visible: win.menuActions.length > 0
                            Layout.preferredWidth: picker.moreWidth
                            // A chosen action of More is its glyph: its name (Remove background, Select by words) does not fit beside
                            // Fill, Remove and Expand whole at text size 12 (measured 2026-12-08: 145 px of 272), and a shorter name
                            // would be a second name for it. The name is the tooltip, the menu's checked row and the primary.
                            text: win.menuActionChosen ? win.chosenAction.text : qsTr("More")
                            glyph: win.menuActionChosen ? win.chosenAction.glyph : ""
                            texts: [qsTr("More")]
                            opensMenu: true
                            chosen: win.menuActionChosen
                            activeFocusOnTab: enabled
                            opacity: enabled ? 1 : 0.6
                            Accessible.role: Accessible.ButtonMenu
                            Accessible.name: win.menuActionChosen ? win.chosenAction.text : qsTr("More actions")
                            Accessible.onPressAction: win.openActionMenu()
                            Keys.onReturnPressed: event => KitKeys.press(event, () => win.openActionMenu())
                            Keys.onEnterPressed: event => KitKeys.press(event, () => win.openActionMenu())
                            Keys.onSpacePressed: event => KitKeys.press(event, () => win.openActionMenu())
                            Keys.onDownPressed: win.openActionMenu()
                            onClicked: win.openActionMenu()
                            PhotoCraftFocusRing { craft: win.craft; target: moreSegment; radius: win.s.radiusControl + 1; anchors.margins: -1 }
                        }
                    }

                    // A run that is going (spec 4.4 Running): what was asked, the newest frame (the canvas colour and a spinner until the first),
                    // the step and the time so far, the progress.
                    ColumnLayout {
                        objectName: "photoCraftRun"
                        Layout.fillWidth: true
                        visible: win.panel !== null && win.panel.running
                        spacing: win.s.gapStack
                        Text {
                            objectName: "photoCraftRunCaption"
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            text: win.panel ? win.panel.runCaption : ""
                            elide: Text.ElideRight
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.captionSize)
                            color: win.c.textFaint
                            textFormat: Text.PlainText
                        }
                        PhotoCraftPreview {
                            craft: win.craft
                            Layout.fillWidth: true
                            pictureName: "photoCraftPreview"
                            source: win.panel ? win.panel.preview : ""
                            waiting: win.panel !== null && win.panel.running && String(win.panel.preview) === ""
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: win.s.gapItem
                            Text {
                                objectName: "photoCraftRunWords"
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                                text: win.panel ? win.panel.runWords : ""
                                elide: Text.ElideRight
                                font.family: win.craft.font
                                font.pixelSize: Math.round(win.s.bodySize)
                                font.features: { "tnum": 1 }
                                color: win.c.textNormal
                                textFormat: Text.PlainText
                                Accessible.role: Accessible.StaticText
                                Accessible.name: text
                            }
                            Text {
                                objectName: "photoCraftRunTime"
                                text: qsTr("%1 s").arg(runClock.seconds)
                                font.family: "monospace" // the system's mono face, as the rest of Fugue's mono text
                                font.pixelSize: Math.round(win.s.monoSize)
                                color: win.c.textMuted
                                textFormat: Text.PlainText
                                // Seconds since the run started, counted here: it is the window's clock, not the run's state.
                                Timer {
                                    id: runClock
                                    property real started: 0
                                    property int seconds: 0
                                    interval: 1000
                                    repeat: true
                                    running: win.panel !== null && win.panel.running
                                    onRunningChanged: if (running) { started = Date.now(); seconds = 0 }
                                    onTriggered: seconds = Math.floor((Date.now() - started) / 1000)
                                }
                            }
                        }
                        KitProgress {
                            objectName: "photoCraftProgress"
                            Layout.fillWidth: true
                            look: win.look
                            indeterminate: win.panel !== null && win.panel.progress < 0
                            value: win.panel && win.panel.progress >= 0 ? win.panel.progress : 0
                            text: qsTr("Progress")
                        }
                    }

                    // Variations that wait for a choice (spec 4.4 Variations): which is shown and its seed, a large picture of it, a tile for each
                    // (a click, ← →, or 1–4 shows another in PhotoCraft), what was asked. Keep, Keep all and Discard are the footer's. Settling dims it.
                    ColumnLayout {
                        id: review
                        objectName: "photoCraftVariationsStrip"
                        Layout.fillWidth: true
                        visible: win.deciding
                        spacing: win.s.gapStack
                        opacity: win.panel !== null && win.panel.settling ? 0.6 : 1
                        enabled: win.panel !== null && !win.panel.settling
                        readonly property var shownRow: win.variationRows.find(row => row.shown) ?? null
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: win.s.gapItem
                            Text {
                                objectName: "photoCraftVariationsTitle"
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                                text: win.panel ? (win.panel.settling ? win.panel.settleWords : win.panel.variationsTitle) : ""
                                elide: Text.ElideRight
                                font.family: win.craft.font
                                font.pixelSize: Math.round(win.s.bodySize)
                                font.weight: Font.DemiBold
                                color: win.c.textNormal
                                textFormat: Text.PlainText
                                Accessible.role: Accessible.StaticText
                                Accessible.name: text
                            }
                            Text {
                                objectName: "photoCraftVariationSeed"
                                visible: text !== ""
                                text: review.shownRow ? review.shownRow.seed : ""
                                font.family: "monospace"
                                font.pixelSize: Math.round(win.s.captionSize)
                                color: win.c.textFaint
                                textFormat: Text.PlainText
                            }
                        }
                        PhotoCraftPreview {
                            craft: win.craft
                            Layout.fillWidth: true
                            pictureName: "photoCraftVariationPreview"
                            source: review.shownRow ? review.shownRow.preview : ""
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: win.s.gapStack
                            Repeater {
                                model: win.variationRows
                                delegate: Item {
                                    id: tile
                                    required property var modelData
                                    objectName: "photoCraftVariation-" + modelData.index
                                    Layout.preferredWidth: Math.round(64 * App.theme.textSize / 12)
                                    Layout.preferredHeight: Math.round(48 * App.theme.textSize / 12)
                                    Layout.topMargin: 4 // room for the ring
                                    Layout.bottomMargin: 4
                                    activeFocusOnTab: true
                                    Accessible.role: Accessible.Button
                                    Accessible.name: tile.modelData.name
                                    Accessible.onPressAction: tile.pick()
                                    function pick() { if (win.panel && !win.panel.settling) win.panel.pickVariation(tile.modelData.index) }
                                    // Space shows it; Enter is Keep, as everywhere while the variations wait.
                                    Keys.onSpacePressed: event => KitKeys.press(event, () => tile.pick())
                                    Rectangle {
                                        anchors.fill: parent
                                        radius: win.s.radiusControl
                                        color: win.c.surfaceSunken
                                        border.width: 1
                                        border.color: win.c.lineFrame
                                    }
                                    Text { // no picture: the image-off glyph on the sunken well
                                        anchors.centerIn: parent
                                        visible: !picture.visible
                                        text: win.look.glyph("image-off")
                                        font.family: win.look.iconFont
                                        textFormat: Text.PlainText
                                        font.pixelSize: Math.round(win.s.iconMd)
                                        color: win.c.textFaint
                                    }
                                    Image {
                                        id: picture
                                        objectName: "photoCraftVariationPicture-" + tile.modelData.index
                                        anchors { fill: parent; margins: 1 }
                                        source: tile.modelData.preview
                                        fillMode: Image.PreserveAspectCrop
                                        cache: false
                                        asynchronous: true
                                        mirror: false
                                        visible: status === Image.Ready
                                    }
                                    Rectangle { // its number, on a dark badge so it reads on any picture
                                        anchors { left: parent.left; bottom: parent.bottom; margins: 2 }
                                        width: Math.max(height, number.implicitWidth + 4)
                                        height: Math.round(16 * App.theme.textSize / 12)
                                        radius: 2
                                        color: "#a0000000"
                                        Text {
                                            id: number
                                            anchors.centerIn: parent
                                            text: tile.modelData.text
                                            font.family: win.craft.font
                                            font.pixelSize: Math.round(win.s.captionSize)
                                            font.features: { "tnum": 1 }
                                            color: "white"
                                            textFormat: Text.PlainText
                                        }
                                    }
                                    Rectangle { // the shown one: a 2 px accent ring, 2 px off the picture; a hair in the muted ink on hover
                                        anchors { fill: parent; margins: tile.modelData.shown ? -4 : 0 }
                                        radius: win.s.radiusControl + (tile.modelData.shown ? 4 : 0)
                                        color: "transparent"
                                        border.width: tile.modelData.shown ? 2 : tileOver.hovered ? 1 : 0
                                        border.color: tile.modelData.shown ? win.c.accentSolid : win.c.textMuted
                                    }
                                    Rectangle { // keyboard focus
                                        anchors { fill: parent; margins: -2 }
                                        radius: win.s.radiusControl + 2
                                        color: "transparent"
                                        border.width: win.s.strokeFocus
                                        border.color: win.c.lineFocus
                                        visible: tile.activeFocus && FocusInput.keyboard
                                    }
                                    MouseArea {
                                        anchors.fill: parent
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: tile.pick()
                                    }
                                    HoverHandler { id: tileOver }
                                    ToolTip.visible: tileOver.hovered && tile.modelData.tip !== ""
                                    ToolTip.delay: win.look.tooltipDelay
                                    ToolTip.text: tile.modelData.tip
                                }
                            }
                            Item { Layout.fillWidth: true }
                        }
                        Text {
                            objectName: "photoCraftVariationsCaption"
                            Layout.fillWidth: true
                            visible: text !== ""
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            text: win.panel ? win.panel.runCaption : ""
                            elide: Text.ElideRight
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.captionSize)
                            color: win.c.textFaint
                            textFormat: Text.PlainText
                        }
                    }

                    // The question a run waits on, in place of the form (spec 4.4 Question): its title, a line for each thing it asks, what the
                    // answer covers. Cancel and the yes are the footer's.
                    ColumnLayout {
                        objectName: "photoCraftPlaceAsk"
                        Layout.fillWidth: true
                        visible: win.asking
                        spacing: win.s.gapStack
                        Text {
                            objectName: "photoCraftPlaceAskTitle"
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            text: win.question.title ?? ""
                            wrapMode: Text.Wrap
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.titleSize)
                            font.weight: Font.DemiBold
                            color: win.c.textNormal
                            textFormat: Text.PlainText
                            Accessible.role: Accessible.Heading
                            Accessible.name: text
                        }
                        Repeater {
                            model: win.question.lines ?? []
                            delegate: RowLayout {
                                id: askLine
                                required property var modelData
                                Layout.fillWidth: true
                                spacing: win.s.gapItem
                                Text {
                                    Layout.alignment: Qt.AlignTop
                                    text: win.look.glyph("info")
                                    font.family: win.look.iconFont
                                    textFormat: Text.PlainText
                                    font.pixelSize: Math.round(win.s.iconMd)
                                    color: win.c.textMuted
                                }
                                Text {
                                    objectName: "photoCraftPlaceAskLine"
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                                    text: askLine.modelData
                                    wrapMode: Text.Wrap
                                    font.family: win.craft.font
                                    font.pixelSize: Math.round(win.s.bodySize)
                                    color: win.c.textNormal
                                    textFormat: Text.PlainText
                                    Accessible.role: Accessible.StaticText
                                    Accessible.name: text
                                }
                            }
                        }
                        Text {
                            objectName: "photoCraftPlaceAskAdvice"
                            Layout.fillWidth: true
                            visible: text !== ""
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            text: win.question.advice ?? ""
                            wrapMode: Text.Wrap
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.captionSize)
                            color: win.c.textMuted
                            textFormat: Text.PlainText
                        }
                    }

                    // What the chosen action takes: the prompt or its one line, a chooser for each input, the count, then Options.
                    ColumnLayout {
                        id: form
                        objectName: "photoCraftForm"
                        Layout.fillWidth: true
                        visible: win.formShown && !win.busy && !win.asking
                        spacing: win.s.gapStack

                        AppTextArea {
                            id: prompt
                            objectName: "photoCraftPrompt"
                            Layout.fillWidth: true
                            visible: win.panel !== null && win.panel.showsPrompt
                            look: win.look
                            label: qsTr("Prompt")
                            placeholder: win.panel ? win.panel.promptLabel : ""
                            minLines: 3
                            enterAccepts: true
                            stepHistory: older => win.panel ? win.panel.stepHistory(older) : false // Up and Down: the task bar's earlier prompts
                            enabled: !win.busy
                            opacity: enabled ? 1 : 0.6
                            text: win.panel ? win.panel.prompt : ""
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.bodySize)
                            placeholderColor: win.c.textFaint
                            well: Rectangle {
                                radius: win.s.radiusControl
                                color: win.c.surfaceSunken
                                border.width: prompt.focusedInside ? win.s.strokeFocus : 1
                                border.color: prompt.focusedInside ? win.c.lineFocus : win.c.lineControlEdge
                            }
                            onEdited: value => { if (win.panel) win.panel.prompt = value }
                            onAccepted: win.generate()
                        }
                        // What an action with nothing to fill in does (Remove, Select subject, Remove background), instead of an empty gap.
                        Text {
                            objectName: "photoCraftDescription"
                            Layout.fillWidth: true
                            visible: text !== ""
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            text: win.panel ? win.panel.description : ""
                            wrapMode: Text.Wrap
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.bodySize)
                            color: win.c.textMuted
                            textFormat: Text.PlainText
                            Accessible.role: Accessible.StaticText
                            Accessible.name: text
                        }
                        Repeater {
                            model: win.inputRows
                            delegate: inputRow
                        }
                        // How many variations one Generate makes: only for an action whose row takes a count (Fill, Create).
                        RowLayout {
                            objectName: "photoCraftVariationsRow"
                            Layout.fillWidth: true
                            visible: win.panel !== null && win.panel.showsVariations
                            spacing: 0
                            PhotoCraftLabel { craft: win.craft; text: qsTr("Variations"); column: win.labelWidth }
                            PhotoCraftSegmented {
                                objectName: "photoCraftVariations"
                                craft: win.craft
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
                        // Where a select action looks: in the selection when there is one, else the whole picture.
                        Text {
                            objectName: "photoCraftScope"
                            Layout.fillWidth: true
                            visible: win.panel !== null && win.panel.scopeHint !== ""
                            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                            text: win.panel ? win.panel.scopeHint : ""
                            wrapMode: Text.Wrap
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.bodySize)
                            color: win.c.textMuted
                            textFormat: Text.PlainText
                            Accessible.role: Accessible.StaticText
                            Accessible.name: text
                        }

                        // Options (spec 4.2, 4.3): the inputs the companion calls advanced, the seed, the Model and Run on. A rule above, the
                        // chevron and its name at the content's left edge (PhotoCraft's section header); closed, what is not at its default at
                        // the end ("Seed 42 · gx10"). Open or closed is kept across opens.
                        Rectangle {
                            id: optionsRule
                            Layout.fillWidth: true
                            Layout.topMargin: win.s.gapStack
                            Layout.preferredHeight: 1
                            visible: optionsHeader.visible
                            color: win.c.lineDivider
                        }
                        Item {
                            id: optionsHeader
                            objectName: "photoCraftOptions"
                            Layout.fillWidth: true
                            Layout.preferredHeight: win.s.control
                            readonly property bool open: win.panel !== null && win.panel.optionsOpen
                            function toggle() {
                                win.panel.optionsOpen = !open
                                body.revealing = open
                                body.revealOptions()
                            }
                            visible: win.advancedRows.length > 0 || win.hasModel || (win.panel !== null && (win.panel.showsSeed || win.panel.places.shown))
                            activeFocusOnTab: true
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Options")
                            Accessible.description: summary.text
                            Accessible.checkable: true
                            Accessible.checked: open
                            Accessible.onPressAction: toggle()
                            Keys.onReturnPressed: event => KitKeys.press(event, () => optionsHeader.toggle())
                            Keys.onEnterPressed: event => KitKeys.press(event, () => optionsHeader.toggle())
                            Keys.onSpacePressed: event => KitKeys.press(event, () => optionsHeader.toggle())
                            RowLayout {
                                anchors { fill: parent }
                                spacing: win.s.gapInline
                                Text {
                                    text: win.look.glyph(optionsHeader.open ? "chevron-down" : (LayoutMirroring.enabled ? "chevron-left" : "chevron-right"))
                                    font.family: win.look.iconFont
                                    textFormat: Text.PlainText
                                    font.pixelSize: Math.round(win.s.iconSm)
                                    color: win.c.textMuted
                                }
                                Text {
                                    text: qsTr("Options")
                                    font.family: win.craft.font
                                    font.pixelSize: Math.round(win.s.bodySize)
                                    font.weight: Font.DemiBold
                                    color: win.c.textNormal
                                    textFormat: Text.PlainText
                                }
                                Text {
                                    id: summary
                                    objectName: "photoCraftOptionsSummary"
                                    Layout.fillWidth: true
                                    opacity: optionsHeader.open ? 0 : 1 // it keeps its room, so the name stays beside its chevron
                                    text: win.panel && win.panel.optionsSummary !== "" ? win.panel.optionsSummary : qsTr("All at default")
                                    elide: Text.ElideRight
                                    horizontalAlignment: Text.AlignRight // at the end, mirrored right to left with the window
                                    font.family: win.craft.font
                                    font.pixelSize: Math.round(win.s.captionSize)
                                    color: win.c.textFaint
                                    textFormat: Text.PlainText
                                }
                            }
                            PhotoCraftFocusRing { craft: win.craft; target: optionsHeader; radius: win.s.radiusControl; anchors.margins: -1 }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: optionsHeader.toggle()
                            }
                        }
                        Repeater {
                            model: optionsHeader.open ? win.advancedRows : []
                            delegate: inputRow
                        }
                        PhotoCraftSeed {
                            objectName: "photoCraftSeedRow"
                            Layout.fillWidth: true
                            visible: optionsHeader.open && win.panel !== null && win.panel.showsSeed
                            panel: win.panel
                            craft: win.craft
                            labelWidth: win.labelWidth
                        }
                        // The Model of an action that runs a diffusion model (Fill, Expand, Create): a list from Fugue, which files fit it and which it can download.
                        RowLayout {
                            objectName: "photoCraftModelRow"
                            Layout.fillWidth: true
                            visible: optionsHeader.open && win.hasModel
                            spacing: 0
                            PhotoCraftLabel { craft: win.craft; text: win.modelInput.label ?? ""; column: win.labelWidth }
                            PhotoCraftSelect {
                                id: modelButton
                                objectName: "photoCraftModelButton"
                                craft: win.craft
                                Layout.fillWidth: true
                                text: win.modelInput.text ?? ""
                                enabled: !win.busy
                                tip: qsTr("Choose the model this action runs")
                                onTapped: win.openModelMenu(modelButton)
                            }
                        }
                        // Run on: where the action goes (this computer, a paired or SSH host, a RunPod pod, a cloud service that can run all of it),
                        // as Fugue says it (`canvas places`). Only when there is a choice; a place other than Automatic shows in the footer too.
                        RowLayout {
                            objectName: "photoCraftPlace"
                            Layout.fillWidth: true
                            visible: optionsHeader.open && win.panel !== null && win.panel.places.shown
                            spacing: 0
                            PhotoCraftLabel { craft: win.craft; text: qsTr("Run on"); column: win.labelWidth }
                            PhotoCraftSelect {
                                id: placeButton
                                objectName: "photoCraftPlaces"
                                craft: win.craft
                                Layout.fillWidth: true
                                text: win.placeChosen ? win.placeChosen.text : ""
                                enabled: !win.busy
                                tip: qsTr("Where this action runs")
                                onTapped: win.openList(placeButton, "photoCraftPlaceMenu",
                                                       win.placeRows.map(row => ({text: row.text, value: row.value, checked: row.value === win.panel.places.current})),
                                                       value => win.panel.places.select(value))
                            }
                        }
                    }
                }
            }

            // The one message, above the footer: it takes its room from the body, never from the window.
            PhotoCraftMessage {
                id: messageBar
                objectName: win.message ? win.message.name : "photoCraftMessage"
                craft: win.craft
                Layout.fillWidth: true
                Layout.leftMargin: win.pad
                Layout.rightMargin: win.pad
                Layout.bottomMargin: win.pad
                visible: win.message !== null
                readonly property var act: win.message && win.message.action ? win.messageActions[win.message.action] : null
                tone: win.message ? win.message.tone : "info"
                text: win.message ? win.message.text : ""
                details: win.message ? win.message.details ?? "" : ""
                dismissible: win.message !== null && win.message.dismiss !== undefined
                actionText: act ? act.text : ""
                actionGlyph: act ? act.glyph : ""
                actionName: act ? act.name : ""
                actionTip: act ? act.tip : ""
                onAction: if (act) act.run()
                onDismissed: if (win.message && win.message.dismiss) win.message.dismiss()
            }

            // The footer, pinned: what the last run did or where it runs at its start, the one primary at its end.
            Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: win.c.lineDivider }
            RowLayout {
                objectName: "photoCraftFooter"
                Layout.fillWidth: true
                Layout.preferredHeight: win.footerHeight
                Layout.leftMargin: win.pad
                Layout.rightMargin: win.pad
                spacing: win.s.gapItem
                readonly property bool deciding: win.panel !== null && win.panel.deciding
                PhotoCraftButton {
                    objectName: "photoCraftDiscard"
                    craft: win.craft
                    visible: parent.deciding
                    enabled: win.panel !== null && !win.panel.settling
                    kind: "ghost"
                    text: qsTr("Discard")
                    tip: qsTr("Take all the variations back: the picture is as it was")
                    onTapped: win.panel.discardVariations()
                }
                // The last result, a quiet caption (a failure is the message's).
                RowLayout {
                    objectName: "photoCraftResult"
                    Layout.fillWidth: true
                    visible: !parent.deciding && !win.asking && win.panel !== null && win.panel.resultKind !== "" && win.panel.resultKind !== "failed"
                    spacing: win.s.gapInline
                    property string text: win.panel ? win.panel.resultText : ""
                    Text {
                        visible: win.panel !== null && win.panel.resultKind === "done"
                        text: win.look.glyph("circle-check")
                        font.family: win.look.iconFont
                        textFormat: Text.PlainText
                        font.pixelSize: Math.round(win.s.iconSm)
                        color: win.c.statusGoodSolid
                    }
                    Text {
                        objectName: "photoCraftResultTitle"
                        Layout.fillWidth: true
                        // Beside the primary, at most two caption lines, never cut mid-word (2026-12-08: "Opened “photo...oCraft · 6.0 s"): a
                        // run's what, then its time with the dot before it, the three never on two lines (the "s" of "24.8 s" sat alone on a
                        // second line). Beside a long primary (Remove background) or after a slow run it takes the second line. The whole
                        // caption is the tooltip.
                        text: parent.text.replace("· ", "·\u00a0")
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        font.family: win.craft.font
                        font.pixelSize: Math.round(win.s.captionSize)
                        color: win.c.textMuted
                        textFormat: Text.PlainText
                        Accessible.role: Accessible.StaticText
                        Accessible.name: text
                        HoverHandler { id: resultOver }
                        ToolTip.visible: resultOver.hovered && truncated
                        ToolTip.text: text
                    }
                }
                // A place off this computer (a host, a pod, a service), so where it runs stays in sight with the fold closed. Automatic and This
                // computer are where a run goes by default: no chip.
                Rectangle {
                    objectName: "photoCraftPlaceChip"
                    visible: !parent.deciding && !win.asking && win.formShown && win.placeChosen !== null
                             && win.panel.places.kind !== "auto" && win.panel.places.kind !== "local"
                             && !(win.panel.resultKind !== "" && win.panel.resultKind !== "failed")
                    implicitHeight: Math.round(20 * App.theme.textSize / 12)
                    implicitWidth: chipRow.implicitWidth + 2 * win.s.padControl
                    radius: height / 2
                    color: "transparent"
                    border.width: 1
                    border.color: win.c.lineControlEdge
                    Row {
                        id: chipRow
                        anchors.centerIn: parent
                        spacing: win.s.gapInline
                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            width: Math.round(6 * App.theme.textSize / 12)
                            height: width
                            radius: width / 2
                            color: win.panel && win.panel.places.tone === "error" ? win.c.statusBadSolid : win.c.statusGoodSolid
                        }
                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: win.placeChosen ? win.placeChosen.text : ""
                            font.family: win.craft.font
                            font.pixelSize: Math.round(win.s.captionSize)
                            color: win.c.textMuted
                            textFormat: Text.PlainText
                        }
                    }
                }
                Item { Layout.fillWidth: true }
                PhotoCraftButton {
                    objectName: "photoCraftKeepAll"
                    craft: win.craft
                    visible: parent.deciding
                    enabled: win.panel !== null && !win.panel.settling
                    text: qsTr("Keep all")
                    tip: qsTr("Keep every variation as a group of layers")
                    onTapped: win.panel.keepAllVariations()
                }
                // The end: the one primary of the state, always here.
                PhotoCraftButton {
                    objectName: "photoCraftKeep"
                    craft: win.craft
                    visible: parent.deciding
                    enabled: win.panel !== null && !win.panel.settling
                    kind: "primary"
                    text: qsTr("Keep")
                    tip: qsTr("Keep the shown variation as one layer")
                    onTapped: win.panel.keepVariation()
                }
                // The question's answers: Cancel, which has the focus, and the yes. Neither is the accent: Enter presses neither.
                PhotoCraftButton {
                    id: sheetCancel
                    objectName: "photoCraftPlaceAskCancel"
                    craft: win.craft
                    visible: win.asking
                    enterPresses: false
                    text: qsTr("Cancel")
                    tip: qsTr("Do not run (Escape)")
                    onTapped: win.panel.places.answer(false)
                }
                PhotoCraftButton {
                    objectName: "photoCraftPlaceAskYes"
                    craft: win.craft
                    visible: win.asking
                    enterPresses: false
                    text: win.question.yes ?? ""
                    tip: qsTr("This answer is for this run only")
                    onTapped: win.panel.places.answer(true)
                }
                PhotoCraftButton {
                    objectName: "photoCraftCancel"
                    craft: win.craft
                    visible: win.panel !== null && win.panel.running
                    enabled: win.panel !== null && !win.panel.cancelling
                    text: qsTr("Cancel")
                    tip: qsTr("Stop and leave the picture as it was (Escape)")
                    onTapped: win.panel.cancel()
                }
                PhotoCraftButton {
                    objectName: "photoCraftStart"
                    craft: win.craft
                    visible: win.panel !== null && win.panel.canStart
                    enabled: win.panel !== null && !win.panel.starting
                    kind: "primary"
                    glyph: "play"
                    text: win.panel && win.panel.starting ? qsTr("Starting…") : qsTr("Start PhotoCraft")
                    tip: qsTr("Start PhotoCraft with its control channel on, for Fugue")
                    onTapped: win.panel.start()
                }
                // A dead end that Start PhotoCraft is not (PhotoCraft runs but cannot be used, or cannot be reached): ask again.
                PhotoCraftButton {
                    objectName: "photoCraftRecheck"
                    craft: win.craft
                    visible: win.panel !== null && win.panel.recheckText !== ""
                    kind: "primary"
                    glyph: "refresh-cw"
                    text: win.panel ? win.panel.recheckText : ""
                    tip: qsTr("Ask PhotoCraft again")
                    onTapped: win.panel.refresh()
                }
                PhotoCraftButton {
                    objectName: "photoCraftGenerate"
                    craft: win.craft
                    visible: win.panel !== null && !win.panel.running && !parent.deciding && !win.asking && !win.panel.canStart && win.panel.recheckText === ""
                    enabled: win.formShown && (win.panel.canGenerate || win.panel.canGetReady)
                    kind: "primary"
                    glyph: win.panel && win.panel.canGetReady ? "download" : ""
                    text: win.panel ? win.panel.primaryText : qsTr("Generate")
                    tip: !win.panel ? "" : win.panel.canGetReady ? qsTr("Download the models this action needs")
                                                                 : win.panel.canGenerate ? win.panel.generateTip : win.panel.blocker
                    onTapped: win.generate()
                }
            }
        }
    }

    // The primary of the form: Download when this computer lacks models it can get, else the action.
    function generate() {
        if (!win.panel || win.asking)
            return
        if (win.panel.canGetReady)
            win.panel.getReady()
        else if (win.panel.canGenerate)
            win.panel.generate()
    }
    // While variations wait (spec 4.5): ← → or 1–4 show one, Enter keeps the shown one, Shift+Enter keeps them all. Discard has no key.
    function chooseByKey(event) {
        const count = win.variationRows.length
        const shownAt = win.variationRows.findIndex(row => row.shown) + 1
        const plain = event.modifiers === Qt.NoModifier || event.modifiers === Qt.KeypadModifier
        const forward = LayoutMirroring.enabled ? Qt.Key_Left : Qt.Key_Right
        const back = LayoutMirroring.enabled ? Qt.Key_Right : Qt.Key_Left
        if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter) && (event.modifiers & Qt.ShiftModifier))
            win.panel.keepAllVariations()
        else if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter) && plain)
            win.panel.keepVariation()
        else if ((event.key === forward || event.key === back) && plain) {
            const next = shownAt + (event.key === forward ? 1 : -1)
            if (next >= 1 && next <= count)
                win.panel.pickVariation(next)
        } else if (event.key >= Qt.Key_1 && event.key <= Qt.Key_4 && plain) {
            if (event.key - Qt.Key_0 <= count && event.key - Qt.Key_0 !== shownAt)
                win.panel.pickVariation(event.key - Qt.Key_0)
        } else
            return false
        return true
    }
    // The prompt has the keyboard when the window comes up.
    onVisibleChanged: if (visible) Qt.callLater(win.focusPrompt)
    // A run and the variations take the keys (Escape; ← →, 1–4, Enter) while the form is away, and the prompt takes them back after.
    readonly property bool deciding: win.panel !== null && win.panel.deciding
    onBusyChanged: {
        if (busy)
            keys.forceActiveFocus()
        else
            Qt.callLater(win.focusPrompt)
    }
    function focusPrompt() {
        if (!win.busy && !win.asking)
            prompt.focusEdit()
    }
}
