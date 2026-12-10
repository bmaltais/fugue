pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"
import "../canvas/widgets"
import "../menu"

// The stage of the App view, in the layout of ComfyUI App Mode (layout and behaviour only): the result large on the start side
// of the page, a thin progress line along the result's top edge, a toolbar over it, the size and zoom under it, and under that the takes (the
// runs of this session as thumbnails). AppView holds all the logic; this draws it.
//
//   toolbar  while a run goes: Cancel (a normal button: danger red is for deletion) and where the run is. Otherwise Run again,
//            Reuse inputs (this take's inputs back in the form), Save as…, Clear (the stage and the takes; the files stay), and "…" (Open large, Show in folder, Use as
//            input, Compare with the input)
//   result   a picture in CompareView (single mode, as the large view's): the wheel zooms about the pointer, a drag pans once
//            zoomed, a double click fits (at Fit it opens the large view), Z toggles 100%, C compares with the input picture,
//            Home or 0 fits. A video or sound plays, a text is text. While a run goes the Sampler's step picture shows when
//            there is one.
//   a list   an output that is a list (#785, spec 12.7) shows every item in a grid in place of the picture: a click picks an item (the
//            toolbar and the size line act on it), a double click opens the large view on it, and there Left and Right step through
//            the others; the arrow keys move the pick on the stage
//   under    "1392 × 752 · 100%" quietly, with Fit and 100% at the end
//   takes    AppTakes, then the shown take's inputs in one quiet line
Item {
    id: stage
    objectName: "appStage"
    required property AppView appView
    required property CanvasLook look
    readonly property real u: look.unit
    readonly property var results: appView.shownResults
    property int resultIndex: 0
    readonly property var current: results.length > 0 ? results[Math.min(resultIndex, results.length - 1)] : null
    // A list result's items (2 or more), and the one picked in the grid; a single result is its own pick.
    property int itemIndex: 0
    readonly property bool isList: current !== null && current.items !== undefined && current.items.length >= 2
    readonly property var pick: isList ? current.items[Math.min(itemIndex, current.items.length - 1)] : current
    readonly property bool isImage: pick !== null && pick.kind === "image"
    readonly property bool textIs: current !== null && !isList && current.kind === "text"
    property bool comparing: false
    // What the copy button puts on the clipboard: the message, then one line per detail (its hint after it); the detail that repeats the message adds only its hint to the first line.
    readonly property string errorReport: {
        const lines = [stage.appView.status === "failed" ? stage.appView.error : stage.notice]
        if (stage.appView.status === "failed") {
            for (const d of stage.appView.details) {
                if (d.message === lines[0]) // the headline again: only its hint is new
                    lines[0] = d.hint !== "" ? lines[0] + " " + d.hint : lines[0]
                else
                    lines.push(d.hint !== "" ? d.message + " " + d.hint : d.message)
            }
        }
        return lines.join("\n")
    }
    property var inputPicture: ({})
    readonly property bool canCompare: isImage && !isList && inputPicture.url !== undefined
    readonly property bool hasInputImage: appView.imageKey() !== ""
    property string notice
    property bool detailsOpen: false
    readonly property alias viewer: view

    // B of the Compare (AppView says which picture).
    function refreshInput() { inputPicture = appView.takeInputPicture() }
    Component.onCompleted: refreshInput()
    Connections {
        target: stage.appView
        function onValueChanged() { stage.refreshInput() }
        function onAppChanged() { stage.refreshInput(); stage.comparing = false; stage.detailsOpen = false; stage.notice = "" }
        function onRunChanged() { stage.refreshInput(); if (stage.appView.busy) stage.notice = ""; if (stage.resultIndex >= stage.results.length) stage.resultIndex = 0; if (stage.isList && stage.itemIndex >= stage.current.items.length) stage.itemIndex = 0 }
    }
    // `current` is a new object whenever the run changes (an error, another output); the pick goes back to the first item only for another result.
    property string resultKey
    onCurrentChanged: {
        const key = current === null ? "" : appView.takeIndex + ":" + current.id
        if (key !== resultKey) {
            resultKey = key
            itemIndex = 0
        }
        view.fit()
    }
    onPickChanged: view.fit()
    function toggleCompare() {
        if (comparing) {
            comparing = false
        } else if (canCompare) {
            refreshInput()
            comparing = true
        }
    }
    function toggleActual() { if (view.actual) view.fit(); else view.actualSize() }
    function openLarge() {
        if (isList) largeView.openList(current.items, itemIndex, current.label)
        else if (current !== null) largeView.openFor(current)
    }
    // Moves the picked item along the grid (the arrow keys).
    function movePick(delta) {
        if (isList) itemIndex = Math.max(0, Math.min(current.items.length - 1, itemIndex + delta))
    }

    // Keys of the stage (the large view's keymap, docs/ui-ergonomics.md D5): they reach it from the picture once it has the focus.
    Keys.onPressed: event => {
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))
            return
        if (stage.isList && [Qt.Key_Left, Qt.Key_Right, Qt.Key_Up, Qt.Key_Down].includes(event.key)) {
            const columns = Math.max(1, grid.columns)
            stage.movePick(event.key === Qt.Key_Left ? -1 : event.key === Qt.Key_Right ? 1 : event.key === Qt.Key_Up ? -columns : columns)
            event.accepted = true
            return
        }
        if (!stage.isImage || stage.isList)
            return
        const middle = Qt.point(view.width / 2, view.height / 2)
        if (event.key === Qt.Key_Z) stage.toggleActual()
        else if (event.key === Qt.Key_C) stage.toggleCompare()
        else if (event.key === Qt.Key_Home || event.key === Qt.Key_0) view.fit()
        else if (event.key === Qt.Key_1) view.actualSize()
        else if (event.key === Qt.Key_Plus || event.key === Qt.Key_Equal) view.zoomAt(middle.x, middle.y, 1.25)
        else if (event.key === Qt.Key_Minus) view.zoomAt(middle.x, middle.y, 0.8)
        else return
        event.accepted = true
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: stage.u

        RowLayout {
            id: toolbar
            objectName: "appToolbar"
            Layout.fillWidth: true
            Layout.maximumHeight: 7 * stage.u // a layout with nothing visible would otherwise take the room
            visible: stage.appView.busy || stage.current !== null || stage.appView.canClear
            spacing: stage.u
            KitChip {
                objectName: "appCancel"
                danger: true // stops running work: the red tint (docs/canvas-look.md 11)
                look: stage.look
                pill: true
                text: qsTr("Cancel this run")
                glyph: "x"
                bordered: true
                visible: stage.appView.busy
                onTapped: stage.appView.cancel()
            }
            Text {
                textFormat: Text.PlainText
                objectName: "appProgressText"
                Layout.fillWidth: true
                visible: stage.appView.busy
                text: stage.appView.status === "waiting" ? qsTr("Waiting for its turn…")
                    : stage.appView.liveStage === "thinking" ? qsTr("Thinking…")
                    : stage.appView.liveStage === "writing" ? qsTr("Writing…")
                    : stage.appView.progress >= 0 && stage.appView.progressItems >= 2
                      ? qsTr("Working… item %1 of %2 · %3%").arg(stage.appView.progressItem + 1).arg(stage.appView.progressItems).arg(Math.round(stage.appView.progress * 100))
                    : stage.appView.progress >= 0 ? qsTr("Working… %1%").arg(Math.round(stage.appView.progress * 100))
                    : qsTr("Working…")
                color: stage.look.label
                font.pixelSize: stage.look.labelSize
                elide: Text.ElideRight
            }
            KitChip {
                objectName: "appRunAgain"
                look: stage.look
                pill: true
                text: qsTr("Run again")
                glyph: "refresh-cw"
                visible: !stage.appView.busy && stage.appView.takeIndex >= 0
                enabled: stage.appView.canRun
                tip: qsTr("Run again with this take's inputs")
                onTapped: stage.appView.runAgain(stage.appView.takeIndex)
            }
            KitChip {
                objectName: "appReuseInputs"
                look: stage.look
                pill: true
                text: qsTr("Reuse inputs")
                glyph: "undo-2"
                visible: !stage.appView.busy && stage.appView.takeIndex >= 0
                tip: qsTr("Put this take's inputs back in the form")
                onTapped: stage.appView.reuseInputs(stage.appView.takeIndex)
            }
            KitChip {
                objectName: "appSaveAs"
                look: stage.look
                pill: true
                glyph: "download"
                visible: stage.pick !== null && stage.pick.kind !== "text" && !stage.appView.busy
                tip: qsTr("Save a copy as…")
                onTapped: {
                    saver.suggestedName = decodeURIComponent(String(stage.pick.full).split("/").pop())
                    saver.open()
                }
            }
            KitChip {
                objectName: "appClear"
                look: stage.look
                pill: true
                text: qsTr("Clear")
                glyph: "x"
                enabled: stage.appView.canClear
                visible: stage.appView.canClear
                tip: qsTr("Clear the results and the takes from this screen; the files stay saved (Results)")
                onTapped: stage.appView.clearResults()
            }
            KitChip {
                objectName: "appMore"
                look: stage.look
                pill: true
                glyph: "ellipsis"
                visible: stage.current !== null && !stage.appView.busy
                tip: qsTr("More")
                onTapped: {
                    const at = mapToItem(Overlay.overlay, 0, height)
                    more.wantX = at.x
                    more.wantY = at.y
                    more.anchorHeight = height
                    more.open()
                }
                WidgetMenu {
                    id: more
                    objectName: "appMoreMenu"
                    look: stage.look
                    parent: Overlay.overlay
                    entries: [
                        { text: qsTr("Open large"), value: "large", enabled: stage.isImage },
                        { text: qsTr("Show in folder"), value: "folder", enabled: stage.pick !== null && stage.pick.kind !== "text" },
                        { text: qsTr("Use as input"), value: "input", enabled: stage.isImage && stage.hasInputImage },
                        { text: qsTr("Compare with the input"), value: "compare", enabled: stage.canCompare, checked: stage.comparing }
                    ]
                    onPicked: v => {
                        if (v === "large") stage.openLarge()
                        else if (v === "folder") Qt.openUrlExternally(String(stage.pick.full).replace(/\/[^/]*$/, "/")) // lint:local-path
                        else if (v === "input") stage.notice = stage.appView.useResultAsInput(stage.appView.imageKey(), stage.pick.full)
                        else if (v === "compare") stage.toggleCompare()
                    }
                }
            }
        }

        // The words of a failed run, and its Details.
        RowLayout {
            Layout.fillWidth: true
            visible: stage.appView.status === "failed" || stage.notice !== ""
            spacing: 2 * stage.u
            Text {
                textFormat: Text.PlainText
                objectName: "appError"
                Layout.fillWidth: true
                text: stage.appView.status === "failed" ? stage.appView.error : stage.notice
                color: stage.look.error
                font.pixelSize: stage.look.textSize
                wrapMode: Text.Wrap
            }
            KitCopyButton {
                objectName: "appErrorCopy"
                look: stage.look
                Layout.alignment: Qt.AlignTop
                copyText: stage.errorReport
            }
            KitChip {
                objectName: "appDetails"
                look: stage.look
                pill: true
                text: qsTr("Details")
                glyph: stage.detailsOpen ? "chevron-up" : "chevron-down"
                current: stage.detailsOpen
                visible: stage.appView.status === "failed"
                         && (stage.appView.details.length > 1 || (stage.appView.details.length === 1 && stage.appView.details[0].hint !== ""))
                onTapped: stage.detailsOpen = !stage.detailsOpen
            }
        }
        Column {
            objectName: "appDetailsList"
            Layout.fillWidth: true
            visible: stage.detailsOpen && stage.appView.status === "failed"
            spacing: stage.u
            Repeater {
                model: stage.appView.details
                delegate: Text {
                    textFormat: Text.PlainText
                    required property var modelData
                    width: parent.width
                    text: modelData.hint !== "" ? modelData.message + " " + modelData.hint : modelData.message
                    color: stage.look.label
                    font.pixelSize: stage.look.labelSize
                    wrapMode: Text.Wrap
                }
            }
        }

        // The run ended at a Pause or Choose Images (9.10): what it holds (the pictures to pick from, or the value), what it asks, and
        // Continue, which runs the rest of the workflow from there with the same seeds.
        Rectangle {
            id: waitingBox
            objectName: "appWaiting"
            readonly property var waiting: stage.appView.waiting
            visible: waiting.node !== undefined
            Layout.fillWidth: true
            Layout.preferredHeight: visible ? 36 * stage.u : 0
            radius: stage.look.params.cornerWell * stage.look.unit
            color: stage.look.well
            border.width: 1 // the attention colour: the run waits for you (#1129)
            border.color: stage.look.attention
            clip: true
            ColumnLayout {
                anchors.fill: parent
                anchors.margins: stage.u
                spacing: stage.u
                RowLayout {
                    Layout.fillWidth: true
                    Text {
                        objectName: "appWaitingText"
                        Layout.fillWidth: true
                        text: waitingBox.waiting.say ?? ""
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        color: stage.look.text
                        font.pixelSize: stage.look.textSize
                    }
                    KitChip {
                        objectName: "appContinue"
                        look: stage.look
                        text: qsTr("Continue")
                        glyph: "play"
                        bordered: true
                        attention: true
                        dimmed: waitingBox.waiting.enabled !== true
                        tip: waitingBox.waiting.enabled === true ? qsTr("Run the rest of the workflow with this") : qsTr("Pick at least one picture first")
                        onTapped: if (waitingBox.waiting.enabled === true) stage.appView.continueWaiting()
                    }
                }
                Text {
                    Layout.fillWidth: true
                    visible: (waitingBox.waiting.text ?? "") !== ""
                    text: waitingBox.waiting.text ?? ""
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    maximumLineCount: 6
                    elide: Text.ElideRight
                    color: stage.look.label
                    font.pixelSize: stage.look.labelSize
                }
                GridView {
                    id: waitingGrid
                    objectName: "appWaitingGrid"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    visible: count > 0
                    clip: true
                    model: waitingBox.waiting.items ?? []
                    readonly property int columns: Math.max(1, Math.floor(width / (20 * stage.u)))
                    cellWidth: width / columns
                    cellHeight: cellWidth
                    delegate: Item {
                        id: pickCell
                        required property var modelData
                        required property int index
                        width: waitingGrid.cellWidth
                        height: waitingGrid.cellHeight
                        objectName: "appWaitingItem" + index
                        Accessible.role: Accessible.CheckBox
                        Accessible.name: qsTr("Item %1 of %2").arg(index + 1).arg(waitingGrid.count)
                        Accessible.checked: pickCell.modelData.picked === true
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: stage.u / 2
                            radius: stage.look.smallCorner
                            color: stage.look.popup
                            clip: true
                            Image {
                                anchors.fill: parent
                                source: pickCell.modelData.url
                                fillMode: Image.PreserveAspectFit
                                asynchronous: true
                                cache: false
                                sourceSize.width: 2 * parent.width
                            }
                            Rectangle {
                                anchors.fill: parent
                                radius: parent.radius
                                color: "transparent"
                                border.width: pickCell.modelData.picked === true ? 3 : 1
                                border.color: pickCell.modelData.picked === true ? stage.look.accent : stage.look.hairline
                            }
                        }
                        MouseArea {
                            anchors.fill: parent
                            onClicked: stage.appView.togglePick(pickCell.index)
                        }
                    }
                }
            }
        }

        // Which result, when the app has more than one.
        RowLayout {
            Layout.fillWidth: true
            visible: stage.results.length > 1
            spacing: stage.u
            Repeater {
                model: stage.results
                delegate: KitChip {
                    required property var modelData
                    required property int index
                    look: stage.look
                    pill: true
                    text: modelData.label
                    current: stage.resultIndex === index
                    onTapped: stage.resultIndex = index
                }
            }
        }

        // The result.
        Rectangle {
            id: well
            objectName: "appResultWell"
            Layout.fillWidth: true
            Layout.fillHeight: true
            radius: stage.look.params.cornerWell * stage.look.unit
            color: stage.look.well
            clip: true

            Text {
                textFormat: Text.PlainText
                objectName: "appEmpty"
                anchors.centerIn: parent
                width: parent.width - 8 * stage.u
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                visible: stage.current === null && !stage.appView.busy
                text: qsTr("Fill in the inputs and press Run. The result appears here, and every run of this session under it.")
                color: stage.look.label
                font.pixelSize: stage.look.textSize
            }
            CompareView {
                id: view
                objectName: "appResultViewer"
                anchors.fill: parent
                look: stage.look
                visible: stage.isImage && !stage.isList
                mode: stage.comparing ? "slider" : "single"
                sourceA: stage.isImage && !stage.isList ? stage.current.full : ""
                sizeA: stage.isImage && !stage.isList ? Qt.size(stage.current.width, stage.current.height) : Qt.size(0, 0)
                labelA: stage.isImage && !stage.isList ? stage.current.label : ""
                sourceB: stage.comparing ? stage.inputPicture.url : ""
                sizeB: stage.comparing ? Qt.size(stage.inputPicture.width, stage.inputPicture.height) : Qt.size(0, 0)
                labelB: qsTr("Input")
                // Where the input sits in the result, when the app says (Expand): A shows whole, B at its place in it.
                placeB: stage.comparing && stage.isImage ? stage.appView.inputPlacement(stage.current.width, stage.current.height)
                                                          : Qt.rect(0, 0, 0, 0)
                chrome: stage.comparing
                showZoom: true
                background: "transparent"
                onActivated: if (!stage.comparing) { if (actual || zoom > 1) fit(); else stage.openLarge() }
                Accessible.role: Accessible.Graphic
                Accessible.name: stage.isImage ? stage.current.label : ""
            }
            Loader {
                anchors.fill: parent
                anchors.margins: 2 * stage.u
                active: stage.current !== null && !stage.isList && (stage.current.kind === "video" || stage.current.kind === "audio")
                sourceComponent: MediaView {
                    look: stage.look
                    source: stage.current.url
                    kind: stage.current.kind
                    label: stage.current.text
                }
            }
            Flickable {
                id: textResult
                objectName: "appTextResult"
                anchors { fill: parent; margins: 3 * stage.u; bottomMargin: cutRow.visible ? cutRow.height + 4 * stage.u : 3 * stage.u }
                visible: stage.textIs
                contentHeight: textWords.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: FugueScrollBar { look: stage.look }
                activeFocusOnTab: visible && interactive
                interactive: contentHeight > height
                Keys.onUpPressed: contentY = Math.max(0, contentY - 8 * stage.u)
                Keys.onDownPressed: contentY = Math.max(0, Math.min(contentHeight - height, contentY + 8 * stage.u))
                TextEdit {
                    id: textWords
                    objectName: "appTextWords"
                    readOnly: true
                    selectByMouse: true // what was written is there to be copied
                    selectionColor: stage.look.accent
                    selectedTextColor: stage.look.accentForeground
                    width: textResult.width - 3 * stage.u // always clear of the bar: a width that followed it would decide whether it shows
                    text: stage.textIs ? stage.current.text : ""
                    textFormat: TextEdit.PlainText // a model's words, never markup
                    color: stage.look.text
                    font.pixelSize: stage.look.textSize
                    wrapMode: TextEdit.Wrap
                }
            }
            // A very long text shows its start: what is selected there is not the whole, and the button has the whole.
            RowLayout {
                id: cutRow
                objectName: "appTextCut"
                anchors { left: parent.left; right: parent.right; bottom: parent.bottom; margins: 2 * stage.u }
                visible: stage.textIs && stage.current.whole !== undefined
                spacing: stage.u
                Text {
                    Layout.fillWidth: true
                    text: cutRow.visible ? qsTr("The first %1 of %2 characters").arg(stage.current.text.length.toLocaleString(Qt.locale(), "f", 0)).arg(stage.current.whole.length.toLocaleString(Qt.locale(), "f", 0)) : ""
                    textFormat: Text.PlainText
                    color: stage.look.label
                    font.pixelSize: stage.look.labelSize
                    elide: Text.ElideRight
                }
                KitCopyButton {
                    objectName: "appTextCopyWhole"
                    look: stage.look
                    copyText: cutRow.visible ? stage.current.whole : ""
                    tip: copied ? qsTr("Copied") : qsTr("Copy the whole text")
                }
            }
            // A list result (#785): every item in a grid of its own; a click picks one, a double click opens it large.
            GridView {
                id: grid
                objectName: "appResultGrid"
                anchors.fill: parent
                anchors.margins: stage.u
                visible: stage.isList
                clip: true
                model: stage.isList ? stage.current.items : []
                // Cells of about 28u (112 px at the default size), as many across as fit.
                readonly property int columns: Math.max(1, Math.floor(width / (28 * stage.u)))
                cellWidth: width / columns
                cellHeight: cellWidth
                interactive: contentHeight > height
                Accessible.role: Accessible.List
                Accessible.name: stage.isList ? qsTr("%1 items").arg(stage.current.items.length) : ""
                delegate: Item {
                    id: gridCell
                    required property var modelData
                    required property int index
                    width: grid.cellWidth
                    height: grid.cellHeight
                    objectName: "appResultItem" + index
                    Accessible.role: Accessible.ListItem
                    Accessible.name: qsTr("Item %1 of %2").arg(index + 1).arg(grid.count)
                    Accessible.selected: stage.itemIndex === index
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: stage.u / 2
                        radius: stage.look.smallCorner
                        color: stage.look.popup
                        clip: true
                        Image {
                            anchors.fill: parent
                            visible: gridCell.modelData.kind === "image"
                            source: visible ? gridCell.modelData.url : ""
                            fillMode: Image.PreserveAspectFit
                            asynchronous: true
                            cache: false
                            sourceSize.width: 2 * parent.width
                        }
                        Text {
                            anchors { fill: parent; margins: stage.u }
                            visible: gridCell.modelData.kind !== "image"
                            text: gridCell.modelData.text
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            elide: Text.ElideRight
                            color: stage.look.text
                            font.pixelSize: stage.look.labelSize
                        }
                        Rectangle {
                            anchors.fill: parent
                            radius: parent.radius
                            color: "transparent"
                            border.width: stage.itemIndex === gridCell.index ? 2 : 1
                            border.color: stage.itemIndex === gridCell.index ? stage.look.text : stage.look.hairline
                        }
                    }
                    MouseArea {
                        anchors.fill: parent
                        onClicked: { stage.itemIndex = gridCell.index; stage.forceActiveFocus() }
                        onDoubleClicked: { stage.itemIndex = gridCell.index; stage.openLarge() }
                    }
                }
            }
            // The step picture of a run going, over what was there, or the words its text model writes (#837): those only where there
            // is no result yet or it is a text too, so a picture stays while the next one's prompt is written.
            Rectangle {
                id: live
                anchors.fill: parent
                readonly property bool writes: stage.appView.liveFrame === "" && stage.appView.liveText !== ""
                                               && (stage.current === null || stage.textIs)
                visible: stage.appView.busy && (stage.appView.liveFrame !== "" || writes || stage.current === null)
                color: stage.look.well
                Image {
                    objectName: "appLiveFrame"
                    anchors { fill: parent; margins: 2 * stage.u }
                    visible: stage.appView.liveFrame !== ""
                    source: stage.appView.liveFrame
                    fillMode: Image.PreserveAspectFit
                    cache: false
                }
                LiveWords {
                    objectName: "appLiveText"
                    anchors { fill: parent; margins: 3 * stage.u }
                    visible: live.writes
                    text: live.writes ? stage.appView.liveText : ""
                    look: stage.look
                    pixelSize: stage.look.textSize
                }
                Text {
                    textFormat: Text.PlainText
                    anchors.centerIn: parent
                    visible: stage.appView.liveFrame === "" && !live.writes
                    text: stage.appView.status === "waiting" ? qsTr("Waiting for its turn…")
                        : stage.appView.liveStage === "thinking" ? qsTr("Thinking…")
                        : stage.appView.liveStage === "writing" ? qsTr("Writing…") : qsTr("Working…")
                    color: stage.look.label
                    font.pixelSize: stage.look.textSize
                }
            }
            // A thin line of progress along the top edge of the well, over the picture: in a row of its own above the toolbar it
            // pushed the toolbar down from the card's edge (owner, 2026-11-25).
            Rectangle {
                objectName: "appProgressLine"
                x: well.radius
                width: well.width - 2 * well.radius
                height: 2
                visible: stage.appView.busy
                color: Qt.alpha(stage.look.accent, 0.25)
                Rectangle {
                    width: parent.width * Math.max(stage.appView.status === "waiting" ? 0 : 0.02, stage.appView.progress)
                    height: parent.height
                    color: stage.look.accent
                }
            }
        }

        // The size and zoom, quietly; Fit and 100% at the end.
        RowLayout {
            Layout.fillWidth: true
            spacing: stage.u
            Text {
                textFormat: Text.PlainText
                objectName: "appSizeLine"
                Layout.fillWidth: true
                text: [stage.isList ? qsTr("Item %1 of %2").arg(stage.itemIndex + 1).arg(stage.current.items.length)
                                       + (stage.pick.width > 0 ? qsTr(" · %1 × %2").arg(stage.pick.width).arg(stage.pick.height) : "")
                      : stage.isImage ? view.sizeNotice : "", total].filter(part => part !== "").join(" · ")
                // The run's total ("Done in 1:23"): the newest take's; a take from History has none of its own.
                readonly property string total: stage.appView.takeIndex === 0 ? stage.appView.runTime : ""
                color: stage.look.label
                font.pixelSize: stage.look.labelSize
                elide: Text.ElideRight
                font.features: { "tnum": 1 }
            }
            KitChip {
                objectName: "appCompare"
                look: stage.look
                pill: true
                text: qsTr("Compare")
                glyph: "columns-2"
                current: stage.comparing
                visible: stage.canCompare || stage.comparing
                tip: qsTr("Compare with the input picture (C)")
                onTapped: stage.toggleCompare()
            }
            KitChip {
                objectName: "appFit"
                look: stage.look
                pill: true
                text: qsTr("Fit")
                glyph: "maximize-2"
                visible: stage.isImage && !stage.isList
                tip: qsTr("Fit the picture (Home)")
                onTapped: view.fit()
            }
            KitChip {
                objectName: "appActual"
                look: stage.look
                pill: true
                text: qsTr("100%")
                visible: stage.isImage && !stage.isList
                tip: qsTr("One picture pixel to one screen pixel (Z)")
                onTapped: view.actualSize()
            }
        }

        AppTakes {
            Layout.fillWidth: true
            visible: stage.appView.takes.length > 0
            appView: stage.appView
            look: stage.look
        }
        Text {
            textFormat: Text.PlainText
            objectName: "appTakeInputs"
            Layout.fillWidth: true
            visible: text !== ""
            text: stage.appView.shownInputs
            color: stage.look.label
            font.pixelSize: stage.look.captionSize
            elide: Text.ElideRight
            ToolTip.visible: inputsHover.hovered && truncated
            ToolTip.delay: stage.look.tooltipDelay
            ToolTip.text: text
            HoverHandler { id: inputsHover }
        }
    }

    FilePicker {
        id: saver
        objectName: "appSavePicker"
        title: qsTr("Save the result")
        fileMode: PortalFileDialog.SaveFile
        onAccepted: stage.notice = stage.appView.saveResult(stage.pick.full, selectedFile)
    }
    AppResultDialog {
        id: largeView
        // Paging in the large view moves the pick, so what the toolbar acts on is the item last seen.
        onIndexChanged: if (opened && stage.isList) stage.itemIndex = index
    }
}
