pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Shapes
import Fugue
import "widgets"
import "../kit/KitKeys.js" as KitKeys

// One node on the canvas: a NodeList row (canvas_model.h), drawn as docs/canvas-look.md says
// (4 anatomy, 5 ports, 9 states, 14 zoom tiers). Its ports sit where the model says (each
// port's `y`), so wires and hit tests agree with what is drawn. It takes no input itself:
// FugueCanvas handles every press and hover, so the delegate stays cheap at 300 nodes.
//
// States come from roles: mode (bypass, mute), missing, selected, and what a run set
// (runState, progress, footer, error, warnings, thumbnail; #19 fills them through
// CanvasModel::setRunState). A value input's widget is widgets/InputWidget.qml (#48).
Item {
    id: node

    required property string nodeId
    required property string title
    required property bool missing
    required property real posX
    required property real posY
    required property real nodeWidth
    required property real nodeHeight
    required property bool collapsed
    required property string mode // "normal", "bypass" or "mute"
    required property bool selected
    // The magnifier's copy (#74): what it shows has its own wheel. A card of the canvas gets it from FugueCanvas.cardWheel.
    property bool lensCopy: false
    required property int stack // where it stands among overlapping nodes: the last selected or moved is on top
    required property var inputs
    required property var outputs
    required property string color // layout color: a theme role, or empty
    required property bool pinned
    required property string runState // "", cached, stale, running, frozen, error, skipped, waiting
    required property real progress
    required property string error
    required property string errorDetail // the whole text when `error` is the short words of a missing pack (#264)
    required property var errorPack      // a node of a pack that is not installed: {id, name, text, installable}, else empty
    required property var warnings
    required property string notice // why it cannot run now, and the fix (8.5), from a check
    required property string runsOn // "<service> (<host>)" for a node routed to a service off this machine (8.2, #404), else empty
    required property string nodePin // the node's own provider pin (Run on, #405), else empty
    required property var runCapabilities // what its type asks a provider for; empty for a node no provider serves (nothing to place)
    required property string thumbnail
    required property string thumbnailInfo
    required property var footer         // the footer's words (docs/canvas-look.md 4.8, #758): state, time, size, memory, folder; [] for none
    required property string footerTip   // the same in sentences, one a line: the footer's tooltip and the node's description
    required property string thumbnailFile
    required property rect thumbnailRect
    required property var items            // a list result's items (2.7): [{state, thumbnail, text}], two or more, else empty
    required property int item             // the item the card shows, 0-based (layout.nodes.<id>.item)
    required property rect stripRect       // where the strip of items sits, from the node's top left
    required property rect actionRect      // where the row of a node the run ended at sits (Continue, 9.10), from the node's top left
    required property var action           // that row: {text, label, enabled}, else empty
    required property string thumbnailText // in the image's place (a shown text, a label)
    required property bool thumbnailDim    // half strength: a placeholder, or the last run's while running
    required property rect thumbnailCrop   // what a cropping Load Image keeps of the picture shown; no size: all of it
    required property var compare          // Compare Images: its result's pictures (#62), else empty
    required property var compareView      // its viewer's state
    required property var media            // a video or sound result's player (#116): {type, url, label, file, ...}, else empty
    required property var frameVideo       // Video Frame: the video at its input, as `media` with frames and fps, else empty
    required property var viewport         // a 3D view's (spec 14.6): {points, overlay} once it made a cloud, else empty
    required property string updateAvailable // a group the library has a newer version of (5.3)
    required property string newerMajor // a node on an older installed major: the newest version to move to (3.6)
    required property string category // the node type's top-level category ("Image"), else empty: the Compact header dot's colour (#476)
    required property int groupSize // a group instance: the nodes it holds (docs/canvas-look.md 9), else 0

    z: stack // overlapping nodes: the one selected or moved last is in front

    // Set by the canvas.
    property CanvasModel canvasModel
    property var canvasView // the FugueCanvas: port colors
    property CanvasLook look       // App.theme.look
    property var linkDrag: ({})
    property rect detailArea
    // 0: full detail; 1: the map (boxes, headers, port marks, thumbnails); 2: the overview
    // (no port marks either). Bound to the tier, never to the zoom.
    property int tier: 0
    property bool hovered: false
    // The pointer is on this card, the one drawn on top there (hovered is also lit for a list item's source): its hover help.
    property bool pointed: false
    // The hover help of a port row: its label (a list input's with its count, "References (2)") as the first line, then its
    // description. Plain text: the tooltip is PlainText, since a name may come from a pack.
    function portTip(port) {
        return String(port.countLabel || port.label) + (port.description ? "\n" + port.description : "")
    }
    // A value cut on the card, whole in its row's tooltip but for 12 lines (#715): a 2,000-character prompt would fill the
    // window. The tooltip wraps at about 45 characters (ToolTipStyle), so a paragraph counts one line per 45; what is cut
    // ends in "…" and "+N lines". Plain text, line breaks as "\n".
    function cutTip(text, maxLines) {
        const perLine = 45
        const paragraphs = String(text).split("\n")
        let used = 0, shown = []
        for (let i = 0; i < paragraphs.length; ++i) {
            const need = Math.max(1, Math.ceil(paragraphs[i].length / perLine))
            if (used + need > maxLines) {
                const room = maxLines - used
                let rest = need - room
                for (let j = i + 1; j < paragraphs.length; ++j)
                    rest += Math.max(1, Math.ceil(paragraphs[j].length / perLine))
                if (room > 0)
                    shown.push(paragraphs[i].slice(0, room * perLine).replace(/\s+$/, "") + "…")
                else
                    shown[shown.length - 1] += "…"
                return shown.join("\n") + "\n" + qsTr("+%n lines", "", rest)
            }
            shown.push(paragraphs[i])
            used += need
        }
        return shown.join("\n")
    }
    property string hoverKey: "" // the port under the pointer: "o:<name>" or "i:<name>"
    property string activeCorner: "" // the resize corner under the pointer or being dragged

    // Port rows are made the first time the node is in view at the full or map tier and kept
    // after that, so a big graph opens at the cost of what is on screen.
    // From the model's values, not x and y, which can still be 0 while the delegate is made:
    // a node that only looked in view for that moment would make its rows for nothing.
    readonly property bool inView: posX < detailArea.x + detailArea.width && posX + nodeWidth > detailArea.x
                                   && posY < detailArea.y + detailArea.height && posY + nodeHeight > detailArea.y
    readonly property bool wanted: inView && tier <= 1
    property bool rowsMade: false
    onWantedChanged: if (wanted) rowsMade = true
    onRowsMadeChanged: if (rowsMade) canvasModel.noteRowsMade(nodeId) // previews are made from here (#19)
    property var compareItem: null // the viewer on the face while it is made (Loader below)
    property bool seen: false
    onInViewChanged: if (inView) seen = true
    Component.onCompleted: {
        if (inView)
            seen = true
        if (wanted)
            rowsMade = true
    }

    objectName: "node-" + nodeId
    x: posX
    y: posY
    width: nodeWidth
    height: nodeHeight
    opacity: mode === "mute" ? 0.4 : runState === "skipped" ? 0.6 : 1

    // The node's face is made the first time it is in view (the detail area, at any zoom) and
    // kept after that: off screen a node is two items, so a big graph opens at the cost of what
    // is on screen (12.1).
    Loader {
        active: node.seen
        anchors.fill: parent
        sourceComponent: Item {
            id: face
            anchors.fill: parent

            readonly property bool dragging: node.linkDrag.node !== undefined
            readonly property bool full: node.tier === 0
            readonly property real u: node.look.unit
            // The node style (docs/canvas-look.md 20.14, #466): Compact is the Drift card, Flat today's face. The model, the ports, the
            // wires and the gestures are the same; what differs is drawn here and in the widgets, and the metrics in CanvasModel.
            readonly property bool compact: node.look.nodeStyle === "compact"
            readonly property var pm: node.look.params
            readonly property int corner: compact ? Math.round(pm.cornerGroup * u) : node.look.corner
            // A card's side padding: 2.5u (the board's 10px), scaled by the Spacing slider; Flat keeps 3u.
            readonly property real padX: compact ? Math.round(2.5 * u * pm.rowPadRight / 3) : 3 * u
            readonly property int labelPx: compact ? node.look.textSize : node.look.labelSize
            readonly property int titlePx: compact ? node.look.textSize + 1 : node.look.textSize
            // Where a row's control starts in Compact: its label on the left, the control right of this.
            // It is a third of the card at least and half at most, wider for the longest label of a row with a control (a label is
            // about 6.4 px a character at 12 px).
            readonly property real splitX: {
                let longest = 0
                for (const p of node.inputs)
                    if (p.widget && !p.hidden && p.widgetType !== "multiline")
                        longest = Math.max(longest, String(p.label).length)
                return Math.round(Math.min(node.width * 0.5, Math.max(node.width * 0.36, padX + longest * 6.4 + 8)))
            }
            // The Compact picture recipe (Thumbnail.qml's corner): a viewer on the face has the well's corner, the same for every kind of
            // picture. Flat keeps each viewer's own.
            readonly property real pictureCorner: compact
                ? Math.min(pm.cornerWell * node.look.unit, 0.2 * Math.min(node.thumbnailRect.width, node.thumbnailRect.height)) : 0
            readonly property bool hairlines: compact && pm.rowSeparators === "hairline"
            readonly property bool bypassed: node.mode === "bypass"
            readonly property bool muted: node.mode === "mute"
            readonly property bool running: node.runState === "running"
            readonly property bool failed: node.runState === "error"
            readonly property bool waiting: node.runState === "waiting" && !bypassed && !muted
            readonly property bool frozen: node.runState === "frozen" && !bypassed && !muted
            readonly property bool dashed: bypassed || node.missing
            readonly property bool renaming: !!node.canvasView && node.canvasView.renamingNode === node.nodeId
            // A layout color tints the whole node, header and body, as in ComfyUI (#72).
            readonly property var colorRole: node.color !== "" ? node.look.role(node.color) : null
            readonly property color headerFill: failed ? node.look.errorHeader
                                               : bypassed ? node.look.bypassHeader
                                               : colorRole ? colorRole.tint
                                               : compact ? (node.look.light ? Qt.rgba(0, 0, 0, 0.025) : Qt.rgba(1, 1, 1, 0.03))
                                               : node.look.header
            readonly property color bodyFill: bypassed ? node.look.bypassBody
                                             : colorRole ? colorRole.tintBody
                                             : compact ? Qt.tint(node.look.body, node.look.kitGroup) : node.look.body
            readonly property color edge: failed ? node.look.error
                                        : waiting ? node.look.attention
                                        : running || (compact && node.selected) ? node.look.accent
                                        : node.hovered ? node.look.hairlineStrong
                                        : compact && pm.borders === "none" ? "transparent" : node.look.hairline

            // The kind mark: the shape and color of the first output (a sink: its first input).
            readonly property var kindPort: node.outputs.length > 0 ? node.outputs[0]
                                          : node.inputs.length > 0 ? node.inputs[0] : null
            // Compact: the dot is the node's category colour (a round dot; the port dots at the card's edge carry the types), and a node
            // with no category (a pack's own, a placeholder) keeps the kind mark (#476).
            readonly property color categoryTone: compact ? node.look.categoryColor(node.category) : "transparent"
            readonly property bool byCategory: categoryTone.a > 0

            // The header's state mark, besides the warnings and the pin: the mode first, then the run's state. The header holds
            // glyphs only; the footer says the state in words (#758).
            readonly property string stateGlyph: node.missing ? "circle-help"
                                               : bypassed ? "corner-down-right"
                                               : muted ? "ban"
                                               : node.runState === "cached" ? "check"
                                               : node.runState === "stale" ? "refresh-cw"
                                               : node.runState === "running" ? "loader-circle"
                                               : node.runState === "frozen" ? "snowflake"
                                               : node.runState === "error" ? "triangle-alert"
                                               : node.runState === "waiting" ? "pause"
                                               : node.runState === "skipped" ? "skip-forward" : ""
            // The footer's line (docs/canvas-look.md 4.8): its words joined, a running node's percent (and its item, "2 of 4") in the
            // place of "Running". Bound to the roles, so it changes when a check or the run says so, never per frame.
            readonly property string footerText: {
                const parts = node.footer.slice()
                if (parts.length > 0 && running && node.progress >= 0)
                    parts[0] = runningItemText + Math.round(node.progress * 100) + "%"
                return parts.join(" \u00b7 ")
            }
            // A mapped node going: "2 of 4 · " before its percent, from the strip's running item (9.4, 12.7).
            readonly property string runningItemText: {
                const at = node.items.findIndex(entry => entry.state === "running")
                return at < 0 ? "" : qsTr("%1 of %2").arg(at + 1).arg(node.items.length) + " \u00b7 "
            }
            // The footer's band at the bottom, in place of the body's bottom padding (the model lays it out while there are words).
            readonly property real footerBand: node.footer.length > 0 && !node.collapsed ? node.canvasModel.footerHeight : 0
            // What lies under the last row the model reserved (a group's row, a placeholder's note): the band, else the padding.
            readonly property real bottomInset: footerBand > 0 ? footerBand : node.canvasModel.padBottom
            Accessible.role: Accessible.Grouping
            Accessible.name: node.title
            Accessible.description: node.footerTip

            // Selected: a 2 px accent ring outside a 2 px gap; its corner r + 4 (0 when r is 0).
            // Around a group's whole stack, its second card included (#72).
            // Compact: the card's own edge turns accent and a 3 px ring of the accent at 18% surrounds it.
            Rectangle {
                readonly property real stack: node.groupSize > 0 ? face.u : 0
                readonly property real reach: face.compact ? 3 : 4
                visible: node.selected
                x: -reach
                y: -reach
                width: parent.width + 2 * reach + stack
                height: parent.height + 2 * reach + stack
                radius: face.corner > 0 ? face.corner + reach : 0
                color: "transparent"
                border.width: face.compact ? 3 : 2
                border.color: face.compact ? Qt.alpha(node.look.accent, 0.18) : node.look.accent
            }
            // Waiting for you (#1129): a halo outside the card that breathes, 2 s a cycle, in the attention colour. It is out of the layout
            // (the node's size and what it holds do not change), one animator on the render thread, and made only while the node waits (an
            // idle node has no item for it, 12.1), so nothing runs when no node does. Reduced motion holds it at its middle.
            property Item halo: null
            function syncHalo() {
                if (waiting && !halo) {
                    halo = haloMaker.createObject(face)
                } else if (!waiting && halo) {
                    halo.destroy()
                    halo = null
                }
            }
            onWaitingChanged: syncHalo()
            Component {
                id: haloMaker
                Rectangle {
                    objectName: "waitingHalo"
                    x: -5
                    y: -5
                    width: face.width + 10
                    height: face.height + 10
                    radius: face.corner > 0 ? face.corner + 5 : 0
                    color: "transparent"
                    border.width: 3
                    border.color: node.look.attention
                    opacity: face.pm.motion === "reduced" ? 0.45 : 0.15
                    SequentialAnimation on opacity {
                        loops: Animation.Infinite
                        running: face.pm.motion !== "reduced"
                        OpacityAnimator { from: 0.15; to: 0.6; duration: 1000; easing.type: Easing.InOutSine }
                        OpacityAnimator { from: 0.6; to: 0.15; duration: 1000; easing.type: Easing.InOutSine }
                    }
                }
            }
            // Compact: the card's own extras (its shadow, the chevron and the hairlines) are made only while the style is Compact, so a Flat
            // node is the items it always was (12.1; test_canvas_window counts them). Made by compactParts below.
            property Item compactUnder: null
            property Item compactOver: null
            function syncCompact() {
                if (compact && !compactUnder) {
                    compactUnder = underParts.createObject(face)
                    compactOver = overParts.createObject(face)
                } else if (!compact && compactUnder) {
                    compactUnder.destroy()
                    compactOver.destroy()
                    compactUnder = null
                    compactOver = null
                }
            }
            onCompactChanged: syncCompact()
            Component.onCompleted: { syncCompact(); syncStrip(); syncAction(); syncFooter(); syncHalo() }
            // Under the card: its soft shadow (the look's level 1, 2 selected), a 9-slice made once.
            Component {
                id: underParts
                Item {
                    anchors.fill: parent
                    z: -1
                    Shadow {
                        target: box
                        level: node.selected ? 2 : 1
                        look: node.look
                    }
                }
            }
            // Over the card: the hairline under the header, the fold chevron at its end (a click folds or unfolds the node, the canvas's
            // Collapse), and the hairline between the outputs and the inputs, inset by the card's padding.
            Component {
                id: overParts
                Item {
                    anchors.fill: parent
                    z: 1
                    Rectangle {
                        visible: face.hairlines && !node.collapsed && face.full
                        x: 1
                        y: node.canvasModel.headerHeight - 1
                        width: node.width - 2
                        height: 1
                        color: node.look.kitSeparator
                    }
                    Glyph {
                        objectName: "foldChevron"
                        visible: face.full
                        x: node.width - width - face.padX + 2
                        y: (node.canvasModel.headerHeight - height) / 2
                        look: node.look
                        name: node.collapsed ? "chevron-right" : "chevron-down"
                        color: node.look.label
                        font.pixelSize: 14
                        MouseArea {
                            id: foldArea
                            anchors.fill: parent
                            containmentMask: CardTopMask { item: foldArea; card: node }
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                node.canvasModel.select([node.nodeId], "replace")
                                node.canvasModel.toggleCollapsed()
                            }
                        }
                    }
                    Rectangle {
                        visible: face.hairlines && face.full && node.rowsMade && !node.collapsed && node.outputs.length > 0
                                 && node.inputs.some(p => p.sharesRow !== true && !p.hidden)
                        x: face.padX
                        y: node.outputs.length > 0 ? node.outputs[node.outputs.length - 1].rowTop + node.outputs[node.outputs.length - 1].rowHeight : 0
                        width: node.width - 2 * face.padX
                        height: 1
                        color: node.look.kitSeparator
                    }
                }
            }

            // A group is a stacked card (docs/canvas-look.md 9, 10): a second card 1u down and right
            // behind it, so it reads as "holds nodes" and never as a Frame.
            Rectangle {
                visible: node.groupSize > 0
                x: face.u
                y: face.u
                width: parent.width
                height: parent.height
                radius: face.corner
                color: face.bodyFill
                border.width: 1
                border.color: node.look.hairline
            }
            // The box: body fill and a 1 px edge (dashed for bypassed and missing nodes, below).
            // The fill has a sheen (#72): a little lighter at the top, as if lit from above, and
            // lit more while hovered or selected; the rectangle's own two-stop gradient, drawn in
            // its vertex colors, so it costs nothing.
            Rectangle {
                id: box
                readonly property bool lit: node.hovered || node.selected
                anchors.fill: parent
                radius: face.corner
                color: face.compact ? face.bodyFill : "transparent"
                gradient: face.compact ? null : sheen
                property Gradient sheen: Gradient {
                    GradientStop {
                        position: 0
                        color: Qt.tint(face.bodyFill, box.lit ? node.look.litTop : node.look.sheenTop)
                        Behavior on color { ColorAnimation { duration: 120; easing.type: Easing.OutCubic } }
                    }
                    GradientStop {
                        position: 1
                        color: Qt.tint(face.bodyFill, box.lit ? node.look.litBottom : node.look.sheenBottom)
                        Behavior on color { ColorAnimation { duration: 120; easing.type: Easing.OutCubic } }
                    }
                }
                border.width: face.dashed ? 0 : 1
                border.color: face.edge
            }
            // The header: inside the edge, its top corners r - 1.
            Rectangle {
                x: 1
                y: 1
                width: parent.width - 2
                height: node.collapsed ? node.height - 2 : node.canvasModel.headerHeight - 1
                topLeftRadius: Math.max(0, face.corner - 1)
                topRightRadius: Math.max(0, face.corner - 1)
                bottomLeftRadius: node.collapsed ? Math.max(0, face.corner - 1) : 0
                bottomRightRadius: node.collapsed ? Math.max(0, face.corner - 1) : 0
                color: face.headerFill
                // A running node's header takes a faint Dusk tint, lilac at the left to rose at the right (the board's two radials); Compact only.
                gradient: face.compact && face.running ? runTint : null
                property Gradient runTint: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0; color: Qt.alpha(node.look.tone("dusk").blobs[0], 0.35) }
                    GradientStop { position: 0.5; color: Qt.alpha(node.look.tone("dusk").blobs[0], 0) }
                    GradientStop { position: 0.5; color: Qt.alpha(node.look.tone("dusk").blobs[1], 0) }
                    GradientStop { position: 1; color: Qt.alpha(node.look.tone("dusk").blobs[1], 0.3) }
                }

                // Dark themes: a 1 px highlight along the top.
                Rectangle {
                    visible: !node.look.light && face.full && !face.compact
                    x: Math.max(0, face.corner - 1)
                    width: parent.width - 2 * x
                    height: 1
                    color: node.look.bevel
                }
                // The kind mark, 8 px; in Compact the node's category dot, where it has a category.
                Rectangle {
                    id: kind
                    readonly property string shape: face.byCategory ? "circle" : face.kindPort ? face.kindPort.shape : ""
                    visible: (face.kindPort !== null || face.byCategory) && node.groupSize === 0
                    x: face.compact ? face.padX - 1 : 3 * face.u - 1
                    anchors.verticalCenter: parent.verticalCenter
                    width: 8
                    height: 8
                    radius: shape === "circle" || shape === "ring" ? 4 : Math.min(face.corner, 1.5)
                    rotation: shape === "diamond" ? 45 : 0
                    scale: shape === "diamond" ? 0.85 : 1
                    color: face.byCategory ? face.categoryTone
                         : shape !== "ring" && face.kindPort ? node.canvasView.portColor(face.kindPort.color) : "transparent"
                    border.width: shape === "ring" ? 1.5 : 0
                    border.color: face.kindPort ? node.canvasView.portColor(face.kindPort.color) : "transparent"
                }
                Text {
                    id: titleText
                    // Hidden while it is edited in place (#74).
                    visible: face.full && !face.renaming
                    // A group's kind mark is the layers glyph (drawn with the decor), 12 px.
                    x: node.groupSize > 0 ? kind.x + 12 + 1.5 * face.u
                     : kind.visible ? kind.x + kind.width + (face.compact ? 7 : 1.5 * face.u) : kind.x
                    width: parent.width - x - (decor.item ? decor.metaWidth + 1.5 * face.u : 0) - (face.compact && face.full ? 14 + face.u : 0) - 2.5 * face.u
                    anchors.verticalCenter: parent.verticalCenter
                    text: node.title
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    color: node.missing ? node.look.error : node.look.text
                    font.pixelSize: face.titlePx
                    font.weight: Font.DemiBold
                }
            }

            // One row per port, outputs first (docs/canvas-look.md 4.3); in Compact an output shares its row with a socket-only input
            // (the port's `sharesRow`, #476): the input has the left half, the output the right.
            Repeater {
                model: node.collapsed || !node.rowsMade ? 0 : node.outputs.length
                delegate: Item {
                    id: output
                    required property int index
                    // Read from the node's own array: a Repeater over a list of maps would convert
                    // the map again on every read.
                    readonly property var modelData: node.outputs[index]
                    readonly property bool dim: face.dragging
                        && node.canvasModel.dragProblem(node.nodeId, modelData.name, true) !== ""
                    readonly property bool under: node.hoverKey === "o:" + modelData.name
                    readonly property bool sharesRow: modelData.sharesRow === true
                    // On a shared row the pointer is over this output only in the right half.
                    readonly property bool overMe: node.pointed && outputHover.hovered && (!sharesRow || outputHover.point.position.x >= width / 2)
                    y: modelData.rowTop
                    width: node.width
                    height: modelData.rowHeight
                    opacity: dim ? 0.25 : 1

                    // Hover help: the label in bold and the manifest's description (empty: none).
                    HoverHandler { id: outputHover }
                    ToolTip.visible: (overMe || under) && !face.dragging && face.full
                                     && (modelData.description || "") !== ""
                    ToolTip.delay: node.look.tooltipDelay
                    ToolTip.text: node.portTip(modelData)

                    Text {
                        id: outputLabel
                        visible: face.full
                        anchors.right: parent.right
                        anchors.rightMargin: face.padX
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.min(implicitWidth, (output.sharesRow ? parent.width / 2 - face.padX : parent.width - 2 * face.padX)
                                                        - (chip.item ? (chip.item as Item).width + 2 * face.u : 0))
                        text: output.modelData.label
                        elide: Text.ElideLeft
                        textFormat: Text.PlainText
                        color: node.look.label
                        font.pixelSize: face.labelPx
                    }
                    // The last value, as a chip left of the label.
                    Loader {
                        id: chip
                        active: face.full && output.modelData.value !== undefined && output.modelData.value !== ""
                        anchors.right: outputLabel.left
                        anchors.rightMargin: 2 * face.u
                        anchors.verticalCenter: parent.verticalCenter
                        sourceComponent: Rectangle {
                            width: Math.min(chipText.implicitWidth + 3 * face.u, node.width * 0.5)
                            height: chipText.implicitHeight + face.u
                            radius: node.look.smallCorner
                            color: node.look.well
                            Text {
                                id: chipText
                                anchors.centerIn: parent
                                width: Math.min(implicitWidth, parent.width - 3 * face.u)
                                text: output.modelData.value
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                                color: node.look.text
                                font.pixelSize: node.look.captionSize
                                font.features: { "tnum": 1 }
                            }
                        }
                    }
                    PortDot {
                        objectName: "outputDot-" + output.modelData.name
                        visible: node.tier <= 1
                        x: node.width - width / 2
                        y: node.canvasModel.rowHeight / 2 - height / 2
                        shape: output.modelData.shape
                        mask: output.modelData.role === "mask"
                        fill: node.canvasView.portColor(output.modelData.color)
                        body: face.compact ? node.look.canvas : node.look.body
                        corner: face.corner
                        list: output.modelData.list
                        wired: output.modelData.wired
                        hovered: output.under && !face.dragging
                        hot: output.under && face.dragging && !output.dim
                    }
                }
            }

            Repeater {
                model: node.collapsed || !node.rowsMade ? 0 : node.inputs.length
                delegate: Item {
                    id: input
                    required property int index
                    readonly property var modelData: node.inputs[index]
                    readonly property bool dim: face.dragging
                        && node.canvasModel.dragProblem(node.nodeId, modelData.name, false) !== ""
                    readonly property bool under: node.hoverKey === "i:" + modelData.name
                    readonly property bool sharesRow: modelData.sharesRow === true
                    // With item rows the port has no row of its own: each item row has its tooltip.
                    readonly property bool overMe: node.pointed && inputHover.hovered && (!sharesRow || inputHover.point.position.x < width / 2)
                    // A value input's row has its widget (widgets/InputWidget.qml, #48) across it, the
                    // label drawn over the widget's well; a linked one shows where its value comes from.
                    readonly property bool hasWidget: modelData.widget
                    readonly property bool showsWidget: hasWidget && (!modelData.wired || modelData.setOnGroup === true)
                    readonly property bool tall: showsWidget && modelData.widgetType === "multiline"
                    // A list input with links has a row per item under its label row (12.6).
                    readonly property bool hasItems: modelData.items !== undefined
                    // A folded Advanced input has no row (6.1, 5.4).
                    readonly property bool shown: !modelData.hidden
                    y: modelData.rowTop
                    width: node.width
                    height: modelData.rowHeight
                    // A row of a repeating input that is turned off (#714) is faded, its On switch not.
                    opacity: dim ? 0.25 : modelData.rowOff === true ? 0.5 : 1

                    // Hover help: the label as a first line, the manifest's description (empty: none), then the whole value
                    // when the widget had to cut it short (a narrow node).
                    HoverHandler { id: inputHover }
                    readonly property bool valueCut: widgetLoader.item !== null && (widgetLoader.item as InputWidget).valueCut
                    readonly property bool choosing: widgetLoader.item !== null && (widgetLoader.item as InputWidget).menusOpen > 0
                    ToolTip.visible: (overMe || under) && !face.dragging && !choosing && face.full && shown && !hasItems
                                     && ((modelData.description || "") !== "" || valueCut || modelData.fullName !== undefined || modelData.setOnGroup === true)
                    ToolTip.delay: node.look.tooltipDelay
                    ToolTip.text: node.portTip(modelData) + (modelData.setOnGroup === true ? "\n" + qsTr("Set on the group, not here. Click to go to its card.") + (modelData.wired ? " " + qsTr("The wire into it is not used while the group sets it.") : "") : "") + (modelData.fullName !== undefined ? "\n" + node.cutTip(modelData.fullName, 12)
                                          : valueCut ? "\n" + node.cutTip((widgetLoader.item as InputWidget).valueText, 12) : "")

                    Loader {
                        id: widgetLoader
                        objectName: "widgetLoader"
                        active: input.hasWidget && input.shown
                        visible: face.full
                        // Under the label, except while typed into.
                        z: item && (item as InputWidget).editingText ? 1 : -1
                        // Flat: across the row, the label drawn over its well. Compact: the control right of the label, 20 px high in a
                        // row (a toggle's pill at the end of it, a multiline well across the row under its caption).
                        readonly property bool pill: input.modelData.widgetType === "toggle"
                        readonly property bool inline: face.compact && !input.tall
                        readonly property real side: face.compact ? face.padX : 3 * face.u
                        x: !inline ? side : pill ? node.width - face.padX - 32 : face.splitX
                        y: inline ? Math.round((input.height - height) / 2) : Math.round(0.5 * face.u)
                        width: !inline ? node.width - 2 * side : pill ? 32 : node.width - face.padX - face.splitX
                        height: inline ? 20 : (input.hasItems ? node.canvasModel.rowHeight : input.height) - 2 * Math.round(0.5 * face.u)
                        sourceComponent: InputWidget {
                            compact: face.compact
                            edits: node.canvasModel.widgets
                            nodeId: node.nodeId
                            port: input.modelData
                            look: node.look
                            canvasView: node.canvasView
                            nodeItem: face
                            row: input
                            card: node
                        }
                    }
                    Text {
                        // The label; on a tall (multiline) well a caption line above its text, there
                        // whether it is filled or not (#74).
                        objectName: "inputLabel"
                        visible: face.full && input.shown && !input.hasItems
                        x: face.compact ? face.padX + (input.tall ? 2 * face.u : 0) : input.showsWidget ? 5 * face.u : 3 * face.u
                        y: input.tall ? Math.round(2 * face.u) : 0
                        width: face.compact ? (input.tall ? node.width - 2 * face.padX - 4 * face.u : face.splitX - face.padX - face.u)
                               : (input.hasWidget ? 0.45 : 1) * (node.width - 6 * face.u) - (input.showsWidget ? 2 * face.u : 0)
                        height: input.tall ? 16 : node.canvasModel.rowHeight
                        verticalAlignment: Text.AlignVCenter
                        text: visible ? input.modelData.label : ""
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                        color: node.look.label
                        font.pixelSize: face.labelPx
                    }
                    // An unlinked widget input shows its mark only on hover (of the node, or of the
                    // port itself, which reaches past the node's edge) or to a compatible link.
                    PortDot {
                        objectName: "inputDot-" + input.modelData.name
                        visible: input.shown && node.tier <= 1 && !(input.hasItems && input.modelData.items[0].linked)
                                 && (!input.showsWidget || node.hovered || input.under || (face.dragging && !input.dim))
                        x: -width / 2
                        y: node.canvasModel.rowHeight / 2 - height / 2
                        shape: input.modelData.shape
                        mask: input.modelData.role === "mask"
                        fill: node.canvasView.portColor(input.modelData.color)
                        body: face.compact ? node.look.canvas : node.look.body
                        corner: face.corner
                        list: input.modelData.list
                        wired: input.modelData.wired
                        hovered: input.under && !face.dragging
                        hot: input.under && face.dragging && !input.dim
                    }

                }
            }

            // The item rows of a list input with links, over its tall row: one Loader a node, made only on a node that has such an
            // input, at full detail, so a face without one costs one item.
            Loader {
                active: face.full && !node.collapsed && node.rowsMade && node.inputs.some(p => p.items !== undefined && !p.hidden)
                width: node.width
                height: node.height
                sourceComponent: Item {
                    Repeater {
                        model: node.inputs.filter(p => p.items !== undefined && !p.hidden)
                        delegate: Item {
                            id: section
                            required property var modelData
                            readonly property var port: modelData
                            y: port.rowTop
                            width: node.width
                            height: port.rowHeight
                            opacity: face.dragging && node.canvasModel.dragProblem(node.nodeId, port.name, false) !== "" ? 0.25 : 1
                            // A list input's items (12.6, docs/canvas-look.md 5): a row each under the label row, in the order the node reads
                            // them: a grip that drags the item to another place, its label ("Picture 1"), where it comes from, and its own
                            // socket, where its wire ends. A row the pointer is on lights its wire and its source node; the row the keys act on
                            // (Alt+Up, Alt+Down) has the accent's ring. Full detail only: zoomed out every wire ends at the one port.
                            Repeater {
                                model: section.port.items.length
                                delegate: Item {
                                    id: itemRow
                                    required property int index
                                    readonly property var entry: section.port.items[index]
                                    readonly property var keyRow: node.canvasModel.itemFocus
                                    readonly property bool focused: keyRow.node === node.nodeId && keyRow.port === section.port.name
                                                                    && keyRow.item === index
                                    readonly property var lit: node.canvasView ? node.canvasView.hoverItem : ({})
                                    readonly property bool lighted: lit.node === node.nodeId && lit.port === section.port.name && lit.item === index
                                    objectName: "itemRow-" + section.port.name + "-" + index
                                    y: entry.y - section.port.rowTop - node.canvasModel.rowHeight / 2
                                    width: node.width
                                    height: node.canvasModel.rowHeight
                                    HoverHandler { id: itemHover }
                                    ToolTip.visible: node.pointed && itemHover.hovered && !face.dragging && itemRow.entry.source !== ""
                                    ToolTip.delay: node.look.tooltipDelay
                                    ToolTip.text: itemRow.entry.tip + "\n" + itemRow.entry.label + " ← " + itemRow.entry.source
                                                  + "\n" + qsTr("Drag the grip, or Alt+Up and Alt+Down, to change the order.")
                                    Rectangle {
                                        x: face.u
                                        y: 1
                                        width: parent.width - 2 * face.u
                                        height: parent.height - 2
                                        radius: node.look.smallCorner
                                        color: itemRow.lighted || itemRow.focused ? node.look.well : "transparent"
                                        border.width: itemRow.focused ? 1 : 0
                                        border.color: node.look.accent
                                    }
                                    Text {
                                        textFormat: Text.PlainText
                                        objectName: "itemGrip"
                                        x: 2 * face.u
                                        width: 4 * face.u
                                        height: parent.height
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                        text: "⋮⋮"
                                        color: node.look.label
                                        opacity: itemHover.hovered || itemRow.focused ? 1 : 0.5
                                        font.pixelSize: face.labelPx
                                    }
                                    Text {
                                        id: itemLabel
                                        objectName: "itemLabel"
                                        x: 6.5 * face.u
                                        height: parent.height
                                        verticalAlignment: Text.AlignVCenter
                                        text: itemRow.entry.label
                                        textFormat: Text.PlainText
                                        color: node.look.text
                                        font.pixelSize: face.labelPx
                                    }
                                    Text {
                                        objectName: "itemSource"
                                        x: itemLabel.x + itemLabel.implicitWidth + face.u
                                        width: Math.max(0, node.width - x - face.padX)
                                        height: parent.height
                                        verticalAlignment: Text.AlignVCenter
                                        text: "← " + itemRow.entry.source
                                        elide: Text.ElideMiddle // a file's name keeps its end; the row's tooltip has it whole
                                        textFormat: Text.PlainText
                                        color: node.look.label
                                        font.pixelSize: face.labelPx
                                    }
                                    PortDot {
                                        objectName: "itemDot-" + section.port.name + "-" + itemRow.index
                                        visible: itemRow.entry.linked
                                        x: -width / 2
                                        y: node.canvasModel.rowHeight / 2 - height / 2
                                        shape: section.port.shape
                                        fill: node.canvasView.portColor(section.port.color)
                                        body: face.compact ? node.look.canvas : node.look.body
                                        corner: face.corner
                                        wired: true
                                        hovered: itemRow.lighted && !face.dragging
                                    }
                                }
                            }
                            // The "+" row under the items, only while a link that can go in is dragged: drawn over the row below (it
                            // is not laid out, so the node does not grow), a link dropped on it goes last, as on the label row; it
                            // names what it becomes.
                            Item {
                                objectName: "itemAdd-" + section.port.name
                                visible: section.port.addTop >= 0 && face.dragging && node.linkDrag.output === true && section.opacity === 1
                                y: (section.port.addTop ?? 0) - section.port.rowTop
                                width: node.width
                                height: node.canvasModel.rowHeight
                                Rectangle {
                                    x: face.u
                                    y: 1
                                    width: parent.width - 2 * face.u
                                    height: parent.height - 2
                                    radius: node.look.smallCorner
                                    color: Qt.tint(face.bodyFill, node.look.well)
                                    border.width: 1
                                    border.color: node.look.hairlineStrong
                                }
                                Text {
                                    textFormat: Text.PlainText
                                    x: 2 * face.u
                                    width: 4 * face.u
                                    height: parent.height
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                    text: "+"
                                    color: node.look.label
                                    font.pixelSize: face.labelPx
                                }
                                Text {
                                    x: 6.5 * face.u
                                    width: Math.max(0, node.width - x - face.padX)
                                    height: parent.height
                                    verticalAlignment: Text.AlignVCenter
                                    text: visible
                                          ? node.canvasModel.itemLabel(node.nodeId, section.port.name, section.port.items.length) : ""
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    color: node.look.label
                                    opacity: 0.6
                                    font.pixelSize: face.labelPx
                                }
                            }
                        }
                    }
                    // Where a dragged link or item goes (CanvasGesture::insertAt, 12.6): a line across the node between the rows, in
                    // the accent, and a chip right of the node with what it becomes ("becomes Picture 2"). Here rather than on the
                    // canvas, so a window without such a node makes none of it.
                    Item {
                        id: insertLine
                        objectName: "insertLine"
                        readonly property var at: node.canvasView ? node.canvasView.insertAt : ({})
                        visible: at.node === node.nodeId
                        y: (at.y ?? 0) - node.posY
                        width: node.width
                        z: 2
                        Rectangle {
                            y: -1
                            width: parent.width
                            height: 2
                            radius: 1
                            color: node.look.accent
                        }
                        Rectangle {
                            x: -3
                            y: -3
                            width: 6
                            height: 6
                            radius: 3
                            color: node.look.accent
                        }
                        Rectangle {
                            x: parent.width + 6
                            y: -height / 2
                            width: insertHint.implicitWidth + 12
                            height: insertHint.implicitHeight + 6
                            radius: node.look.smallCorner
                            color: node.look.accent
                            Text {
                                id: insertHint
                                anchors.centerIn: parent
                                text: insertLine.at.hint ?? ""
                                textFormat: Text.PlainText
                                color: node.look.accentForeground
                                font.pixelSize: node.look.captionSize
                            }
                        }
                    }
                }
            }

            // The last image: thumbnail (docs/canvas-look.md 4.6), in every tier.
            // Compare Images (#62): its viewer takes the slot while the node is read at full detail
            // (made only then, as the thumbnails are); zoomed out, A's thumbnail stands in.
            readonly property bool comparing: node.compare.a !== undefined
            // Crop (#73): the picture arriving at its input, with the frame over it, at full detail.
            readonly property bool cropping: node.canvasModel.isCrop(node.nodeId) && node.thumbnailText === ""
            // Rotate (#953): the same picture, with the level line to draw and what the angle keeps.
            readonly property bool straightening: node.canvasModel.isRotate(node.nodeId) && node.thumbnailText === ""
            // 360 View (#1132): the panorama arriving at its input, looked into live through the selected view's camera, at full detail.
            readonly property bool panorama: node.canvasModel.isPanorama(node.nodeId) && node.thumbnailText === ""
            // A 3D view (spec 14.6): its viewport, once the node made a point cloud, at full detail.
            readonly property bool viewing: (node.viewport.points !== undefined || node.viewport.splat !== undefined)
                                            && node.thumbnailText === ""
            // A 3D view with no cloud yet (never run, or reopened): Make 3D in the slot, at full detail, unless it runs now.
            readonly property bool making: node.viewport.points === undefined && node.viewport.splat === undefined && node.runState !== "running"
                                           && node.canvasModel.isViewport(node.nodeId)
            // A node with a painted mask (Load Image, Paint Mask, #174): its picture with the mask over it, at full detail.
            readonly property var maskPort: node.inputs.find(p => p.widgetType === "mask")
            readonly property string maskFile: maskPort && !maskPort.wired && typeof maskPort.literal === "string" && App.runs
                                               ? App.runs.inputFile(maskPort.literal) : ""
            readonly property bool masked: maskFile !== "" && node.thumbnailText === ""
            // A cropping Load Image's whole file, the part cut away dimmed, at every tier.
            readonly property bool framed: node.thumbnailCrop.width > 0
            // A video or a sound result (Save Video, Save Audio, Preview): a player in the slot at full detail.
            readonly property bool playable: node.media.url !== undefined
            // Video Frame: the video at its input, to step through and pick the frame from, at full detail; zoomed out, its own result.
            readonly property bool picking: node.frameVideo.url !== undefined
            // One Loader, so a node costs the one item it always did (#5).
            Loader {
                id: pictureLoader
                active: node.thumbnail !== "" && !node.collapsed
                x: node.thumbnailRect.x
                y: node.thumbnailRect.y
                width: node.thumbnailRect.width
                height: node.thumbnailRect.height
                objectName: "thumbnail"
                sourceComponent: !face.full ? (face.cropping || face.framed ? cropThumbnailComponent : thumbnailComponent) : face.comparing ? compareComponent
                                 : face.viewing ? viewportComponent : face.making ? makeComponent
                                 : face.picking ? frameComponent : face.cropping ? cropComponent : face.straightening ? straightenComponent : face.panorama ? panoramaComponent : face.masked ? maskComponent
                                 : face.playable ? mediaComponent : face.framed ? cropThumbnailComponent : thumbnailComponent
                onItemChanged: node.compareItem = face.comparing && face.full ? item : null
                Component {
                    id: thumbnailComponent
                    Thumbnail {
                        textOwnWheel: node.lensCopy && node.selected
                        source: node.thumbnail
                        info: node.thumbnailInfo
                        file: node.thumbnailFile
                        text: node.thumbnailText
                        look: node.look
                        full: face.full
                        compact: face.compact
                        // A placeholder, and the last run's picture while the node runs again (not
                        // this run's preview), are at half strength.
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: viewportComponent
                    ViewportNodeView {
                        objectName: "viewport"
                        card: node
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        look: node.look
                        points: node.viewport.points || ""
                        splat: node.viewport.splat || ({})
                        overlay: node.viewport.overlay || ""
                        // Selected: the wheel and a pinch move the view; not selected, a plain wheel moves the canvas (#437)
                        wheelModifiers: node.selected ? Qt.KeyboardModifierMask : Qt.AltModifier
                        ownWheel: node.lensCopy
                        cornerRadius: face.pictureCorner
                        cornerColor: face.bodyFill
                        onPressed: node.canvasModel.select([node.nodeId])
                        onLeave: node.canvasView.forceActiveFocus() // Escape: the Graph's keys again
                        onContextMenu: (x, y) => {
                            const at = mapToItem(node.canvasView, x, y)
                            node.canvasView.contextMenuRequested(at.x, at.y)
                        }
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: makeComponent
                    Item {
                        id: make3d
                        objectName: "make3d"
                        // A node that is given the splat (Render Splat, #1109) or reads it from a file (Load Character) makes none: its button
                        // shows it. A node that makes the cloud has a picture input, the first one the cloud is made from.
                        readonly property var given: node.inputs.find(p => p.type === "fugue/splat")
                        readonly property var photo: node.inputs.find(p => p.type === "image")
                        readonly property bool shows: given !== undefined || photo === undefined
                        // Object to 3D's view is of a splat, which takes longer to make (spec 14.7).
                        readonly property bool splat: node.canvasModel.isSplatView(node.nodeId)
                        Rectangle {
                            anchors.fill: parent
                            radius: node.look.thumbCorner
                            color: node.look.well
                        }
                        Column {
                            anchors.centerIn: parent
                            width: parent.width - 2 * node.look.unit
                            spacing: node.look.unit / 2
                            ViewButton {
                                objectName: "make3dButton"
                                anchors.horizontalCenter: parent.horizontalCenter
                                look: node.look
                                bordered: true
                                primary: enabled
                                text: make3d.shows ? (make3d.splat ? qsTr("Show splat") : qsTr("Show points")) : qsTr("Make 3D")
                                enabled: make3d.shows ? (make3d.given === undefined || make3d.given.wired) : make3d.photo.wired
                                tip: enabled ? "" : make3d.shows ? qsTr("Link a splat first: this node shows it.")
                                                   : make3d.splat ? qsTr("Link a cut-out picture to Photo first: the 3D object is made from it.")
                                                                  : qsTr("Link a picture to Photo first: the point cloud is made from it.")
                                // Run to here on this node (spec 12.4), the node menu's own command.
                                onTapped: {
                                    node.canvasModel.select([node.nodeId])
                                    App.commands.trigger("run.to-here")
                                }
                            }
                            Text {
                                textFormat: Text.PlainText
                                width: parent.width
                                horizontalAlignment: Text.AlignHCenter
                                wrapMode: Text.Wrap
                                text: make3d.shows ? qsTr("Runs this node and what it needs")
                                      : make3d.splat ? qsTr("Runs this node only: about 30 s the first time, 4.3 GB of video memory")
                                                     : qsTr("Runs this node only: about 15 s the first time")
                                color: node.look.label
                                font.pixelSize: node.look.captionSize
                            }
                        }
                    }
                }
                Component {
                    id: cropThumbnailComponent
                    CropThumbnail {
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        kept: face.framed ? node.thumbnailCrop : null
                        source: node.thumbnail
                        info: node.thumbnailInfo
                        file: node.thumbnailFile
                        text: node.thumbnailText
                        look: node.look
                        full: face.full
                        compact: face.compact
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: cropComponent
                    CropNodeView {
                        objectName: "cropViewer"
                        card: node
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        look: node.look
                        source: node.thumbnail
                        wheelModifiers: Qt.AltModifier // a plain wheel moves the canvas
                        viewer.ownWheel: node.lensCopy
                        cornerRadius: face.pictureCorner
                        cornerColor: face.bodyFill
                        onPressed: node.canvasModel.select([node.nodeId])
                        onActivated: node.canvasView.openCrop(node.nodeId)
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: straightenComponent
                    RotateNodeView {
                        objectName: "straightenView"
                        card: node
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        look: node.look
                        source: node.thumbnail
                        wheelModifiers: Qt.AltModifier // a plain wheel moves the canvas
                        viewer.ownWheel: node.lensCopy
                        cornerRadius: face.pictureCorner
                        cornerColor: face.bodyFill
                        onPressed: node.canvasModel.select([node.nodeId])
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: panoramaComponent
                    PanoramaNodeView {
                        objectName: "panoramaView"
                        card: node
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        look: node.look
                        thumbnail: node.thumbnail
                        // Selected: the wheel is the view's; not selected, Alt+wheel (a plain wheel moves the canvas, #437)
                        wheelModifiers: node.selected ? Qt.KeyboardModifierMask : Qt.AltModifier
                        ownWheel: node.lensCopy
                        cornerRadius: face.pictureCorner
                        onPressed: node.canvasModel.select([node.nodeId])
                        onLeave: node.canvasView.forceActiveFocus() // Escape: the Graph's keys again
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: maskComponent
                    MaskNodeView {
                        objectName: "maskViewer"
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        look: node.look
                        source: node.thumbnail
                        info: node.thumbnailInfo
                        text: node.thumbnailText
                        maskFile: face.maskFile
                        crop: App.runs && node.thumbnail !== "" ? App.runs.slotCrop(node.nodeId) : ({})
                        kept: node.thumbnailCrop
                        compact: face.compact
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: frameComponent
                    VideoFrameView {
                        objectName: "frameViewer"
                        card: node
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        look: node.look
                        video: node.frameVideo
                        port: node.inputs.find(p => p.name === "position") ?? ({})
                        // The file is opened only while the node is in view, as the player's is.
                        inView: node.inView
                        corner: face.compact ? face.pictureCorner : node.look.thumbCorner
                        onPressed: node.canvasModel.select([node.nodeId])
                    }
                }
                Component {
                    id: mediaComponent
                    MediaView {
                        objectName: "mediaPlayer"
                        card: node
                        look: node.look
                        kind: node.media.type
                        label: node.media.file || node.media.label || ""
                        corner: face.compact ? face.pictureCorner : node.look.thumbCorner
                        // The file is opened only while the node is in view: a decoder per video is held from then on.
                        source: node.inView ? node.media.url : ""
                        expandable: node.media.type === "video"
                        onPressed: node.canvasModel.select([node.nodeId])
                        onActivated: node.canvasView.openMedia(node.nodeId)
                        onExpandRequested: node.canvasView.openMedia(node.nodeId)
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
                Component {
                    id: compareComponent
                    CompareNodeView {
                        objectName: "compareViewer"
                        card: node
                        canvasModel: node.canvasModel
                        nodeId: node.nodeId
                        compare: node.compare
                        viewState: node.compareView
                        cornerRadius: face.pictureCorner
                        cornerColor: face.bodyFill
                        look: node.look
                        // Selected: the wheel zooms the picture, with or without a key; not selected, a plain wheel moves the canvas (#437)
                        wheelModifiers: node.selected ? Qt.KeyboardModifierMask : Qt.AltModifier
                        ownWheel: node.lensCopy
                        zoomChips: true // Fit and 100% on hover (#420)
                        onPressed: {
                            node.canvasModel.select([node.nodeId])
                            node.canvasView.forceActiveFocus() // the viewer took the focus; the Graph's keys are the node's
                        }
                        onActivated: node.canvasView.openCompare(node.nodeId)
                        opacity: node.thumbnailDim ? 0.5 : 1
                    }
                }
            }
            // A list result (2.7, 12.7): a strip of its items under the picture, the item shown marked, and "2 / 4" at the end. A click on a
            // cell shows that item; [ and ] step through them (graph.item-previous and graph.item-next). Made only for a node that has a
            // list (not a Loader: even an idle one is an item per node, and the item budget of a big graph counts them, #5).
            property Item strip: null
            readonly property bool hasStrip: node.items.length >= 2 && !node.collapsed
            function syncStrip() {
                if (hasStrip && !strip) {
                    strip = stripComponent.createObject(face)
                } else if (!hasStrip && strip) {
                    strip.destroy()
                    strip = null
                }
            }
            onHasStripChanged: syncStrip()
            // A card made after its list arrived (a node off screen when the run ended, the lens, an undone delete) has no change to see:
            // syncStrip also runs when the face is complete (below, with syncCompact).
            Component {
                id: stripComponent
                ItemStrip {
                    objectName: "itemStrip"
                    x: node.stripRect.x
                    y: node.stripRect.y
                    width: node.stripRect.width
                    height: node.stripRect.height
                    look: node.look
                    items: node.items
                    current: node.item
                    full: face.full
                    // A node the run ended at (Choose Images, 9.10): the check in a cell's corner picks it; a click elsewhere on the cell shows it.
                    pickable: node.runState === "waiting" && node.items.length > 0 && node.items[0].picked !== undefined
                    onSelected: index => node.canvasModel.setItem(node.nodeId, index)
                    onPickToggled: index => App.runs.togglePick(node.nodeId, index)
                    onPressed: node.canvasModel.select([node.nodeId])
                }
            }
            // The run ended at this node (9.10): what it asks of you and Continue, under the picture and its strip. Made only for such a node.
            property Item actionRow: null
            readonly property bool hasAction: node.runState === "waiting" && node.actionRect.width > 0 && !node.collapsed
            function syncAction() {
                if (hasAction && !actionRow) {
                    actionRow = actionComponent.createObject(face)
                } else if (!hasAction && actionRow) {
                    actionRow.destroy()
                    actionRow = null
                }
            }
            onHasActionChanged: syncAction()
            Component {
                id: actionComponent
                NodeAction {
                    objectName: "nodeAction"
                    x: node.actionRect.x
                    y: node.actionRect.y
                    width: node.actionRect.width
                    height: node.actionRect.height
                    look: node.look
                    action: node.action
                    onContinued: App.runs.continueNode(node.nodeId)
                }
            }
            // The resize marks (#49, #63): every corner resizes, and all four show their mark while
            // the node is hovered or selected (as ComfyUI's Vue nodes), in `label`, which reads at
            // 4.5:1 on the body and the header; the corner under the pointer or being dragged is
            // in `text`. FugueCanvas takes the press and the double click.
            Loader {
                active: face.full && !node.collapsed && (node.hovered || node.selected || node.activeCorner !== "")
                anchors.fill: parent
                sourceComponent: Item {
                    Repeater {
                        model: ["nw", "ne", "sw", "se"]
                        ResizeMark {
                            required property string modelData
                            corner: modelData
                            nodeCorner: face.corner
                            unit: face.u
                            color: modelData === node.activeCorner ? node.look.text : node.look.label
                            x: modelData.endsWith("w") ? 0 : node.width - width
                            y: modelData.startsWith("n") ? 0 : node.height - height
                        }
                    }
                }
            }

            // The footer (docs/canvas-look.md 4.8, #758): a band at the bottom of the box, a hairline over one line of words in the
            // caption style, elided at the end; its tooltip says each part in a sentence. Made only while the node has words, so a node
            // that says nothing pays nothing; the text shows at the full tier only (14), the band's line at every tier.
            // Made with createObject, not a Loader, so a node with no footer has no item for it (test_canvas_window counts them).
            property Item footerItem: null
            function syncFooter() {
                if (footerBand > 0 && !footerItem)
                    footerItem = footerParts.createObject(face)
                else if (footerBand <= 0 && footerItem) {
                    footerItem.destroy()
                    footerItem = null
                }
            }
            onFooterBandChanged: syncFooter()
            Component {
                id: footerParts
                Item {
                    objectName: "nodeFooter"
                    y: node.height - face.footerBand
                    width: node.width
                    height: face.footerBand
                    HoverHandler { id: footerHover }
                    ToolTip.visible: node.pointed && footerHover.hovered && !face.dragging && face.full && node.footerTip !== ""
                    ToolTip.delay: node.look.tooltipDelay
                    ToolTip.text: node.footerTip
                    // The words take the band's last 3.5u; over them a hairline: Flat across the box inside its edge, Compact the card's
                    // separator inset by its padding, when it draws them.
                    readonly property real lineHeight: Math.round(3.5 * face.u)
                    Rectangle {
                        visible: !face.compact || face.hairlines
                        x: face.compact ? face.padX : 1
                        y: parent.height - parent.lineHeight - 1
                        width: parent.width - 2 * x
                        height: 1
                        color: face.compact ? node.look.kitSeparator : node.look.hairline
                    }
                    Text {
                        objectName: "nodeFooterText"
                        visible: face.full
                        x: face.padX
                        y: parent.height - parent.lineHeight
                        width: parent.width - 2 * face.padX
                        height: parent.lineHeight
                        verticalAlignment: Text.AlignVCenter
                        text: face.footerText
                        textFormat: Text.PlainText
                        // A Save node's folder ends the line: cut in its middle, so its own name stays.
                        elide: /^[~\/]/.test(node.footer[node.footer.length - 1]) ? Text.ElideMiddle : Text.ElideRight
                        maximumLineCount: 1
                        color: node.look.label
                        font.pixelSize: node.look.captionSize
                        font.features: { "tnum": 1 }
                    }
                }
            }

            // Everything a state adds (docs/canvas-look.md 9): the header's meta (warnings,
            // pin, state glyph), the running pulse and progress, dashed edges, the bypass line, the
            // placeholder's note, the error chip and a collapsed node's port marks. Made only for a
            // node that has one, so a plain node stays a handful of items.
            Loader {
                id: decor
                active: face.stateGlyph !== "" || node.warnings.length > 0 || node.pinned
                        || face.dashed || node.collapsed || extrasNeeded || node.groupSize > 0 || face.renaming || runOnShown
                // What only some nodes have, made here too so a big graph pays nothing for it
                // (test_canvas_window counts items): section headers (6.1, 5.4; the Advanced one
                // opens and folds with a click, which FugueCanvas takes), the names an entered
                // group's face gives its inner ports (5.4), and the update chip of a group the library
                // has a newer version of (5.3), or the chip of a node that has a newer major (3.6, #118).
                readonly property bool extrasNeeded: face.full && node.rowsMade && !node.collapsed
                    && (node.updateAvailable !== "" || node.newerMajor !== ""
                        || node.inputs.some(p => p.headerTop !== undefined || p.exposedAs !== undefined)
                        || node.outputs.some(p => p.exposedAs !== undefined))
                // Where the node runs (#405): its mark in the header's meta row is made for every node a provider serves (a type with run
                // capabilities), local ones too, so the way to change it is always in sight (2026-11-28 "Run on mark always"). Kernel nodes pay no items.
                // The node's own pin as the compiler resolves it: a pin a model pick made on its own gives way to the workflow's Run on.
                readonly property string ownPin: App.runOn !== null ? App.runOn.ownPin(node.nodeId, node.nodePin, App.runOn.revision) : node.nodePin
                readonly property var runOnInfo: App.runOn !== null && node.runCapabilities.length > 0 && face.full && !node.collapsed
                    ? App.runOn.badgeFor(node.runCapabilities, decor.ownPin !== "" ? decor.ownPin : node.canvasModel.inheritedPin, App.runOn.revision,
                                         decor.ownPin === "" && node.canvasModel.inheritedPin !== "", decor.ownPin !== "" && App.runOn.modelPick(node.nodeId, App.runOn.revision))
                    : ({})
                readonly property bool runOnShown: runOnInfo.placeable === true
                anchors.fill: parent
                // The width its meta text takes from the title, set by the item while it is there.
                property real metaWidth: 0
                sourceComponent: Item {
                    Binding {
                        decor.metaWidth: meta.visible ? meta.width : 0
                    }
                    // The title edited in place (F2, a double-click on it, Rename on the menu; #74),
                    // over the header's title.
                    Loader {
                        active: face.renaming
                        x: 1 + titleText.x
                        width: titleText.width
                        y: 1 + ((node.collapsed ? node.height - 2 : node.canvasModel.headerHeight - 1) - height) / 2
                        sourceComponent: TitleEditor {
                            initial: node.title
                            color: node.look.text
                            font.pixelSize: node.look.textSize
                            font.weight: Font.DemiBold
                            onDone: keep => {
                                if (keep)
                                    node.canvasModel.renameNode(node.nodeId, text)
                                node.canvasView.renamingNode = ""
                            }
                        }
                    }
                    // A group card's footer: how many nodes it holds, and a button that enters it (as
                    // ComfyUI's "Enter subgraph", #74; Tab and a double-click on the body too).
                    Loader {
                        objectName: "groupRow"
                        active: node.groupSize > 0 && face.full && !node.collapsed
                        x: 3 * face.u
                        y: node.height - face.bottomInset - node.canvasModel.rowHeight
                        width: node.width - 6 * face.u
                        height: node.canvasModel.rowHeight
                        sourceComponent: Item {
                            Text {
                                textFormat: Text.PlainText
                                anchors.verticalCenter: parent.verticalCenter
                                width: parent.width - enterButton.width - face.u
                                text: qsTr("%n nodes", "", node.groupSize)
                                elide: Text.ElideRight
                                color: node.look.label
                                font.pixelSize: node.look.captionSize
                            }
                            Rectangle {
                                id: enterButton
                                objectName: "enterGroupButton"
                                anchors.right: parent.right
                                anchors.verticalCenter: parent.verticalCenter
                                width: enterText.implicitWidth + 2 * face.u
                                height: parent.height - face.u
                                radius: node.look.smallCorner
                                color: enterArea.containsMouse ? node.look.well : "transparent"
                                Text {
                                    textFormat: Text.PlainText
                                    id: enterText
                                    anchors.centerIn: parent
                                    text: qsTr("Enter group") + " \u203a"
                                    color: enterArea.containsMouse ? node.look.text : node.look.label
                                    font.pixelSize: node.look.captionSize
                                }
                                MouseArea {
                                    id: enterArea
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: node.canvasModel.groups.enterGroup(node.nodeId)
                                }
                            }
                        }
                    }

                    Repeater {
                        model: decor.extrasNeeded ? node.inputs.filter(p => p.headerTop !== undefined) : []
                        delegate: Row {
                            id: header
                            required property var modelData
                            objectName: "sectionHeader"
                            readonly property bool advanced: modelData.advancedHeader === true
                            x: face.padX
                            y: modelData.headerTop
                            height: node.canvasModel.rowHeight
                            spacing: face.u
                            Glyph {
                                visible: header.advanced
                                anchors.verticalCenter: parent.verticalCenter
                                look: node.look
                                name: header.modelData.advancedOpen ? "chevron-down" : "chevron-right"
                                color: node.look.label
                                font.pixelSize: 12
                            }
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                width: Math.min(implicitWidth, node.width - 6 * face.u - (header.advanced ? 12 + face.u : 0))
                                text: !header.advanced ? header.modelData.header
                                    : header.modelData.advancedOpen ? qsTr("Advanced")
                                    : qsTr("Advanced (%1)").arg(header.modelData.folded)
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                                color: node.look.label
                                font.pixelSize: node.look.captionSize
                                font.weight: Font.DemiBold
                            }
                        }
                    }
                    // Compact: a hairline above a section's header, inset by the card's padding.
                    Repeater {
                        model: decor.extrasNeeded && face.hairlines ? node.inputs.filter(p => p.headerTop !== undefined && p.headerTop > node.canvasModel.headerHeight + 2 * face.u) : []
                        delegate: Rectangle {
                            required property var modelData
                            x: face.padX
                            y: modelData.headerTop
                            width: node.width - 2 * face.padX
                            height: 1
                            color: node.look.kitSeparator
                        }
                    }
                    Repeater {
                        model: !decor.extrasNeeded ? [] : node.inputs.filter(p => p.exposedAs !== undefined && !p.hidden)
                            .concat(node.outputs.filter(p => p.exposedAs !== undefined))
                        delegate: Text {
                            required property var modelData
                            objectName: "exposedMark"
                            x: modelData.output ? node.width + 2 * face.u : -implicitWidth - 2 * face.u
                            y: modelData.rowTop + (node.canvasModel.rowHeight - height) / 2
                            text: modelData.output ? "\u2192 " + modelData.exposedLabel
                                                   : modelData.exposedLabel + " \u2192"
                            textFormat: Text.PlainText
                            color: node.look.accent
                            font.pixelSize: node.look.captionSize
                        }
                    }
                    Rectangle {
                        id: updateChip
                        objectName: "updateChip"
                        visible: decor.extrasNeeded && (node.updateAvailable !== "" || node.newerMajor !== "")
                        x: node.width - width
                        y: -height - Math.round(face.u)
                        width: updateText.implicitWidth + 3 * face.u
                        height: updateText.implicitHeight + face.u
                        radius: node.look.smallCorner
                        color: node.look.accent
                        Text {
                            id: updateText
                            anchors.centerIn: parent
                            text: !parent.visible ? ""
                                  : node.updateAvailable !== "" ? qsTr("Update to %1").arg(node.updateAvailable)
                                  : qsTr("Move to %1").arg(node.newerMajor)
                            textFormat: Text.PlainText
                            color: node.look.accentForeground
                            font.pixelSize: node.look.captionSize
                        }
                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                node.canvasModel.select([node.nodeId], "replace")
                                if (node.updateAvailable !== "")
                                    node.canvasModel.groups.requestGroupUpdate()
                                else
                                    node.canvasModel.requestMajorMove()
                            }
                        }
                    }

                    // Collapsed: every input meets at the header's left end and every output at its
                    // right (docs/canvas-look.md 5), one mark a side in the first port's shape and color.
                    Repeater {
                        model: node.collapsed && node.tier <= 1 ? [node.inputs, node.outputs] : []
                        delegate: PortDot {
                            required property var modelData
                            required property int index
                            visible: modelData.length > 0
                            x: (index === 1 ? node.width : 0) - width / 2
                            y: node.height / 2 - height / 2
                            shape: modelData.length > 0 ? modelData[0].shape : "circle"
                            fill: modelData.length > 0 ? node.canvasView.portColor(modelData[0].color) : "transparent"
                            body: node.look.body
                            corner: face.corner
                            wired: modelData.some(p => p.wired)
                        }
                    }

                    // While running the edge pulses (15), on the render thread.
                    Rectangle {
                        visible: face.running && face.full
                        anchors.fill: parent
                        radius: face.corner
                        color: "transparent"
                        border.width: 1
                        border.color: node.look.accent
                        SequentialAnimation on opacity {
                            loops: Animation.Infinite
                            running: face.running && face.full
                            OpacityAnimator { from: 1; to: 0.45; duration: 1600; easing.type: Easing.InOutSine }
                            OpacityAnimator { from: 0.45; to: 1; duration: 1600; easing.type: Easing.InOutSine }
                        }
                    }
                    // Bypassed and missing nodes: a dashed edge.
                    Shape {
                        visible: face.dashed
                        anchors.fill: parent
                        ShapePath {
                            strokeWidth: 1
                            strokeColor: node.missing ? node.look.error : node.look.bypassEdge
                            strokeStyle: ShapePath.DashLine
                            dashPattern: [4, 3]
                            fillColor: "transparent"
                            PathRectangle {
                                x: 0.5
                                y: 0.5
                                width: node.width - 1
                                height: node.height - 1
                                radius: Math.max(0, face.corner - 0.5)
                            }
                        }
                    }
                    // While running: progress along the header's bottom edge.
                    Rectangle {
                        visible: face.running && node.progress >= 0 && !node.collapsed
                        x: 1
                        y: node.canvasModel.headerHeight - 2
                        width: node.width - 2
                        height: 2
                        color: node.look.hairline
                        Rectangle {
                            width: parent.width * Math.max(0, Math.min(1, node.progress))
                            height: 2
                            color: node.look.accent
                        }
                    }
                    Row {
                        id: meta
                        visible: face.full
                        x: node.width - width - (face.compact && face.full ? face.padX + 14 + face.u : 2.5 * face.u)
                        y: ((node.collapsed ? node.height : node.canvasModel.headerHeight) - height) / 2
                        spacing: face.u
                        // Where it runs (#405): a kind glyph, quiet when it follows the workflow's default, a pill when it differs. Also the control
                        // that chooses (FugueCanvas.openRunOn); in the meta row's width, so the title elides before it.
                        Loader {
                            id: runOnLoader
                            active: decor.runOnShown
                            visible: active
                            anchors.verticalCenter: parent.verticalCenter
                            sourceComponent: RunOnBadge {
                                id: runOnChip
                                look: node.look
                                nodeId: node.nodeId
                                routedTo: node.runsOn
                                info: decor.runOnInfo
                                onTapped: node.canvasView.openRunOn(node.selected ? node.canvasModel.selectedIds() : [node.nodeId], runOnChip)
                            }
                        }
                        // Warnings: a count and the triangle, in the label color. Hovered, they
                        // show the warnings; a click keeps them up (#72; the canvas's one card).
                        Loader {
                            id: warningsLoader
                            // Made only while the node has warnings: no items for the others.
                            active: node.warnings.length > 0
                            visible: active
                            anchors.verticalCenter: parent.verticalCenter
                            sourceComponent: Item {
                                id: warningsBadge
                                objectName: "warningsBadge"
                                width: warningsRow.implicitWidth
                                height: warningsRow.implicitHeight
                                // Reachable by the keyboard: Enter or Space keeps the card up, with the focus on its first button.
                                activeFocusOnTab: true
                                Accessible.role: Accessible.Button
                                Accessible.name: qsTr("Warnings: %1").arg(node.warnings.length)
                                Keys.onReturnPressed: event => KitKeys.press(event, () => { node.canvasView.showWarnings(node.nodeId, node.warnings, warningsBadge, true); node.canvasView.focusWarnings() })
                                Keys.onEnterPressed: event => KitKeys.press(event, () => { node.canvasView.showWarnings(node.nodeId, node.warnings, warningsBadge, true); node.canvasView.focusWarnings() })
                                Keys.onSpacePressed: event => KitKeys.press(event, () => { node.canvasView.showWarnings(node.nodeId, node.warnings, warningsBadge, true); node.canvasView.focusWarnings() })
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: -2
                                    visible: warningsBadge.activeFocus && FocusInput.keyboard
                                    color: "transparent"
                                    radius: 3
                                    border.width: 2
                                    border.color: node.look.accent
                                }
                                Row {
                                    id: warningsRow
                                    spacing: face.u
                                    Text {
                                        textFormat: Text.PlainText
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: node.warnings.length
                                        color: node.look.label
                                        font.pixelSize: node.look.captionSize
                                    }
                                    Glyph {
                                        anchors.verticalCenter: parent.verticalCenter
                                        name: "triangle-alert"
                                        look: node.look
                                        color: node.look.label
                                    }
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    function show(pin) {
                                        node.canvasView.showWarnings(node.nodeId, node.warnings, warningsBadge, pin)
                                    }
                                    onEntered: show(false)
                                    onExited: node.canvasView.hideWarnings()
                                    onClicked: show(true)
                                }
                            }
                        }
                        Glyph {
                            id: pinMark
                            visible: node.pinned
                            anchors.verticalCenter: parent.verticalCenter
                            name: "pin"
                            look: node.look
                            color: node.look.label
                        }
                        Glyph {
                            id: stateMark
                            objectName: "nodeStateGlyph"
                            visible: face.stateGlyph !== ""
                            anchors.verticalCenter: parent.verticalCenter
                            name: face.stateGlyph
                            look: node.look
                            color: face.failed || node.missing ? node.look.error : face.waiting ? node.look.attention : face.frozen ? node.look.text : node.look.label
                            RotationAnimator on rotation {
                                running: face.running && face.full
                                // A stopped animator leaves the angle it reached: the mark that follows (a check, a warning) would stay tilted.
                                onRunningChanged: if (!running) stateMark.rotation = 0
                                loops: Animation.Infinite
                                from: 0
                                to: 360
                                duration: 900
                            }
                        }
                    }

                    // Bypassed (spec 3.5): a dashed line in the type color from the input to each
                    // output it feeds.
                    Repeater {
                        model: face.bypassed && node.rowsMade && !node.collapsed && face.full ? node.outputs : []
                        delegate: Shape {
                            id: pass
                            required property var modelData
                            readonly property var from: {
                                for (const p of node.inputs)
                                    if (p.name === modelData.passFrom)
                                        return p
                                return null
                            }
                            visible: from !== null
                            ShapePath {
                                strokeWidth: 2
                                strokeColor: node.canvasView.portColor(pass.modelData.color)
                                strokeStyle: ShapePath.DashLine
                                dashPattern: [2, 2]
                                fillColor: "transparent"
                                startX: 0
                                startY: pass.from ? pass.from.y : 0
                                PathCubic {
                                    x: node.width
                                    y: pass.modelData.y
                                    control1X: node.width * 0.5
                                    control1Y: pass.from ? pass.from.y : 0
                                    control2X: node.width * 0.5
                                    control2Y: pass.modelData.y
                                }
                            }
                        }
                    }

                    // A group: the layers glyph as its kind mark, and how many nodes it holds.
                    Glyph {
                        visible: node.groupSize > 0
                        x: 3 * face.u - 1
                        y: (node.canvasModel.headerHeight - height) / 2
                        look: node.look
                        name: "layers"
                        color: node.look.label
                        font.pixelSize: 12
                    }
                    // A placeholder's note (spec 11.6).
                    Text {
                        textFormat: Text.PlainText
                        visible: node.missing && face.full && !node.collapsed
                        x: 3 * face.u
                        y: node.height - face.bottomInset - node.canvasModel.rowHeight
                        width: node.width - 6 * face.u
                        height: node.canvasModel.rowHeight
                        verticalAlignment: Text.AlignVCenter
                        text: qsTr("Not installed. Find it in packs…")
                        elide: Text.ElideRight
                        color: node.look.label
                        font.pixelSize: node.look.captionSize
                    }

                    // Cannot run now (8.5): what is missing and how to fix it, in a chip under the
                    // node in the label color, until a run says more.
                    Rectangle {
                        objectName: "noticeChip"
                        visible: !face.failed && node.notice !== "" && face.full
                        y: node.height + Math.round(1.5 * face.u)
                        width: node.width
                        height: noticeText.height + 3 * face.u
                        radius: node.look.smallCorner
                        color: node.look.well
                        Rectangle {
                            width: 2
                            height: parent.height
                            color: node.look.label
                        }
                        Glyph {
                            x: 2 * face.u
                            y: 1.5 * face.u
                            name: "triangle-alert"
                            look: node.look
                            color: node.look.label
                        }
                        Text {
                            id: noticeText
                            x: 2 * face.u + 14 + 1.5 * face.u
                            y: 1.5 * face.u
                            width: parent.width - x - 2 * face.u
                            text: node.notice
                            wrapMode: Text.Wrap
                            maximumLineCount: 4
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                            lineHeightMode: Text.FixedHeight
                            lineHeight: 15
                            color: node.look.text
                            font.pixelSize: node.look.labelSize
                        }
                    }

                    // In error: the message in a chip under the node (4.7). A click lists the
                    // run's errors and brings this node to the middle of the view.
                    Rectangle {
                        id: errorChip
                        objectName: "errorChip"
                        // The whole message (its paths too) is read here: "More" opens it, and it can be selected and copied.
                        property bool expanded: false
                        visible: face.failed && node.error !== "" && face.full
                        y: node.height + Math.round(1.5 * face.u)
                        width: node.width
                        height: (errorChip.expanded ? errorFull.height : errorText.height) + (errorMore.visible ? errorMore.height + face.u : 0) + 3 * face.u + (installPackChip.visible ? installPackChip.height + face.u : 0)
                        radius: node.look.smallCorner
                        color: node.look.errorChip
                        // Hangs below the card: part of the card's hit shape, so neither its tip nor its tap reaches through another card.
                        containmentMask: CardTopMask { item: errorChip; card: node }
                        // The model hit-tests the chip as part of this card (CanvasModel::setErrorChip); a magnifier's copy is not a card.
                        readonly property real reportedY: visible ? y : 0
                        readonly property real reportedHeight: visible ? height : 0
                        onReportedYChanged: reportChip()
                        onReportedHeightChanged: reportChip()
                        Component.onCompleted: reportChip()
                        // Kept in properties: `node` is already gone when the chip is destroyed.
                        readonly property string reportedId: node.lensCopy ? "" : node.nodeId
                        readonly property var reportedModel: node.canvasModel
                        Component.onDestruction: if (reportedId !== "" && reportedModel) reportedModel.setErrorChip(reportedId, 0, 0)
                        function reportChip() {
                            if (!node.lensCopy && node.canvasModel)
                                node.canvasModel.setErrorChip(node.nodeId, reportedY, reportedHeight)
                        }
                        clip: true // so the mask also reaches its children (the full text, More, the install button)
                        // The full text (a missing pack's words are short; the technical text is here).
                        HoverHandler { id: errorHover }
                        ToolTip.visible: errorHover.hovered && node.error !== ""
                        ToolTip.delay: node.look.tooltipDelay
                        ToolTip.text: node.errorDetail !== "" ? node.errorDetail : node.error
                        // WithinBounds: a press the chip takes goes no further, not on to a card under it (DragThreshold lets it through).
                        TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: node.canvasView.showNodeError(node.nodeId) }
                        Rectangle {
                            width: 2
                            height: parent.height
                            color: node.look.error
                        }
                        Glyph {
                            x: 2 * face.u
                            y: 1.5 * face.u
                            name: "triangle-alert"
                            look: node.look
                            color: node.look.error
                        }
                        Text {
                            id: errorText
                            x: 2 * face.u + 14 + 1.5 * face.u
                            y: 1.5 * face.u
                            width: parent.width - x - 2 * face.u
                            visible: !errorChip.expanded
                            text: node.error
                            wrapMode: Text.Wrap
                            maximumLineCount: 4
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                            lineHeightMode: Text.FixedHeight
                            lineHeight: 15
                            color: node.look.text
                            font.pixelSize: node.look.labelSize
                        }
                        TextEdit {
                            id: errorFull
                            objectName: "errorFull"
                            x: errorText.x
                            y: errorText.y
                            width: errorText.width
                            visible: errorChip.expanded
                            readOnly: true
                            selectByMouse: true
                            persistentSelection: true
                            text: node.errorDetail !== "" ? node.errorDetail : node.error
                            wrapMode: TextEdit.Wrap
                            textFormat: TextEdit.PlainText
                            color: node.look.text
                            selectionColor: node.look.accent
                            selectedTextColor: node.look.accentForeground
                            font.pixelSize: node.look.labelSize
                            Accessible.role: Accessible.StaticText
                            Accessible.name: text
                        }
                        Text {
                            id: errorMore
                            objectName: "errorMore"
                            visible: errorText.truncated || errorChip.expanded
                            x: errorText.x
                            y: errorText.y + (errorChip.expanded ? errorFull.height : errorText.height) + face.u
                            text: errorChip.expanded ? qsTr("Less") : qsTr("More")
                            textFormat: Text.PlainText
                            color: node.look.accent
                            font.pixelSize: node.look.captionSize
                            font.underline: true
                            Accessible.role: Accessible.Button
                            Accessible.name: text
                            TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: errorChip.expanded = !errorChip.expanded }
                        }
                        // A node of a pack that is not installed: the button of the banner's flow (#91,
                        // Settings > Packs, which asks before it installs and before it trusts).
                        Rectangle {
                            id: installPackChip
                            objectName: "installPackChip"
                            visible: node.errorPack.installable === true
                            x: errorText.x
                            y: errorText.y + (errorChip.expanded ? errorFull.height : errorText.height) + face.u
                            width: installPackText.implicitWidth + 4 * face.u
                            height: 7 * face.u
                            radius: node.look.smallCorner
                            color: node.look.accent
                            Text {
                                id: installPackText
                                anchors.centerIn: parent
                                text: qsTr("Install…")
                                textFormat: Text.PlainText
                                color: node.look.accentForeground
                                font.pixelSize: node.look.captionSize
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: App.workflows.installPackById(node.errorPack.id)
                            }
                        }
                    }
                }
            }
        }
    }
}
