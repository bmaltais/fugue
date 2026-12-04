pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Shapes
import Fugue
import "widgets"
import "../kit"
import "../kit/KitKeys.js" as KitKeys

// The Canvas view's task bar (#231, docs/canvas-actions-design.md 4; Photoshop's Contextual Task Bar is the reference,
// docs/ui-ergonomics.md References): edit the canvas from the view without opening a workflow. It lies over the picture
// (the host makes it the picture's size) and floats under the selection, 2u clear of it, flipping above it when there is
// no room and staying 4u inside the picture; it follows a pan or a zoom. Its grip (#381) moves it anywhere instead: the place is
// kept by App.canvasActions.barPlace (canvas/task_bar_place.h: held inside the area, Reset position, Pin position in the menu). It shows while there is a selection (the
// rectangle on the picture, or a Quick Mask selection while Quick Mask is on), and while its runs go or its last word
// stands. Simple state, from the start: the action menu (Auto, then the actions; in a narrow area its glyph alone), the
// prompt (Enter generates; Up and Down in an empty field step through the earlier prompts; the clock opens the last 20),
// Generate (the one primary; Cancel while this bar's runs wait or go, Escape too), Advanced (the popover of
// CanvasTaskAdvanced.qml: the action's other inputs, Count, Edit workflow) and ⋯ (Clear prompt history…). Under
// them, only when there is something to say: the progress ("Generating… 45%"), what is missing and its Download, the
// latest version to go back to, or the last error in plain words. A select action (#238; the menu's Select group) says Select in place of
// Generate and shows one more row, how its result is put into the selection (New, Add, Subtract, Intersect: this bar's, kept in no file);
// the view lands it (`selectAsked`, canvas/selection_landing.h). A select action whose block says `selection: "optional"` (Select by words)
// looks in an area when it has one, and the row's toggle **In the area** (on, kept for this bar only) says so: the area is where the last
// result was made when one is shown (so other words look again where the person pointed, not in the result), else the selection (painted
// or rectangle) in New, and none in Add, Subtract and Intersect, where the selection is what the result joins; off, nothing is sent and it
// looks in the whole picture. `startSelect()` is the Select menu's way in. While a run goes the selection's outline shimmers
// (marching dashes in the accent). Everything it does is App.canvasActions (canvas/canvas_actions.h).
Item {
    id: bar
    objectName: "canvasTaskBar"
    required property CanvasLook look
    // The view's context: the canvas, the revision shown and whether it is the latest (the Head).
    property string canvasId: ""
    property string revision: ""
    property bool onHead: false
    // The layer Generate reads instead of the whole picture ("" for the picture as it looks), set in the Layers panel.
    property string regionLayer: ""
    // The current layer's name ("" when none, or not one Region can read): the layer an action with a layer role works on.
    property string currentLayer: ""
    // The rectangle on the picture (canvas pixels; width 0: none), and the Quick Mask selection while Quick Mask is on.
    property var rect: ({x: 0, y: 0, width: 0, height: 0})
    property MaskLayer quickMask: null
    // How canvas pixels map onto this item: the picture's origin and scale (the viewer's).
    property real originX: 0
    property real originY: 0
    property real zoom: 1
    signal backToLatest()
    // Edit workflow opened the action's graph as a tab: the host shows the Graph (an area makes it active, the dialog closes).
    signal workflowOpened()
    // A select action's run was asked for: how its result goes into the selection ("replace", "add", "subtract", "intersect").
    // `area`: where the person pointed, {x, y, width, height[, selection]} in canvas pixels, empty for nowhere (the landing keeps it).
    signal selectAsked(string run, string mode, var area)

    readonly property real u: look.unit
    readonly property CanvasActions actions: App.canvasActions
    // Where the person left the bar, if they moved it (#381); Reset position and Pin position are in its menu.
    readonly property TaskBarPlace spot: actions !== null ? actions.barPlace : null
    // The Quick Mask selection's bounds, read again after each stroke (not each dab).
    property var maskBounds: ({})
    function readMaskBounds() { maskBounds = actions && quickMask && !quickMask.empty ? actions.selectionBounds(quickMask) : ({}) }
    Connections {
        target: bar.quickMask
        function onHistoryChanged() { bar.readMaskBounds(); bar.maskTick++ }
    }
    onQuickMaskChanged: readMaskBounds()
    readonly property bool usesMask: quickMask !== null && maskBounds.width !== undefined
    // The selection in canvas pixels: the Quick Mask's bounds, else the rectangle; null for none.
    readonly property var selection: usesMask ? maskBounds : rect && rect.width > 0 && rect.height > 0 ? rect : null
    readonly property rect selectionBox: selection ? Qt.rect(originX + selection.x * zoom, originY + selection.y * zoom,
                                                            selection.width * zoom, selection.height * zoom) : Qt.rect(0, 0, 0, 0)

    // This canvas's runs, and what the bar says of them.
    readonly property bool mine: actions !== null && actions.canvas === canvasId
    readonly property bool busy: actions !== null && actions.busy && mine
    // A click's run (Object select, #238) is a fraction of a second after the first: for its first 500 ms no bar shows anything of it, so a click does
    // not flash one or move what is under the pointer.
    readonly property bool clicking: actions !== null && actions.busy && (actionRows.find(row => row.id === actions.action)?.needsPoints ?? false)
    property bool slow: false
    onClickingChanged: if (!clicking) slow = false
    Timer {
        interval: 500
        running: bar.clicking && !bar.slow
        onTriggered: bar.slow = true
    }
    readonly property bool hushed: clicking && !slow
    readonly property bool showsBusy: busy && !hushed
    readonly property bool otherBusy: actions !== null && actions.busy && !mine && !hushed
    property string chosen: "auto"
    readonly property var actionRows: actions ? actions.actions : []
    // The action Generate runs: the chosen one, or the one Auto stands for (Generative fill until there are others).
    readonly property var current: {
        const id = chosen === "auto" ? "generative-fill" : chosen
        return actionRows.find(row => row.id === id) ?? ({})
    }
    readonly property bool missingModels: (current.missing ?? 0) > 0
    readonly property string onDisk: current.onDisk ?? "" // the files that stand in for missing models, in words
    // A pack the action's nodes need is not installed: the bar offers Install… (the window asks before anything installs).
    readonly property bool missingPack: current.packMissing === true
    // An action whose selection is optional (Remove background: the layer whole) shows the bar with nothing selected, while it is the chosen one.
    readonly property bool optionalAction: current.selection === "optional" && chosen !== "auto"
    // An action on the canvas bounds (Expand) grows the canvas by a side and an amount from the bar, not by a selection
    // (design 4): the bar stays up while it is the chosen action, so it can be used with nothing selected.
    readonly property bool boundsAction: current.selection === "bounds"
    // An action on the whole picture (Upscale) ignores the selection and shows the bar with nothing selected.
    readonly property bool wholeAction: current.selection === "none" && chosen !== "auto"
    property string expandSide: "right"
    property int expandPercent: 25
    // How the canvas grows: on one side ("", by expandSide and expandPercent) or to a shape (a ratio word of canvas_expand.h, and the way round it is).
    property string expandRatio: ""
    property string expandOrientation: "landscape"
    readonly property bool expandTurns: expandRatio !== "" && expandRatio !== "original" && expandRatio !== "1:1"
    readonly property string expandShapeText: expandRatio === "" ? qsTr("One side") : expandRatio === "original" ? qsTr("Original") : expandRatio
    readonly property string expandTurnText: expandOrientation === "portrait" ? qsTr("Portrait") : qsTr("Landscape")
    readonly property string expandText: expandSide === "left" ? qsTr("Left, %1%").arg(expandPercent)
                                       : expandSide === "top" ? qsTr("Top, %1%").arg(expandPercent)
                                       : expandSide === "bottom" ? qsTr("Bottom, %1%").arg(expandPercent)
                                       : qsTr("Right, %1%").arg(expandPercent)
    readonly property bool hasPrompt: promptField.text.trim() !== ""
    // A select action (#238), one that looks for words, and how its result goes in. The field holds the words while one is chosen and the
    // prompt otherwise: neither is lost, and neither is sent as the other.
    readonly property bool selects: current.makesSelection === true
    // The chosen action takes a click or a drag's box (Object select), not words or an area.
    readonly property bool takesClick: current.needsPoints === true
    readonly property bool namesIt: selects && current.hasPrompt === true
    // How a select action's result goes in: the view's one state (MaskTools.selectMode), also Object select's and the lasso's row.
    property MaskTools tools: null
    readonly property string selectMode: tools !== null ? tools.selectMode : "replace"
    // Object select (#238): a click that could not run (no pack, no model, not trusted) is held; the bar's Select runs it once nothing is missing.
    // The action it asks for becomes the chosen one meanwhile, so the bar offers what is missing; `objectTool` is the tool being the current one.
    property bool objectHeld: false
    property bool objectTool: false
    property string chosenBefore: ""
    property bool tookByHeld: false // the chosen action is Object select's because a click is held, not because the menu picked it
    // Held: the bar's Select was pressed. Chosen: the action menu picked an action that takes a click: the view picks the tool.
    signal heldSelectAsked()
    signal objectChosen()
    // The selection shown is a select action's result, and where it was made (the landing's, canvas/selection_landing.h).
    property bool resultShown: false
    property var resultArea: ({})
    // Look only in the area (the toggle of the select row); this bar's, kept in no file.
    property bool inArea: true
    // A select action that may look in an area, and the area it would look in now: null for none (the whole picture).
    readonly property bool areaChoice: selects && current.selection === "optional"
    readonly property var areaBounds: areaFor(selectMode)
    function areaFor(mode: string): var {
        return !areaChoice ? null
             : resultShown ? (resultArea.width > 0 && resultArea.height > 0 ? resultArea : null)
             : mode === "replace" ? selection : null
    }
    readonly property bool looksInArea: areaBounds !== null && inArea
    readonly property int mostWords: 200
    property string heldText: ""
    onNamesItChanged: {
        const text = promptField.text
        promptField.text = heldText
        heldText = text
        historyStep = -1
    }
    readonly property bool typing: promptField.activeFocus
    readonly property bool dragged: grip.dragging
    // What the models to download may be used for, as the catalogs say it: read when the offer shows.
    readonly property string license: missingModels && !missingPack && actions ? actions.downloadLicense(current.id) : ""
    readonly property string blocker: !onHead ? (selects ? qsTr("Select works on the latest version") : qsTr("Generate works on the latest version"))
                                    : otherBusy ? qsTr("Another canvas is generating")
                                    : current.broken === true ? current.reason
                                    : missingPack ? qsTr("Install the pack first")
                                    : missingModels ? qsTr("Download the models first")
                                    : takesClick && !objectHeld ? qsTr("Click an object on the picture")
                                    : selection === null && !boundsAction && !optionalAction && !wholeAction ? qsTr("Select an area first")
                                    : current.hasLayer === true && currentLayer === "" ? qsTr("Select one layer first")
                                    : current.needsPrompt === true && !hasPrompt ? (selects ? qsTr("Type what to select") : qsTr("Type what to put in the selection"))
                                    : namesIt && promptField.text.trim().length > mostWords ? qsTr("Use fewer words to say what to select")
                                    : ""
    readonly property bool hasWord: mine && actions !== null && (actions.error !== "" || actions.notice !== "")
    readonly property bool shown: actions !== null && canvasId !== "" && (selection !== null || showsBusy || hasWord || boundsAction || optionalAction || wholeAction)
    visible: shown
    // Where the bar may go when the picture is too narrow for it (a small area): the host's whole width, in this item's
    // coordinates. Then it docks across the foot of the picture rather than squeezing its controls.
    property real roomX: 0
    property real roomWidth: width
    readonly property real minWidth: 72 * u
    readonly property bool docked: width - 8 * u < minWidth
    // Narrow: the action menu and Advanced fold to their glyphs, before the row has no room for the rest (Live and ⋯ stay inside the bar).
    readonly property bool narrow: box.width < 120 * u
    // Tight: the field has a row of its own, and Live and Advanced are in the ⋯ menu.
    readonly property bool tight: box.width < 90 * u

    // Live (#315, design 16): while on, a change of the canvas, the selection or the prompt re-runs the action as a preview in the
    // selection, once it has been still (App.canvasActions decides when: engine/live_link.h); Generate then keeps the preview.
    property bool liveMine: false
    readonly property bool liveOn: liveMine && actions !== null && actions.live
    readonly property bool liveOther: actions !== null && actions.live && !liveMine
    property int maskTick: 0
    readonly property bool liveOffered: !liveOther && (!selects || liveOn)
    readonly property bool liveReady: liveOn && blocker === "" && !busy && selection !== null && !boundsAction && !selects
    readonly property string liveKey: [canvasId, chosen, promptField.text, JSON.stringify(selection), maskTick, regionLayer, currentLayer].join("|")
    onLiveKeyChanged: reportLive()
    onLiveReadyChanged: reportLive()
    onRevisionChanged: reportLive()
    onCanvasIdChanged: setLive(false)
    Component.onDestruction: setLive(false)
    function reportLive() {
        if (liveOn)
            actions.liveNote(liveKey, revision, liveReady)
    }
    function setLive(on) {
        if (!actions || on === liveMine)
            return
        if (on && actions.live)
            return
        liveMine = on
        actions.setLive(on)
        if (on)
            reportLive()
    }
    Connections {
        target: bar.actions
        function onLiveDue() { if (bar.liveOn) bar.generate(true) }
        function onLiveStateChanged() { if (bar.liveMine && !bar.actions.live) bar.liveMine = false }
    }
    // `mode`: how a select action's result goes in (the row's when not given).
    function generate(live, mode) {
        if (!actions || busy || hushed)
            return
        if (blocker !== "") {
            if (live !== true)
                actions.clearError()
            return
        }
        if (takesClick) {
            heldSelectAsked() // the held click runs again: it carries its own point or box
            return
        }
        const request = {action: chosen, canvas: canvasId, revision: revision, prompt: promptField.text}
        let area = null // of a select action: where the person pointed
        if (live === true)
            request.live = true
        if (regionLayer !== "")
            request.layer = regionLayer
        if (currentLayer !== "")
            request.currentLayer = currentLayer
        if (boundsAction) {
            request.expand = expandRatio === "" ? {side: expandSide, percent: expandPercent} : {ratio: expandRatio, orientation: expandOrientation}
        } else if (wholeAction) {
            // the whole picture: no selection to send
        } else if (areaChoice) {
            // Select by words: the area is asked for while the toggle is on, and remembered with the result either way, so it can be turned on again.
            area = areaFor(mode ?? selectMode)
            if (area !== null && !resultShown && usesMask) {
                const stored = actions.storeSelection(quickMask)
                if (!stored.ok)
                    return
                area = {x: stored.x, y: stored.y, width: stored.width, height: stored.height, selection: stored.hash}
            }
            if (area !== null && inArea) {
                request.rect = {x: area.x, y: area.y, width: area.width, height: area.height}
                if (area.selection !== undefined)
                    request.selection = area.selection
            }
        } else if (usesMask) {
            const stored = actions.storeSelection(quickMask)
            if (!stored.ok)
                return
            request.selection = stored.hash
            request.rect = {x: stored.x, y: stored.y, width: stored.width, height: stored.height}
        } else if (selection !== null) {
            request.rect = selection
        }
        if (live !== true)
            historyStep = -1
        const started = actions.generate(request)
        if (started.ok === true && selects) {
            if (!areaChoice && request.rect !== undefined)
                area = Object.assign({}, request.rect, request.selection !== undefined ? {selection: request.selection} : {})
            selectAsked(started.run, mode ?? selectMode, area ?? {})
        }
    }
    // Select subject… and Select by words… of the Select menu: the select action `id`. One that looks for words becomes the chosen action
    // and the field takes them. Another runs at once, its result a new selection, and the chosen action stays as it was; one that cannot run
    // now becomes the chosen one, and the bar says why and offers what is missing. The answer is why nothing was done, in words, or "".
    function startSelect(id, words) {
        if (!actions || actions.busy)
            return "" // the row is off meanwhile
        actions.refresh()
        const why = actions.whyNotSelect(id, words)
        if (why !== "")
            return why
        const before = chosen
        chosen = id
        if (namesIt) {
            Qt.callLater(() => { promptField.forceActiveFocus(); promptField.selectAll() }) // after the menu gave the focus back
        } else if (blocker === "") {
            generate(false, "replace")
            if (busy)
                chosen = before
        }
        return ""
    }
    // The action that takes a click is the chosen one while its tool or a held click needs the bar (the chosen action before comes back after).
    function takeObject(id, held) {
        const already = takesClick // the menu picked it: it stays until the person picks another
        if (!already)
            chosenBefore = chosen
        tookByHeld = held === true && !already
        chosen = id
        objectChosen()
    }
    function giveBack() {
        tookByHeld = false
        if (takesClick && chosenBefore !== "") {
            chosen = chosenBefore
            chosenBefore = ""
        }
    }
    onObjectHeldChanged: if (!objectHeld && (tookByHeld || !objectTool)) giveBack() // a held click that ran or was dropped gives the bar back
    onObjectToolChanged: if (!objectTool && !objectHeld) giveBack()
    // Escape while this bar's runs go ends them (the view asks; the prompt field too). True when it did.
    function cancelIfBusy() {
        if (!busy)
            return false
        actions.cancel()
        return true
    }

    // Prompt history (design 4): Up and Down step through it while the field is empty or shows an earlier prompt.
    property int historyStep: -1
    readonly property var history: actions && historyTick >= 0 ? actions.history(current.id ?? "") : []
    property int historyTick: 0
    Connections {
        target: bar.actions
        function onHistoryChanged() { bar.historyTick++ }
    }
    function stepHistory(older) {
        const list = history
        if (list.length === 0 || (promptField.text !== "" && (historyStep < 0 || promptField.text !== list[historyStep])))
            return false
        historyStep = Math.max(-1, Math.min(list.length - 1, historyStep + (older ? 1 : -1)))
        promptField.text = historyStep < 0 ? "" : list[historyStep]
        return true
    }

    // The menus under the button that asked.
    Component {
        id: menuComponent
        WidgetMenu {
            id: menu
            look: bar.look
            parent: Overlay.overlay
            onClosed: menu.destroy()
        }
    }
    function openMenu(button: Item, entries, picked, wide: real, name: string) {
        const at = button.mapToItem(Overlay.overlay, 0, button.height)
        const menu = menuComponent.createObject(bar, {wantX: at.x, wantY: at.y, anchorWidth: Math.max(button.width, wide * u), anchorHeight: button.height,
                                                      entries: entries, searchable: entries.length > 12}) as WidgetMenu
        menu.objectName = name
        menu.picked.connect(picked)
        menu.open()
    }
    function chooseAction() {
        actions.refresh() // an action added to the library, or saved, since the bar was drawn
        const rows = [{text: qsTr("Auto"), value: "auto", checked: chosen === "auto", note: qsTr("Picks the action from the selection and the prompt")}]
        const add = row => rows.push({text: row.name, value: row.id, checked: chosen === row.id, enabled: !row.broken,
                                      note: row.broken ? row.reason : row.description})
        actionRows.filter(row => !row.makesSelection).forEach(add)
        // The actions that make a selection, a group of their own (#238).
        const selecting = actionRows.filter(row => row.makesSelection)
        if (selecting.length > 0)
            rows.push({text: qsTr("Select"), heading: true, enabled: false})
        selecting.forEach(add)
        openMenu(actionButton, rows, value => {
            const row = actionRows.find(r => r.id === value)
            if (row && row.needsPoints === true) // Object select: it picks the tool, and the click that follows is the request
                bar.takeObject(value)
            else
                bar.chosen = value
            bar.historyStep = -1
        }, 64, "canvasTaskActionMenu")
    }
    function chooseExpand() {
        const rows = []
        for (const side of ["left", "right", "top", "bottom"])
            for (const percent of [25, 50]) {
                const name = side === "left" ? qsTr("Left, %1%") : side === "right" ? qsTr("Right, %1%") : side === "top" ? qsTr("Top, %1%") : qsTr("Bottom, %1%")
                rows.push({text: name.arg(percent), value: side + ":" + percent, checked: expandSide === side && expandPercent === percent})
            }
        openMenu(expandButton, rows, value => { const parts = value.split(":"); bar.expandSide = parts[0]; bar.expandPercent = Number(parts[1]) }, 40, "canvasTaskExpandMenu")
    }
    // How the canvas grows: on one side, or to one of the shapes (the way round of a shape is the next button's).
    function chooseExpandShape() {
        const rows = [{text: qsTr("One side"), value: "", checked: expandRatio === ""}]
        for (const ratio of ["original", "1:1", "5:4", "4:3", "3:2", "16:9"])
            rows.push({text: ratio === "original" ? qsTr("Original") : ratio, value: ratio, checked: expandRatio === ratio,
                       note: ratio === "original" ? qsTr("A quarter more on every side") : ""})
        openMenu(expandShapeButton, rows, value => bar.expandRatio = value, 24, "canvasTaskExpandShapeMenu")
    }
    function chooseExpandTurn() {
        openMenu(expandTurnButton, [{text: qsTr("Landscape"), value: "landscape", checked: expandOrientation === "landscape"},
                                    {text: qsTr("Portrait"), value: "portrait", checked: expandOrientation === "portrait"}],
                 value => bar.expandOrientation = value, 24, "canvasTaskExpandTurnMenu")
    }
    function chooseHistory() {
        openMenu(historyButton, history.slice(0, 20).map(text => ({text: text, value: text})),
                 value => { promptField.text = value; promptField.forceActiveFocus() }, 72, "canvasTaskHistoryMenu")
    }
    // Edit workflow (design 7): the chosen action's graph, in a tab of the Graph. The error line says why it did not open.
    function editWorkflow() {
        if (actions && actions.editWorkflow(current.id ?? chosen).ok)
            workflowOpened()
    }
    function more() {
        const folded = tight ? [{text: qsTr("Advanced"), value: "advanced"},
                                {text: qsTr("Live"), value: "live", checked: liveOn, enabled: liveOffered},
                                {separator: true, enabled: false}] : []
        openMenu(moreButton, folded.concat([{text: qsTr("Another preview"), value: "reroll", enabled: liveOn},
                              {text: qsTr("Clear prompt history…"), value: "clear", enabled: history.length > 0},
                              {separator: true, enabled: false},
                              {text: qsTr("Pin position"), value: "pin", checked: spot.pinned, enabled: spot.hasPlace},
                              {text: qsTr("Reset position"), value: "resetPlace", enabled: spot.hasPlace}]),
                 value => {
                     if (value === "clear") clearAsk.open()
                     else if (value === "reroll") actions.liveReroll()
                     else if (value === "pin") spot.pinned = !spot.pinned
                     else if (value === "resetPlace") spot.reset()
                     else if (value === "advanced") advancedPopover.openFor(moreButton)
                     else if (value === "live") setLive(!liveOn)
                 }, 48, "canvasTaskMoreMenu")
    }
    function advanced() {
        if (advancedPopover.opened)
            advancedPopover.close()
        else
            advancedPopover.openFor(advancedButton)
    }

    // The shimmer on the selection while it is redrawn: the accent's dashes marching on the dark halo of the frame.
    Shape {
        id: shimmer
        objectName: "canvasTaskShimmer"
        anchors.fill: parent
        visible: bar.showsBusy && bar.selection !== null
        opacity: bar.actions !== null && bar.actions.liveFrame !== "" ? 0.5 : 1 // dimmed while a frame shows in the selection
        readonly property rect b: bar.selectionBox
        property real offset: 0
        NumberAnimation on offset {
            running: shimmer.visible
            from: 0
            to: 14
            duration: 700
            loops: Animation.Infinite
        }
        ShapePath {
            strokeColor: Qt.rgba(0, 0, 0, 0.6)
            strokeWidth: 3
            fillColor: "transparent"
            startX: shimmer.b.left; startY: shimmer.b.top
            PathLine { x: shimmer.b.right; y: shimmer.b.top }
            PathLine { x: shimmer.b.right; y: shimmer.b.bottom }
            PathLine { x: shimmer.b.left; y: shimmer.b.bottom }
            PathLine { x: shimmer.b.left; y: shimmer.b.top }
        }
        ShapePath {
            strokeColor: bar.look.accent
            strokeWidth: 2
            strokeStyle: ShapePath.DashLine
            dashPattern: [4, 3]
            dashOffset: shimmer.offset
            fillColor: "transparent"
            startX: shimmer.b.left; startY: shimmer.b.top
            PathLine { x: shimmer.b.right; y: shimmer.b.top }
            PathLine { x: shimmer.b.right; y: shimmer.b.bottom }
            PathLine { x: shimmer.b.left; y: shimmer.b.bottom }
            PathLine { x: shimmer.b.left; y: shimmer.b.top }
        }
    }

    Shadow {
        target: box
        level: 2
        look: bar.look
    }
    Rectangle {
        id: box
        objectName: "canvasTaskBox"
        readonly property real inset: 2 * bar.u
        width: bar.docked ? Math.max(0, Math.min(bar.roomWidth - 8 * bar.u, 150 * bar.u)) : Math.min(bar.width - 8 * bar.u, 150 * bar.u)
        height: column.implicitHeight + 2 * inset
        // Under the selection, 2u clear; above it when there is no room; at the foot when neither fits (design 4).
        readonly property real below: bar.selectionBox.y + bar.selectionBox.height + 2 * bar.u
        readonly property real above: bar.selectionBox.y - 2 * bar.u - height
        readonly property real foot: bar.height - 4 * bar.u - height
        readonly property real autoX: bar.selection === null ? (bar.width - width) / 2
         : Math.max(4 * bar.u, Math.min(bar.width - 4 * bar.u - width, bar.selectionBox.x + (bar.selectionBox.width - width) / 2))
        readonly property real autoY: bar.selection === null ? foot : below <= foot ? below : above >= 4 * bar.u ? above : foot
        // Moved by the person (#381): its remembered place, or the pointer's while the grip drags it, held inside the area.
        readonly property bool placed: !bar.docked && (bar.spot !== null && bar.spot.hasPlace || grip.dragging)
        x: bar.docked ? bar.roomX + (bar.roomWidth - width) / 2 : placed ? grip.position.x : autoX
        y: bar.docked ? foot : placed ? grip.position.y : autoY
        radius: bar.look.popupCorner
        color: bar.look.popup
        border.width: 1
        border.color: bar.look.hairline
        // The bar takes the pointer over itself only (a press here never draws a rectangle under it); the picture keeps it
        // everywhere else.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
        }
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            id: column
            x: box.inset
            y: box.inset
            width: box.width - 2 * box.inset
            spacing: bar.u
            GridLayout {
                objectName: "canvasTaskMainRow"
                Layout.fillWidth: true
                columnSpacing: bar.u
                rowSpacing: bar.u
                // The grip (#381): drag to move the bar anywhere over the picture; kept, and held inside the area.
                Item {
                    id: gripBox
                    objectName: "canvasTaskGripBox"
                    Layout.row: 0
                    Layout.column: 0
                    visible: !bar.tight // docked there: it stays where it is
                    Layout.preferredWidth: 4 * bar.u
                    Layout.preferredHeight: 7 * bar.u
                    HoverHandler { id: gripHover }
                    ToolTip.visible: gripHover.hovered && !grip.dragging
                    ToolTip.delay: bar.look.tooltipDelay
                    ToolTip.text: bar.spot !== null && bar.spot.pinned ? qsTr("Pinned: unpin it in the ⋯ menu to move it") : qsTr("Drag to move")
                    MoveGrip {
                        id: grip
                        objectName: "canvasTaskGrip"
                        anchors.fill: parent
                        enabled: bar.spot !== null && !bar.spot.pinned
                        opacity: enabled ? 1 : 0.4
                        activeFocusOnTab: false // the focus order is the bar's own, as before
                        areaWidth: bar.width
                        areaHeight: bar.height
                        boxWidth: box.width
                        boxHeight: box.height
                        margin: 4 * bar.u
                        place: bar.spot !== null && bar.spot.hasPlace ? bar.spot.place
                             : FloatPlace.toFraction(Qt.point(box.autoX, box.autoY), grip.areaSize, grip.boxSize, grip.margin)
                        snapDistance: 3 * bar.u
                        onPlaceRequested: place => bar.spot.place = place
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Move the task bar")
                        Text {
                            textFormat: Text.PlainText
                            anchors.centerIn: parent
                            text: "⋮⋮"
                            color: bar.look.label
                            font.pixelSize: 14
                        }
                    }
                }
                ViewButton {
                    id: actionButton
                    objectName: "canvasTaskAction"
                    Layout.row: 0
                    Layout.column: 1
                    look: bar.look
                    glyph: bar.chosen === "auto" ? "wand-sparkles" : (bar.current.glyph ?? "sparkles")
                    text: bar.narrow ? "" : bar.chosen === "auto" ? qsTr("Auto") : (bar.current.name ?? "")
                    trailingGlyph: "chevron-down"
                    tip: bar.chosen === "auto" ? qsTr("Auto: picks the action from the selection and the prompt") : (bar.current.description ?? "")
                    onTapped: bar.chooseAction()
                }
                Item { // the room between the action and the rest, the field's own when it is in this row
                    Layout.row: 0
                    Layout.column: 2
                    Layout.fillWidth: true
                    Layout.horizontalStretchFactor: 1
                    visible: bar.tight
                }
                ThemedTextField {
                    id: promptField
                    objectName: "canvasTaskPrompt"
                    Layout.row: bar.tight ? 1 : 0
                    Layout.column: bar.tight ? 0 : 2
                    Layout.columnSpan: bar.tight ? 8 : 1
                    Layout.fillWidth: true
                    Layout.preferredHeight: 7 * bar.u
                    Layout.minimumWidth: bar.tight ? 0 : 24 * bar.u // alone in its row it has the row's width
                    Layout.preferredWidth: bar.tight ? 0 : -1
                    padding: bar.u
                    leftPadding: box.LayoutMirroring.enabled ? historyButton.width + bar.u : 2 * bar.u // the history button is at the field's end
                    rightPadding: box.LayoutMirroring.enabled ? 2 * bar.u : historyButton.width + bar.u
                    font.pixelSize: bar.look.labelSize
                    color: bar.look.text
                    placeholderText: bar.boundsAction ? qsTr("Describe the scene, or leave empty")
                        : bar.takesClick ? qsTr("Click or drag a box")
                        : bar.selects ? (bar.namesIt ? (bar.looksInArea ? qsTr("What to select in the area") : qsTr("Name what to select"))
                                                     : qsTr("No words needed: press Select"))
                        : bar.current.hasPrompt === false ? qsTr("No prompt needed: press Generate")
                        : bar.selection === null ? qsTr("Select an area first")
                        : bar.current.needsPrompt === false ? qsTr("Describe what to put in the selection, or leave empty")
                        : qsTr("Describe what to put in the selection")
                    maximumLength: 2000
                    Accessible.name: bar.namesIt ? qsTr("What to select") : qsTr("Prompt")
                    background: Rectangle {
                        radius: bar.look.smallCorner
                        color: bar.look.well
                        border.width: 1
                        border.color: promptField.activeFocus ? Qt.rgba(bar.look.label.r, bar.look.label.g, bar.look.label.b, 0.45) : bar.look.hairline
                    }
                    onTextEdited: if (bar.actions && bar.mine && bar.actions.error !== "") bar.actions.clearError()
                    // Enter generates; Ctrl+Enter is the Graph's Run (run.start) and passes on.
                    Keys.onReturnPressed: event => {
                        if (KitKeys.chord(event) || (event.modifiers & Qt.ShiftModifier)) {
                            event.accepted = false
                            return
                        }
                        bar.generate()
                    }
                    Keys.onEnterPressed: event => {
                        if (KitKeys.chord(event) || (event.modifiers & Qt.ShiftModifier)) {
                            event.accepted = false
                            return
                        }
                        bar.generate()
                    }
                    Keys.onUpPressed: event => { event.accepted = bar.stepHistory(true) }
                    Keys.onDownPressed: event => { event.accepted = bar.stepHistory(false) }
                    Keys.onEscapePressed: event => { event.accepted = bar.cancelIfBusy() }
                    ViewButton {
                        id: historyButton
                        objectName: "canvasTaskHistory"
                        anchors.right: parent.right
                        anchors.rightMargin: 2
                        anchors.verticalCenter: parent.verticalCenter
                        look: bar.look
                        glyph: "history"
                        flat: true
                        compact: true
                        enabled: bar.history.length > 0
                        tip: bar.history.length > 0 ? qsTr("Earlier prompts (Up and Down step through them)") : qsTr("No earlier prompts yet")
                        onTapped: bar.chooseHistory()
                    }
                }
                ViewButton {
                    id: generateButton
                    objectName: "canvasTaskGenerate"
                    Layout.row: 0
                    Layout.column: 3
                    look: bar.look
                    visible: !bar.showsBusy
                    primary: true
                    enabled: bar.blocker === ""
                    text: bar.selects ? qsTr("Select") : qsTr("Generate")
                    tip: bar.blocker !== "" ? bar.blocker : bar.selects ? qsTr("Make the selection (Enter)") : bar.liveOn ? qsTr("Keep the preview as a layer (Enter)") : qsTr("Generate into the selection (Enter)")
                    onTapped: bar.generate()
                }
                ViewButton {
                    objectName: "canvasTaskCancel"
                    Layout.row: 0
                    Layout.column: 4
                    danger: true
                    look: bar.look
                    visible: bar.showsBusy
                    text: qsTr("Cancel")
                    tip: bar.actions !== null && bar.actions.selecting ? qsTr("Stop; the selection stays as it is (Esc)") : qsTr("Stop generating; nothing is added (Esc)")
                    onTapped: bar.actions.cancel()
                }
                ViewButton {
                    id: advancedButton
                    objectName: "canvasTaskAdvancedButton"
                    Layout.row: 0
                    Layout.column: 5
                    visible: !bar.tight
                    look: bar.look
                    glyph: bar.narrow ? "settings" : ""
                    text: bar.narrow ? "" : qsTr("Advanced")
                    flat: true
                    current: advancedPopover.opened
                    accented: false
                    tip: qsTr("Advanced: the action's other settings, Count and Edit workflow")
                    onTapped: bar.advanced()
                }
                ViewButton {
                    objectName: "canvasTaskLive"
                    Layout.row: 0
                    Layout.column: 6
                    look: bar.look
                    text: qsTr("Live")
                    flat: true
                    checkable: true
                    current: bar.liveOn
                    visible: !bar.tight
                    enabled: bar.liveOffered
                    tip: bar.selects && !bar.liveOn ? qsTr("A selection has no picture to preview")
                         : bar.liveOther ? qsTr("Live is on in another canvas")
                         : bar.liveOn ? qsTr("Live is on: the preview follows your changes. Generate keeps it, Live again stops it")
                         : qsTr("Live: preview the action in the selection as you change the canvas or the prompt (uses the GPU while you edit)")
                    onTapped: bar.setLive(!bar.liveOn)
                }
                ViewButton {
                    id: moreButton
                    objectName: "canvasTaskMore"
                    Layout.row: 0
                    Layout.column: 7
                    look: bar.look
                    glyph: "ellipsis"
                    flat: true
                    tip: qsTr("More")
                    onTapped: bar.more()
                }
            }
            // A select action: how its result is put into the selection, the one chosen in the quiet marking.
            Flow {
                objectName: "canvasTaskSelectRow"
                readonly property string kitTone: "sea" // the Canvas view's: the mode that holds is in it, as the tools are (KitTone.js)
                Layout.fillWidth: true
                visible: bar.selects && !bar.takesClick // a click's mode is the options bar's row, for the tool that makes it
                spacing: bar.u
                Text {
                    textFormat: Text.PlainText
                    visible: !bar.narrow
                    height: 7 * bar.u
                    verticalAlignment: Text.AlignVCenter
                    color: bar.look.label
                    font.pixelSize: bar.look.labelSize
                    text: qsTr("Selection")
                }
                SelectModeButtons {
                    look: bar.look
                    prefix: "canvasTask"
                    tools: bar.tools
                }
                // Another choice than the four modes (they are one choice, this is a second one), so a gap of its own before it.
                Row {
                    objectName: "canvasTaskSelectInAreaChunk"
                    visible: bar.areaBounds !== null
                    Item {
                        width: bar.u
                        height: 7 * bar.u
                    }
                    ViewButton {
                        objectName: "canvasTaskSelectInArea"
                        look: bar.look
                        text: qsTr("In the area")
                        tip: bar.inArea ? qsTr("Looks only in the area you drew. Click to look in the whole picture.")
                                        : qsTr("Looks in the whole picture. Click to look only in the area you drew.")
                        accented: false
                        checkable: true
                        current: bar.inArea
                        onTapped: bar.inArea = !bar.inArea
                    }
                }
            }
            // Expand: how the canvas grows. On one side, by how much of the picture's side; or to a shape (Original, 1:1, 5:4, 4:3, 3:2, 16:9),
            // which grows the shorter axis on both sides, and a shape that has two ways round also says which. Several sides and a big jump
            // are rounds of one growth (the task bar says "n of m").
            RowLayout {
                id: expandRow
                objectName: "canvasTaskExpandRow"
                Layout.fillWidth: true
                visible: bar.boundsAction
                spacing: bar.u
                Text {
                    textFormat: Text.PlainText
                    color: bar.look.label
                    font.pixelSize: bar.look.labelSize
                    text: qsTr("Grow the canvas")
                }
                ViewButton {
                    id: expandShapeButton
                    objectName: "canvasTaskExpandShape"
                    look: bar.look
                    text: bar.expandShapeText
                    trailingGlyph: "chevron-down"
                    tip: qsTr("Grow on one side, or to a shape")
                    onTapped: bar.chooseExpandShape()
                }
                ViewButton {
                    id: expandButton
                    objectName: "canvasTaskExpand"
                    visible: bar.expandRatio === ""
                    look: bar.look
                    text: bar.expandText
                    trailingGlyph: "chevron-down"
                    tip: qsTr("The side to grow, and how much of the picture's size")
                    onTapped: bar.chooseExpand()
                }
                ViewButton {
                    id: expandTurnButton
                    objectName: "canvasTaskExpandTurn"
                    visible: bar.expandTurns
                    look: bar.look
                    text: bar.expandTurnText
                    trailingGlyph: "chevron-down"
                    tip: qsTr("Which way round the shape is")
                    onTapped: bar.chooseExpandTurn()
                }
            }
            // What there is to say, one line, with its one action: progress, the missing models, the latest version, or the
            // last error or notice. Nothing at all when there is nothing to say.
            RowLayout {
                id: statusRow
                objectName: "canvasTaskStatusRow"
                Layout.fillWidth: true
                spacing: 2 * bar.u
                readonly property string of: bar.busy && bar.actions.runTotal > 1 ? qsTr("%1 of %2").arg(bar.actions.runNumber).arg(bar.actions.runTotal) : ""
                readonly property string word: bar.showsBusy && bar.actions.selecting && bar.actions.running
                                                  ? (bar.actions.progress >= 0 ? qsTr("Selecting… %1%").arg(Math.round(bar.actions.progress * 100)) : qsTr("Selecting…"))
                                              : !bar.hushed && bar.mine && bar.actions.reading !== "" && !bar.actions.running ? bar.actions.reading
                                              : bar.showsBusy ? (bar.actions.running ? (bar.actions.progress >= 0 ? (of !== "" ? qsTr("Generating %1… %2%").arg(of).arg(Math.round(bar.actions.progress * 100))
                                                                                                                       : qsTr("Generating… %1%").arg(Math.round(bar.actions.progress * 100)))
                                                                                                             : of !== "" ? qsTr("Generating %1…").arg(of) : qsTr("Generating…"))
                                                                                : qsTr("Waiting for the GPU…"))
                                              : bar.actions && bar.actions.downloading ? qsTr("Downloading %1").arg(bar.actions.downloadText)
                                              : bar.hasWord && bar.actions.error !== "" ? bar.actions.error
                                              : bar.hasWord ? bar.actions.notice
                                              : !bar.onHead ? (bar.selects ? qsTr("Select works on the latest version.") : qsTr("Generate works on the latest version."))
                                              : bar.current.broken === true ? bar.current.reason
                                              : bar.missingPack ? bar.current.packText
                                              : bar.missingModels ? qsTr("%1 needs %n models, %2.", "", bar.current.missing).arg(bar.current.name).arg(bar.current.size)
                                                                    + (bar.license !== "" ? " " + bar.license : "")
                                                                    + (bar.onDisk !== "" ? " " + bar.onDisk : "")
                                              : bar.onDisk
                readonly property bool isError: !bar.showsBusy && bar.hasWord && bar.actions.error !== ""
                visible: word !== ""
                Text {
                    objectName: "canvasTaskStatus"
                    Layout.fillWidth: true
                    Layout.minimumHeight: 6 * bar.u
                    verticalAlignment: Text.AlignVCenter
                    wrapMode: Text.Wrap
                    color: statusRow.isError ? bar.look.error : bar.look.label
                    font.pixelSize: bar.look.labelSize
                    font.features: { "tnum": 1 }
                    textFormat: Text.PlainText // a pack's or a server's words, or an action's name
                    text: statusRow.word
                }
                Loader { // made only for an error line
                    Layout.alignment: Qt.AlignTop
                    active: statusRow.isError
                    sourceComponent: KitCopyButton {
                        objectName: "canvasTaskStatusCopy"
                        look: bar.look
                        copyText: statusRow.word
                    }
                }
                ViewButton {
                    objectName: "canvasTaskInstallPack"
                    look: bar.look
                    compact: true
                    visible: !bar.showsBusy && bar.missingPack && bar.current.packInstallable === true
                    glyph: "download"
                    text: qsTr("Install…")
                    tip: qsTr("Install the %1 pack: Settings asks first, and the pack is not trusted until you allow it").arg(bar.current.packName ?? "")
                    onTapped: bar.actions.installPack(bar.current.id)
                }
                ViewButton {
                    objectName: "canvasTaskDownload"
                    look: bar.look
                    compact: true
                    visible: !bar.showsBusy && !(bar.actions && bar.actions.downloading) && !bar.missingPack && bar.missingModels && (bar.current.download ?? "") !== ""
                             && (bar.onHead || bar.hasWord)
                    glyph: "download"
                    text: qsTr("Download")
                    tip: bar.current.download ?? ""
                    onTapped: bar.actions.download(bar.current.id)
                }
                ViewButton {
                    objectName: "canvasTaskBackToLatest"
                    look: bar.look
                    compact: true
                    visible: !bar.showsBusy && !bar.hasWord && !bar.onHead
                    text: qsTr("Back to latest")
                    tip: qsTr("Show the latest version of the canvas")
                    onTapped: bar.backToLatest()
                }
            }
        }
    }

    CanvasTaskAdvanced {
        id: advancedPopover
        look: bar.look
        actions: bar.actions
        current: bar.current
        onEditWorkflow: bar.editWorkflow()
    }

    // Clear prompt history…: asks first, Keep highlighted (the safe answer, D8).
    Question {
        id: clearAsk
        objectName: "canvasTaskClearAsk"
        onOpened: keepButton.forceActiveFocus()
        ColumnLayout {
            anchors.fill: parent
            spacing: 4 * bar.u
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: qsTr("Clear the prompt history of this project? The prompts you typed in the task bar are forgotten.")
            }
            // Keep (the safe answer, highlighted and focused), then Clear in the danger tint after the wider gap.
            KitDialogButtons {
                ThemedButton {
                    id: keepButton
                    objectName: "canvasTaskClearKeep"
                    dialogRole: "cancel"
                    text: qsTr("Keep")
                    highlighted: true
                    onClicked: clearAsk.close()
                }
                ThemedButton {
                    objectName: "canvasTaskClearYes"
                    dialogRole: "destructive"
                    text: qsTr("Clear")
                    danger: true
                    onClicked: { clearAsk.close(); bar.actions.clearHistory() }
                }
            }
        }
    }
}
