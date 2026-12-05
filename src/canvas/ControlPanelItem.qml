pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "widgets"

// One item of a control panel (ControlPanel.qml): "node · input" with the jump to its node and the way off the panel, and under it
// the node's own widget for that input (widgets/InputWidget.qml), live: a value set here is the node's, and a linked input reads
// where its value comes from, as on the card. A toggle's switch sits on the label's line. A result item shows what the node
// card shows (ControlPanelResult.qml). A Frame's item is its switch (FrameSwitch.qml, 5.1) under the Frame's title, with the
// check's warning below it. A broken item says what is gone.
Item {
    id: root

    // The ControlPanel, for the keys and the taps alone: what is drawn reads the canvas, which outlives a panel being taken down.
    required property var panelRoot
    required property var canvasView // the FugueCanvas
    required property int values     // the canvas's: bumps when a node's data changes
    required property int section
    required property int row
    required property var item      // {frame, node, type, input, status}, see CanvasModel::panels
    readonly property CanvasLook look: canvasView.look
    readonly property var model: canvasView.model
    readonly property real u: look.unit
    readonly property bool full: canvasView.tier === 0
    readonly property bool isFrame: (item.frame ?? "") !== ""
    readonly property bool isResult: !isFrame && item.input === ""
    readonly property bool ok: item.status === "ok"
    readonly property bool live: ok && !isResult && !isFrame
    // A Frame's switch as the canvas has it; its warning's words, empty for none.
    readonly property var frameInfo: isFrame && ok ? canvasView.switches[item.frame] : undefined
    readonly property bool frameToggle: isFrame && ok
    // A result item's data, read again when the graph or a node's data changes, as the rest.
    readonly property var preview: {
        const changes = [model.widgets.graphRevision, values]
        return isResult && ok ? model.resultPreview(item.node) : null
    }
    readonly property bool opens: preview !== null && preview.viewer !== ""
    readonly property bool picture: preview !== null && preview.kind === "picture"
    // The node whose result is shown, told to the canvas: a file's preview is made only for a node that was asked for, and a
    // card off screen has not asked (CanvasModel::noteRowsMade). Asked again after the node list is made anew.
    readonly property string shownResult: isResult && ok ? item.node : ""
    function askPreview() {
        if (shownResult !== "")
            model.noteRowsMade(shownResult)
    }
    onShownResultChanged: askPreview()
    Connections {
        target: root.model.nodes
        enabled: root.isResult
        function onModelReset() { root.askPreview() }
    }

    // The node's title and the input's port, read again when the graph or a node's data changes.
    readonly property var read: {
        const changes = [model.widgets.graphRevision, values]
        return {
            title: isFrame ? "" : item.status === "node_missing" ? item.node : model.nodeTitle(item.node),
            port: live ? model.inputPort(item.node, item.input) : ({})
        }
    }
    // Kept over a moment when the port is not there (the node going), until the item is made again.
    property var port: ({})
    onReadChanged: if (read.port.name !== undefined) port = read.port
    Component.onCompleted: {
        if (read.port.name !== undefined)
            port = read.port
        askPreview()
    }

    readonly property bool hasPort: port.name !== undefined
    readonly property bool toggle: frameToggle || (live && hasPort && port.widgetType === "toggle" && !port.wired && port.setOnGroup !== true)
    readonly property bool tall: live && hasPort && port.widgetType === "multiline" && !port.wired
    // What InputWidget makes its parts from once: the widget is made again when one of these changes.
    readonly property string face: hasPort ? [item.node, item.input, port.widgetType, port.wired, port.setOnGroup === true].join("|") : ""
    readonly property real line: 6 * u
    readonly property string inputName: isResult ? qsTr("Result") : hasPort ? port.label : item.input
    readonly property string frameName: frameInfo?.title || qsTr("Frame")
    readonly property string frameWarning: (frameSwitch.item as FrameSwitch)?.warning ?? ""
    readonly property string problem: item.status === "frame_missing" ? qsTr("The Frame is gone.")
                                    : item.status === "node_missing" ? qsTr("The node is gone.")
                                    : item.status === "type_differs" ? qsTr("The node is of another type now.")
                                    : item.status === "input_missing" ? qsTr("The node has no input “%1” any more.").arg(item.input)
                                    : ""

    // The widget's focus stop, null when there is nothing to set; a result's is there whatever it holds, so the keys stay on it
    // through a run.
    readonly property Item control: full && (preview !== null || frameToggle || (live && hasPort && !port.wired && port.setOnGroup !== true)) ? stop : null
    // Opens what a double click on the node's card would; `from` has the keys again after.
    function openResult(from) {
        if (opens)
            canvasView.openViewer(preview.viewer, item.node, from)
    }
    function widget() { return widgets.count > 0 ? widgets.itemAt(0) as InputWidget : null }
    // What Tab stops at here, in reading order.
    function stops() {
        const buttons = [jumpButton, removeButton]
        return control === null ? buttons : toggle ? [control].concat(buttons) : buttons.concat([control])
    }

    objectName: "controlPanelItem-" + (isFrame ? "frame-" + item.frame : item.node + "-" + (isResult ? "result" : item.input))
    height: line + (toggle ? 0 : slot.height) + (warningText.visible ? warningText.implicitHeight + u : 0)

    HoverHandler { id: hover }
    // The jump and the remove show for the pointer or the keys over the item; a broken item always offers them.
    readonly property bool aimed: !ok || hover.hovered || jumpButton.activeFocus || removeButton.activeFocus || stop.activeFocus

    Text {
        objectName: "controlPanelItemLabel"
        visible: root.full
        width: (root.toggle ? slot.x : openButton.visible ? openButton.x : jumpButton.x) - root.u
        height: root.line
        verticalAlignment: Text.AlignVCenter
        horizontalAlignment: Text.AlignLeft
        text: root.isFrame ? qsTr("%1 · %2").arg(root.frameName).arg(root.frameInfo?.state === "mixed" ? qsTr("Frame, some bypassed") : qsTr("Frame"))
                           : qsTr("%1 · %2").arg(root.read.title).arg(root.inputName)
        elide: Text.ElideRight
        textFormat: Text.PlainText
        color: root.look.label
        font.pixelSize: root.look.labelSize
        HoverHandler { id: labelHover }
        ToolTip.visible: labelHover.hovered && (truncated || (root.hasPort && (root.port.description || "") !== ""))
        ToolTip.delay: root.look.tooltipDelay
        ToolTip.text: text + (root.hasPort && (root.port.description || "") !== "" ? "\n" + root.port.description : "")
    }
    // By the keys it is Enter on the result under it: no stop of its own.
    ViewButton {
        id: openButton
        objectName: "controlPanelOpen"
        activeFocusOnTab: false
        visible: root.full && root.opens
        opacity: root.aimed ? 1 : 0
        x: root.width - 3 * root.line - 3 * root.u
        width: root.line
        look: root.look
        glyph: "maximize-2"
        tip: qsTr("Open")
        compact: true
        flat: true
        onTapped: root.openResult(null)
    }
    ViewButton {
        id: jumpButton
        objectName: "controlPanelJump"
        activeFocusOnTab: false
        visible: root.full && root.item.status !== "node_missing" && root.item.status !== "frame_missing"
        opacity: root.aimed ? 1 : 0
        // The remove is apart from it, twice the gap of the rest (docs/ui-ergonomics.md, Destructive).
        x: root.width - 2 * root.line - 2 * root.u
        width: root.line
        look: root.look
        glyph: "corner-down-right"
        tip: root.isFrame ? qsTr("Go to the Frame") : qsTr("Go to the node")
        compact: true
        flat: true
        onTapped: {
            root.panelRoot.leave()
            if (root.isFrame)
                root.model.revealFrame(root.item.frame)
            else
                root.model.reveal(root.item.node)
        }
    }
    ViewButton {
        id: removeButton
        objectName: "controlPanelRemove"
        activeFocusOnTab: false
        visible: root.full
        opacity: root.aimed ? 1 : 0
        x: root.width - root.line
        width: root.line
        look: root.look
        glyph: "x"
        tip: qsTr("Remove from panel")
        compact: true
        flat: true
        onTapped: root.panelRoot.removeItem(root.section, root.row)
    }

    Item {
        id: slot
        // A toggle's switch at the end of the label's line, before the two buttons; anything else across the line under it.
        x: root.toggle ? root.width - 2 * root.line - 4 * root.u - width : 0
        y: root.toggle ? 0 : root.line
        width: root.frameToggle ? 11 * root.u : root.toggle ? 32 : root.width
        height: root.toggle ? root.line : root.tall ? 19 * root.u : root.problem !== "" ? Math.max(root.line, problemText.implicitHeight + 2 * root.u)
              : result.item ? (result.item as ControlPanelResult).implicitHeight : root.line
        z: root.widget()?.editingText ? 1 : 0

        Loader {
            id: result
            active: root.preview !== null
            visible: root.full || root.picture
            width: slot.width
            sourceComponent: ControlPanelResult {
                canvasView: root.canvasView
                nodeId: root.item.node
                // Held over the moment the item stops being a result's (the node going), until this is unloaded.
                preview: root.preview ?? root.model.resultPreview("")
                full: root.full
                onPressed: (from, x, y, button) => {
                    root.panelRoot.take()
                    if (button === Qt.RightButton)
                        root.panelRoot.openMenu(-1, from, x, y, false)
                }
                onActivated: root.openResult(null)
            }
        }
        Loader {
            id: frameSwitch
            active: root.frameToggle
            y: Math.round((slot.height - height) / 2)
            sourceComponent: FrameSwitch {
                objectName: "controlPanelFrameSwitch"
                activeFocusOnTab: false
                visible: root.full
                look: root.look
                model: root.model
                frame: root.item.frame
                info: root.frameInfo
            }
        }
        Repeater {
            id: widgets
            model: root.face !== "" && root.live ? [root.face] : []
            delegate: InputWidget {
                id: made
                objectName: "controlPanelWidget"
                visible: root.full
                y: root.toggle ? Math.round((slot.height - height) / 2) : 0
                width: slot.width
                height: root.toggle ? 20 : slot.height
                compact: true
                edits: root.model.widgets
                nodeId: root.item.node
                port: root.port
                look: root.look
                canvasView: root.canvasView
                row: root
                tabTo: step => root.panelRoot.tabFrom(stop, step)
                ToolTip.visible: widgetHover.hovered && valueCut
                ToolTip.delay: root.look.tooltipDelay
                ToolTip.text: valueText
                HoverHandler { id: widgetHover }
            }
        }
        // The caption line of a multiline well, as on the card (the field typed into draws its own over it).
        Text {
            objectName: "controlPanelCaption"
            visible: root.full && root.tall && !(root.widget()?.editingText ?? false)
            x: 2 * root.u
            width: parent.width - 4 * root.u
            height: 16
            verticalAlignment: Text.AlignVCenter
            horizontalAlignment: Text.AlignLeft
            text: root.tall ? root.port.label : ""
            elide: Text.ElideRight
            textFormat: Text.PlainText
            color: root.look.label
            font.pixelSize: root.look.textSize
        }
        // The widget's place in the Tab order (it takes no focus of its own until it is typed into), and its keys: Enter or Space
        // acts as a click on it does, Alt+Down opens what the control at its end opens (a seed's modes, a file's picker), the
        // arrows step a number and set a switch.
        Item {
            id: stop
            objectName: "controlPanelStop"
            anchors.fill: parent
            enabled: root.control !== null
            // A result: Enter or Space opens it, Left and Right step through a list's items.
            function resultKey(key) {
                if (key === Qt.Key_Return || key === Qt.Key_Enter || key === Qt.Key_Space)
                    root.openResult(stop)
                else if (root.preview.items.length >= 2 && (key === Qt.Key_Left || key === Qt.Key_Right))
                    root.model.setItem(root.item.node, root.preview.item + (key === Qt.Key_Right ? 1 : -1))
                else
                    return false
                return true
            }
            Keys.onPressed: event => {
                if (!root.panelRoot.takes(event))
                    return
                if (root.frameToggle && activeFocus) {
                    // Enter or Space presses the switch; Left and Down turn the Frame off, Right and Up on.
                    if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space)
                        root.model.toggleFrameSwitch(root.item.frame)
                    else if (event.key === Qt.Key_Right || event.key === Qt.Key_Up)
                        root.model.setFrameSwitch(root.item.frame, true)
                    else if (event.key === Qt.Key_Left || event.key === Qt.Key_Down)
                        root.model.setFrameSwitch(root.item.frame, false)
                    else
                        return
                    event.accepted = true
                    return
                }
                if (root.preview !== null && activeFocus) {
                    event.accepted = resultKey(event.key)
                    return
                }
                const widget = root.widget()
                if (!widget || !activeFocus)
                    return
                const numeric = ["spin", "slider", "seed"].indexOf(widget.kind) >= 0
                const forward = event.key === Qt.Key_Up || event.key === (widget.mirrored ? Qt.Key_Left : Qt.Key_Right)
                const back = event.key === Qt.Key_Down || event.key === (widget.mirrored ? Qt.Key_Right : Qt.Key_Left)
                if (event.key === Qt.Key_Down && (event.modifiers & Qt.AltModifier)) {
                    widget.keyHome = stop
                    widget.clicked(widget.fromStart(widget.width - (widget.pasteable ? widget.pasteWidth + widget.pad : 0) - 2), widget.height / 2)
                } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
                    widget.keyHome = stop
                    if (widget.tall)
                        widget.openEditor()
                    else
                        widget.clicked(widget.width / 2, widget.height / 2)
                } else if (numeric && (forward || back)) {
                    widget.edits.setValue(widget.nodeId, widget.name, widget.edits.stepped(widget.nodeId, widget.name, widget.number, forward ? 1 : -1))
                } else if (widget.kind === "toggle" && (forward || back)) {
                    widget.edits.setValue(widget.nodeId, widget.name, forward)
                } else {
                    return
                }
                event.accepted = true
            }
            Rectangle {
                visible: stop.activeFocus && FocusInput.keyboard
                anchors.fill: parent
                anchors.margins: root.toggle ? 0 : -2
                radius: (root.widget()?.radius ?? root.look.smallCorner) + (root.toggle ? 0 : 2)
                color: "transparent"
                border.width: 2
                border.color: root.look.accent
            }
        }
        // A broken item says what is missing.
        Rectangle {
            objectName: "controlPanelNote"
            visible: root.full && root.problem !== ""
            anchors.fill: parent
            radius: root.look.smallCorner
            color: root.look.well
            border.width: 1
            border.color: root.look.hairlineStrong
            Glyph {
                id: warning
                x: 2 * root.u
                anchors.verticalCenter: parent.verticalCenter
                look: root.look
                name: "triangle-alert"
                color: root.look.error
                font.pixelSize: 12
            }
            Text {
                id: problemText
                objectName: "controlPanelNoteText"
                x: warning.x + warning.width + 2 * root.u
                width: parent.width - x - 2 * root.u
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: root.problem
                textFormat: Text.PlainText
                color: root.look.label
                font.pixelSize: root.look.captionSize
            }
        }
    }
    // What the compile check says of switching the Frame off (4.5.2).
    Text {
        id: warningText
        objectName: "controlPanelFrameWarning"
        visible: root.full && root.frameWarning !== ""
        y: root.line
        width: root.width
        horizontalAlignment: Text.AlignLeft
        wrapMode: Text.Wrap
        text: root.frameWarning
        textFormat: Text.PlainText
        color: root.frameInfo?.state === "off" ? root.look.error : root.look.label
        font.pixelSize: root.look.captionSize
    }
    // Far out: a bar where the control is; a picture stays, as on a card.
    Rectangle {
        visible: !root.full && !root.picture
        // A switch sits on the label's line, so its item is no taller than that: the bar stays inside it.
        y: root.toggle ? root.u : root.line
        width: root.width
        height: root.toggle ? root.height - 2 * root.u : Math.max(root.line, root.height - root.line)
        radius: root.look.smallCorner
        color: root.look.hairlineStrong
    }
}
