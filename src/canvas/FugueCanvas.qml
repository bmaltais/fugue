pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Shapes
import Fugue
import "widgets"
import "../kit/KitKeys.js" as KitKeys

// The canvas (spec 12): nodes as items and wires as one Shape each, under one item that is
// moved and scaled to pan and zoom (12.2, spike 05). The model is a CanvasModel
// (canvas_model.h); it owns the document, the geometry and every check, so this file only
// draws and turns pointer and key input into calls on it.
//
// One MouseArea under the world takes every press, hit-testing ports and nodes through the
// model, so the node delegates carry no input handlers but three made only where they show: a
// node's warning badge (#72), a group card's Enter button and the in-place title editor (#74).
// Navigation follows 12.3: the legacy
// preset (ComfyUI's default) pans with a left-drag on empty canvas and zooms with the wheel;
// the standard preset selects with a left-drag and pans with the wheel. In both, middle-drag
// and Space+drag pan, a touchpad (a wheel event with a scroll phase;
// never told by pixelDelta, which a mouse wheel can carry too) pans and a pinch zooms, and
// right-drag does nothing.
//
// Editing (12.4): Shift or Ctrl+click adds a node to the selection, or takes one already in
// it out; Alt+drag clones what it drags and Alt+click takes the node out of the selection;
// Ctrl+Alt+click on a port disconnects it; Shift+drag from an output moves all its links.
// Each edit is one step on the model's undo stack. The keys (copy, paste, delete, undo...)
// are commands (canvas_commands.h); zoom and fit commands arrive as the model's
// zoomRequested and fitRequested.
//
// The look is docs/canvas-look.md, from theme.look (look.h). Layers, back to front: the dot
// grid (one shader), frames, comments, wires, the highlighted wires' casings, reroute points,
// node shadows (one shared 9-slice texture, its own Repeater so it batches), nodes, frame
// titles when zoomed out, control panels (ControlPanel.qml, 4.5.2), the dragged link; then, in screen space, the cut handle, the
// marquee, the reason chip and the zoom pill. Detail follows the zoom tier (`tier`), never
// the zoom itself, so a wheel step wakes nothing until a tier changes.
FocusScope {
    id: canvas

    required property CanvasModel model
    // "legacy" or "standard" (12.3): settings.json's navigation, bound in Main.qml.
    property string navigation: "legacy"
    // The bars the window may hide (#129): the toolbar above a selection, the group breadcrumb and the
    // run and zoom pills.
    property bool selectionToolbarShown: true
    property bool breadcrumbShown: true
    // How far from the left the top-left corner is covered (the menu bar's handle, #160); the breadcrumb keeps clear of it.
    property real leadingClear: 0
    property bool runPillShown: true
    property bool zoomPillShown: true
    // What floats over the canvas, the run toolbar's box (an Item in this canvas's coordinates),
    // or null: Fit keeps the nodes out from under it (reservedTop, reservedBottom).
    property Item floatingBar: null
    readonly property real barGap: 2 * look.unit
    readonly property bool barAtTop: floatingBar !== null && floatingBar.y + floatingBar.height / 2 < height / 2
    readonly property real reservedTop: barAtTop ? floatingBar.y + floatingBar.height + barGap : 0
    readonly property real reservedBottom: floatingBar !== null && !barAtTop ? height - floatingBar.y + barGap : 0
    readonly property real minZoom: 0.1
    readonly property real maxZoom: 4
    readonly property alias zoom: world.scale
    readonly property alias panX: world.x
    readonly property alias panY: world.y

    // For node search (#18): a double-click on empty canvas, and a link let go on empty
    // canvas (`from` is the dragged port: {node, port, output}), at a world point.
    signal searchRequested(real x, real y)
    signal linkReleased(var from, real x, real y)
    // A right-click, in canvas coordinates: the window opens the context menu (#50).
    signal contextMenuRequested(real x, real y)
    // A named menu (menus.h) for the selection at a canvas point: the selection toolbar's (#74).
    signal menuRequested(string kind, real x, real y)
    // A control panel's menu (4.5.2) at a canvas point: `section` -1 the panel's, else that section's.
    signal panelMenuRequested(string panel, int section, real x, real y, bool byKey)

    property bool spaceHeld: false
    // What a press, a drag and a release mean is the gesture module's (canvas_gesture.h, model.gesture): this
    // file passes it the pointer and what only it knows (the zoom, the magnifier, the cut handle), and
    // carries out what it asks for (the pan, the search, the drop choice, a viewer).
    // "pan", "move", "link", "marquee", "resize", or "alt" (a press with Alt on a node, not yet a drag)
    // while a button is down
    readonly property string gesture: model.gesture.current
    readonly property point pressAt: model.gesture.pressAt     // where the gesture began, in canvas coordinates
    readonly property point pointer: model.gesture.pointer     // the pointer in canvas coordinates
    readonly property bool travelled: model.gesture.travelled
    readonly property string pressedNode: model.gesture.pressedNode
    readonly property string resizeCorner: model.gesture.resizeCorner // the corner being dragged
    property point panStart       // world.x, world.y when a pan began
    property string hoverProblem: ""
    readonly property var linkDrag: model.linkDrag
    readonly property bool dragging: linkDrag.node !== undefined
    // Below this zoom node text is too small to read and is not drawn.
    readonly property real readableZoom: 0.5
    // The zoom tier (docs/canvas-look.md 14): 0 full detail, 1 the map (from half the
    // readable zoom), 2 the overview.
    readonly property int tier: world.scale >= readableZoom ? 0 : world.scale >= readableZoom / 2 ? 1 : 2

    // What the pointer is over, worked out by the model as it moves (no handlers per item).
    property string hoveredNode: ""
    property var hoverPort: ({})
    property var hoverLink: ({})
    // Where a tag was clicked, until the pointer leaves that spot: the click draws the wire in full, and a short wire's cut handle
    // would appear under the pointer, so a second click would remove the link (8.4).
    property var tagPressedAt: null
    // The list item row under the pointer (CanvasModel::listItemAt, 12.6): its wire is lit and so is the node it comes from.
    property var hoverItem: ({})
    // Where a link or a list item being dragged would go into a list (CanvasGesture::insertAt): the insertion line and its hint.
    readonly property var insertAt: model.gesture.insertAt
    // The wire a drop would insert the node into (#949), for a node being moved (CanvasGesture::spliceAt) or one dragged
    // out of the node library (paletteSplice, which the window sets): its row, or -1.
    property var paletteSplice: ({})
    readonly property int spliceRow: model.gesture.spliceAt.row ?? paletteSplice.row ?? -1
    // The resize corner the pointer is on, {node, corner} (#49, #63): any corner of an open
    // node, a square 4u wide (at least 12 screen px) inside it, unless a port is there too
    // (a port wins: a link drag from it); and the one being dragged.
    property var hoverCorner: ({})
    function cornerAt(w) {
        if (tier !== 0 || model.portAt(w.x, w.y, Math.max(8, 10 / world.scale)).node !== undefined)
            return ({})
        return model.resizeCornerAt(w.x, w.y, Math.max(4 * model.unit, 12 / world.scale))
    }
    // Whether the canvas takes the pointer at a point where a card lies over another (the cover over the nodes).
    function covers(px, py) {
        if (inLens(px, py) || panelAt(px, py))
            return false
        const w = toWorld(px, py)
        if (!model.cardUnderAt(w.x, w.y))
            return false
        if (cornerAt(w).corner !== undefined)
            return true
        const card = topCard(w)
        return card !== null && !model.takesPointer(card, canvas.mapToItem(null, px, py))
    }
    // The card that takes the pointer at the world point (on top by its body or its error chip), or null.
    function topCard(w) {
        const top = model.cardOwnerAt(w.x, w.y)
        for (let i = 0; i < nodes.count; ++i) {
            const card = nodes.itemAt(i) as CanvasNode
            if (card && card.nodeId === top)
                return card
        }
        return null
    }
    // Whether the card `nodeId` is the one that takes the pointer at `point` of `item` (CardTopMask): what a card shows takes
    // the pointer only there. The one rule behind the press (covers), the wheel (cardWheel) and the pinch, the volume wheel and
    // the hover help of a card. The model owns it (CanvasModel::cardOnTopAt): the error chip is part of its card there.
    function isTopAt(nodeId, item, point) {
        const at = canvas.mapFromItem(item, point.x, point.y)
        const w = toWorld(at.x, at.y)
        return model.cardOnTopAt(nodeId, w.x, w.y)
    }
    // The wheel of what a card shows (a scrolling text, a 3D view, a picture viewer) goes only to the card on top at the point.
    // A text takes the plain wheel while its card is selected (as a 3D view's, #437); a viewer says itself which wheel is its
    // own. Returns whether it was taken; if not, the wheel goes on as if that thing were not there.
    function cardWheel(wheel) {
        if (inLens(wheel.x, wheel.y) || panelAt(wheel.x, wheel.y))
            return false
        const card = topCard(toWorld(wheel.x, wheel.y))
        if (!card)
            return false
        const at = canvas.mapToItem(null, wheel.x, wheel.y)
        const target = model.wheelTargetAt(card, at)
        const bar = target as FugueScrollBar
        if (bar) {
            if (!card.selected || wheel.modifiers !== Qt.NoModifier)
                return false
            bar.scrollBy(wheel)
            return true
        }
        const viewer = (target as CompareView) || (target as ViewportView) || (target as PanoramaView)
        return viewer !== null && viewer.wheelBy(wheel, at)
    }
    // The Frame edge or corner the pointer is on, {frame, edge} (5.1): a band 8 screen px wide (at least 2u) along each edge, a
    // corner a square 1.5 bands each way; where no node or port is, at any zoom, as the gesture module takes a press.
    property var hoverFrameEdge: ({})
    // The width of that band, in world units.
    function frameEdgeBand() { return Math.max(2 * model.unit, 8 / world.scale) }
    function frameEdgeAt(w, overNode, overPort) {
        if (overNode || overPort)
            return ({})
        return model.frameEdgeAt(w.x, w.y, frameEdgeBand())
    }
    // The Frame the pointer is over (not over a node), and the one being resized: each shows its resize marks, as a hovered
    // node does.
    property string hoverFrame: ""
    property string resizingFrame: ""
    // The resize cursor of a corner or an edge: diagonal one way for nw and se, the other for ne and sw, across for a side.
    function cornerCursor(corner) {
        if (corner === "n" || corner === "s")
            return Qt.SizeVerCursor
        if (corner === "e" || corner === "w")
            return Qt.SizeHorCursor
        return corner === "nw" || corner === "se" ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor
    }
    // `wiresChanged`: the wires changed under a still pointer, so the hovered one is looked up
    // again even when its row number is the same (that row may hold another link now).
    function updateHover(px, py, wiresChanged) {
        // Over a control panel nothing under it is pointed at (a link being dragged finds no port there either).
        if (panelAt(px, py) && !inLens(px, py)) {
            closeLens()
            lensTimer.stop()
            lensCandidate = ""
            clearHover()
            return
        }
        followLens(px, py)
        const w = toWorld(px, py)
        const n = gesture === "" ? model.nodeAt(w.x, w.y) : ""
        if (n !== hoveredNode)
            hoveredNode = n
        const c = n !== "" ? cornerAt(w) : ({})
        if (c.node !== hoverCorner.node || c.corner !== hoverCorner.corner)
            hoverCorner = c
        const p = (tier <= 1 || inLens(px, py)) && (gesture === "" || gesture === "link")
            ? model.portAt(w.x, w.y, Math.max(8, 10 / scaleAt(px, py))) : ({})
        // The item too: the sockets of a list input's rows (a wire ends on each) are ports of their own.
        if (p.node !== hoverPort.node || p.port !== hoverPort.port || p.output !== hoverPort.output || p.item !== hoverPort.item)
            hoverPort = p
        const fe = gesture === "" ? frameEdgeAt(w, n !== "", p.node !== undefined) : ({})
        if (fe.frame !== hoverFrameEdge.frame || fe.edge !== hoverFrameEdge.edge)
            hoverFrameEdge = fe
        const over = gesture === "" && n === "" ? model.frameUnder(w.x, w.y, frameEdgeBand()) : ""
        if (over !== hoverFrame)
            hoverFrame = over
        const it = tier === 0 && gesture === "" && n !== "" ? model.listItemAt(w.x, w.y) : ({})
        const onItem = it.item !== undefined && it.item >= 0 && it.item < it.count
        if (onItem !== (hoverItem.node !== undefined) || (onItem && (it.node !== hoverItem.node || it.port !== hoverItem.port
                || it.item !== hoverItem.item || it.link !== hoverItem.link))) {
            hoverItem = onItem ? it : ({})
            refreshHighlights()
        }
        const l = tier === 0 && gesture === "" && n === "" && p.node === undefined && !model.linksHidden
            ? model.linkAt(w.x, w.y, 6 / world.scale) : ({})
        if (l.row !== hoverLink.row || (wiresChanged && (l.toNode !== hoverLink.toNode || l.toPort !== hoverLink.toPort
                || l.item !== hoverLink.item || l.fromNode !== hoverLink.fromNode || l.midX !== hoverLink.midX
                || l.midY !== hoverLink.midY))) {
            hoverLink = l
            refreshHighlights()
        }
    }
    function clearHover() {
        hoveredNode = ""
        hoverCorner = ({})
        hoverFrameEdge = ({})
        hoverFrame = ""
        hoverPort = ({})
        if (hoverItem.node !== undefined) {
            hoverItem = ({})
            refreshHighlights()
        }
        if (hoverLink.row !== undefined) {
            hoverLink = ({})
            refreshHighlights()
        }
    }

    // The wires drawn on top with a casing: the selection's and the hovered one (8.2). Worked
    // out once per event loop pass however many rows changed, and only for a selection of a
    // reasonable size: lighting every wire of a select-all shows nothing and costs a Shape each.
    readonly property int maxHighlights: 64
    property var highlightRows: []
    function refreshHighlights() { Qt.callLater(canvas.computeHighlights) }
    // A clicked wire (or the wires a clicked tag stands for) is followed to its ends: it is drawn again over the nodes,
    // and each node it joins has a ring in its color ({node, color}).
    property var pickedRows: []
    property var linkEnds: []
    function computePicked() {
        const rows = Array.from(model.linkSelection).filter(r => wires.itemAt(r) !== null).slice(0, maxHighlights)
        const ends = []
        for (const r of rows) {
            const w = wires.itemAt(r)
            for (const node of [w.fromNode, w.toNode])
                if (!ends.some(e => e.node === node))
                    ends.push({ node: node, color: w.color })
        }
        if (rows.length !== pickedRows.length || rows.some((r, i) => r !== pickedRows[i]))
            pickedRows = rows
        if (JSON.stringify(ends) !== JSON.stringify(linkEnds))
            linkEnds = ends
    }
    function computeHighlights() {
        computePicked()
        let rows = model.linkRows(model.selection)
        if (rows.length > maxHighlights)
            rows = []
        // The links picked by a click (a wire or a tag), and what the hovered wire or tag stands for (a source's tag: all its links).
        const picked = Array.from(model.linkSelection)
        if (hoverLink.row !== undefined)
            picked.push(...hoverLink.rows)
        for (const r of picked)
            if (rows.indexOf(r) < 0)
                rows.push(r)
        if (hoverItem.link !== undefined && hoverItem.link >= 0 && rows.indexOf(hoverItem.link) < 0)
            rows.push(hoverItem.link)
        if (rows.length !== highlightRows.length || rows.some((r, i) => r !== highlightRows[i]))
            highlightRows = rows
    }
    Connections {
        target: canvas.model
        function onSelectionChanged() { canvas.refreshHighlights() }
        function onLinkSelectionChanged() { canvas.refreshHighlights() }
    }
    Connections {
        target: canvas.model.links
        function onRowsInserted() { canvas.rehover(); canvas.refreshHighlights() }
        function onRowsRemoved() { canvas.highlightRows = []; canvas.pickedRows = []; canvas.linkEnds = []; canvas.rehover(); canvas.refreshHighlights() }
        // A wire moved (one signal per wire): looked at once, after the batch.
        function onDataChanged() { if (canvas.gesture === "" && canvas.hoverLink.row !== undefined) Qt.callLater(canvas.rehover) }
        function onModelReset() { canvas.hoverLink = ({}); canvas.highlightRows = []; canvas.pickedRows = []; canvas.linkEnds = []; canvas.refreshHighlights() }
    }
    // An edit from a key (undo, delete) changed the wires: what the pointer is over is worked
    // out again now, so a cut handle never stays on a link that moved or went.
    function rehover() {
        if (gesture !== "")
            return
        if (hover.hovered)
            updateHover(hover.point.position.x, hover.point.position.y, true)
        else if (hoverLink.row !== undefined)
            clearHover()
    }

    // The world area on screen, and the padded area nodes draw their detail in. The padded
    // one moves only when the view leaves it, so a pan does not wake every node each frame.
    readonly property rect viewArea: Qt.rect(-world.x / world.scale, -world.y / world.scale,
                                             width / world.scale, height / world.scale)
    property rect detailArea
    function updateDetailArea() {
        const v = viewArea, d = detailArea
        if (v.x >= d.x && v.y >= d.y && v.x + v.width <= d.x + d.width && v.y + v.height <= d.y + d.height
                && d.width <= v.width * 3)
            return
        const padX = v.width / 2, padY = v.height / 2
        detailArea = Qt.rect(v.x - padX, v.y - padY, v.width + 2 * padX, v.height + 2 * padY)
    }
    onViewAreaChanged: {
        updateDetailArea()
        closeLens()
        if (dropChoice.node !== undefined)
            chooseDrop(null) // the list sits by the drop on screen
        closeWarnings() // the warnings card sits by its badge on screen: a pan or a zoom takes it away
    }

    function toWorld(px, py) {
        if (inLens(px, py))
            return lensWorld.mapFromItem(canvas, px, py) // the magnified node's world (#74)
        return Qt.point((px - world.x) / world.scale, (py - world.y) / world.scale)
    }
    // The zoom a point is seen at: the magnifier's inside it, else the canvas's.
    function scaleAt(px, py) { return inLens(px, py) ? lensWorld.scale : world.scale }

    // The magnifier (#74): far out (the map tier and beyond), a short hover over a node shows it
    // at zoom 1 over itself, its ports live, so a wire can start there; during a drag the node
    // under the pointer shows its own, to drop on. Inside it, toWorld() goes through it, so hover,
    // press and drop work as on the canvas. The view never moves; leaving it, a pan or a zoom, or
    // a press off its ports closes it.
    // settings.json's hover_magnifier (#123), bound in Main.qml: off unless turned on.
    property bool hoverMagnifier: false
    onHoverMagnifierChanged: {
        if (!hoverMagnifier) {
            lensTimer.stop()
            lensCandidate = ""
            closeLens()
        }
    }
    property string lensNode: ""
    property string lensCandidate: ""
    // A wire started in the magnifier: once it travels, that magnifier goes, so the canvas around
    // (and the next node's magnifier) can be reached.
    property bool lensSource: false
    readonly property bool lensOpen: lensNode !== ""
    function inLens(px, py) {
        return lensOpen && px >= lens.x && py >= lens.y && px < lens.x + lens.width && py < lens.y + lens.height
    }
    function openLens(node) {
        lensNode = node
        model.setLensNode(node)
    }
    function closeLens() {
        if (lensNode === "")
            return
        lensNode = ""
        model.setLensNode("")
    }
    // Called with the pointer: inside the magnifier it stays; elsewhere the node under it, far out,
    // is the next one to magnify after a short hover.
    function followLens(px, py) {
        if (gesture === "link" && lensSource && travelled) {
            lensSource = false
            closeLens()
        }
        if (inLens(px, py))
            return
        closeLens()
        if (!hoverMagnifier)
            return
        const w = Qt.point((px - world.x) / world.scale, (py - world.y) / world.scale)
        const n = tier >= 1 && (gesture === "" || gesture === "link") ? model.nodeAt(w.x, w.y) : ""
        if (n !== lensCandidate) {
            lensCandidate = n
            if (n !== "")
                lensTimer.restart()
            else
                lensTimer.stop()
        }
    }
    Timer {
        id: lensTimer
        interval: canvas.gesture === "link" ? 300 : 400
        onTriggered: {
            if (canvas.tier >= 1 && canvas.lensCandidate !== "" && canvas.lensCandidate !== canvas.lensNode)
                canvas.openLens(canvas.lensCandidate)
        }
    }
    onTierChanged: if (tier === 0) closeLens()
    // Where the pointer is, in world coordinates; the middle of the view when it is outside.
    // The `node.search` command (Tab, Shift+A) opens search here.
    function pointerWorld() {
        const p = hover.hovered ? hover.point.position : Qt.point(width / 2, height / 2)
        return toWorld(p.x, p.y)
    }
    HoverHandler {
        id: hover
        // The scene sends the pointer's place again when the view moves under it: only a place that differs is the person's move
        // (a jump along a link moves the view, and the port that lands under the pointer is not one the person pointed at).
        property point lastPlace: Qt.point(-1, -1)
        onPointChanged: {
            if (point.position !== lastPlace) {
                lastPlace = point.position
                const tag = canvas.tagPressedAt
                if (tag && Math.hypot(point.position.x - tag.x, point.position.y - tag.y) > cutHandle.width)
                    canvas.tagPressedAt = null
                canvas.model.jumps.pointerMoved()
            }
            if (canvas.gesture === "")
                canvas.updateHover(point.position.x, point.position.y)
        }
        onHoveredChanged: if (!hovered) canvas.clearHover()
    }
    // A paste lands at the pointer, wherever the view has moved since it stopped.
    Binding {
        target: canvas.model
        property: "pointer"
        value: hover.hovered ? canvas.toWorld(hover.point.position.x, hover.point.position.y) : undefined
    }
    function zoomAt(px, py, factor) {
        const s = Math.max(minZoom, Math.min(maxZoom, world.scale * factor))
        const w = toWorld(px, py)
        world.scale = s
        world.x = px - w.x * s
        world.y = py - w.y * s
        rememberView()
    }
    function panBy(dx, dy) {
        world.x += dx
        world.y += dy
        rememberView()
    }
    function rememberView() {
        autoFramed = false
        const c = toWorld(width / 2, height / 2)
        model.setView(c.x, c.y, world.scale)
    }
    property bool fitOnReset: false
    // A document opened while the canvas is hidden (the App view or the apps shelf is in its place) is placed for the size the
    // canvas had when it was last laid out: a hidden item is not laid out, so a window resized or tiled since is not in it, and
    // the nodes land off to a side or out of sight (the graph "empty" after Open in Graph, #397). Placed again, the same way,
    // when the canvas is shown at its size.
    property bool placedHidden: false
    property bool fittedHidden: false
    // The view is the one fit() chose and the person has not moved it: it is fitted again when the canvas's size changes (a split
    // restored at start lays the areas out after the opener has fitted the graph for the whole window, #486). A pan or a zoom
    // (rememberView) ends it, so a view the person set is never touched by a resize.
    property bool autoFramed: false
    function fitUnlessViewed() {
        if (model.view.zoom === undefined) {
            fit()
            fittedHidden = !visible
            autoFramed = true
        }
    }
    function refitAutoFramed() {
        if (autoFramed && visible && !placedHidden && width > 0 && height > 0)
            fit()
    }
    function placeAgain() {
        if (!visible || !placedHidden)
            return
        placedHidden = false
        if (fittedHidden)
            fit()
        else
            applyView()
        fittedHidden = false
    }
    // The layout can set the width and the height in separate passes (a loaded machine spreads them over frames): place
    // once the size has stopped changing, not at the first change, or the nodes are centred for the size in between.
    Timer {
        id: placeWhenSettled
        interval: 60
        onTriggered: {
            canvas.placeAgain()
            const due = canvas.onceSettled
            canvas.onceSettled = []
            for (const then of due)
                then()
        }
    }
    // What needs the view as it will be (a node for the middle of a graph that was just brought on screen) waits here for the same moment.
    property var onceSettled: []
    function whenSettled(then) {
        onceSettled = onceSettled.concat([then])
        placeWhenSettled.restart()
    }
    function sizeSet() {
        if ((placedHidden && visible) || onceSettled.length > 0)
            placeWhenSettled.restart()
        if (!(placedHidden && visible))
            refitAutoFramed()
    }
    onWidthChanged: sizeSet()
    onHeightChanged: sizeSet()
    onVisibleChanged: {
        if (placedHidden && visible)
            placeWhenSettled.restart()
        // The text window is the Graph's: it goes with it (the App page, or an area with another view, shows instead).
        if (!visible && textDialog)
            textDialog.close()
    }
    function fit() {
        if (model.fitView(width, height, reservedTop, reservedBottom))
            applyView()
    }
    function applyView() {
        const v = model.view
        world.scale = v.zoom !== undefined ? v.zoom : 1
        const c = v.center !== undefined ? v.center : [width / 2, height / 2]
        world.x = width / 2 - c[0] * world.scale
        world.y = height / 2 - c[1] * world.scale
    }
    // The look (look.h), and the port colors as a JS object, converted once per theme change.
    readonly property CanvasLook look: App.theme.look
    // The window's runs (#19, run/canvas_runs.h), when the app gives them: a window made
    // without them (most tests) draws no run pill and no running dots.
    readonly property CanvasRuns windowRuns: App.runs
    readonly property var ports: App.theme.look.ports
    readonly property var shadowMargins: App.theme.look.shadowMargins
    // A port color key from the model (CanvasModel::colorKey).
    function portColor(key) {
        const c = ports[key]
        return c !== undefined ? c : ports.declared
    }
    // A wire's tangent length (8.1), the same rule as the model's.
    function bend(ax, bx) {
        const u = look.unit, run = bx - ax
        return run >= 6 * u ? Math.max(6 * u, Math.min(40 * u, run * 0.5)) : 12 * u + Math.min(Math.abs(run), 100 * u) * 0.25
    }

    // Nodes follow the desktop text size.
    Binding { target: canvas.model; property: "textSize"; value: App.theme.textSize }
    // and the node style (settings.json's node_style, live): the face's metrics, so ports and wires follow.
    Binding { target: canvas.model; property: "nodeStyle"; value: canvas.look.nodeStyle }

    // A port is hit within 10 pixels on screen, and never less than its own size, wherever ports
    // are drawn: the map tier too (#74, as ComfyUI). In the overview a press is on the node.
    function portUnder(px, py) {
        const tolerance = portTolerance(px, py)
        if (tolerance <= 0)
            return ({})
        const w = toWorld(px, py)
        return model.portAt(w.x, w.y, tolerance)
    }
    // The reach of a port at a screen point in world units there, or 0 where none can be hit (the overview).
    function portTolerance(px, py) {
        return !inLens(px, py) && (tier > 1 || panelAt(px, py)) ? 0 : Math.max(8, 10 / scaleAt(px, py))
    }

    clip: true
    focus: true
    // A graph flows left to right in every language: positions are geometry the file keeps,
    // so the canvas is never mirrored (the window around it is).
    LayoutMirroring.enabled: false
    LayoutMirroring.childrenInherit: true
    Component.onCompleted: {
        applyView()
        placePanels()
    }
    Connections {
        target: canvas.model
        // A workflow put in (opened, or a tab switched to) with no saved view is fitted, as View > Fit
        // does (#162); documentReplaced comes just before the documentReset that follows it.
        function onDocumentReplaced() { canvas.fitOnReset = true }
        function onDocumentReset() {
            canvas.autoFramed = false
            canvas.fittedHidden = false
            canvas.placedHidden = !canvas.visible
            canvas.applyView()
            // Not at once: the opener goes on (it checks the workflow, which changes the nodes' heights)
            // and the fit comes after, if the view is still unset then.
            if (canvas.fitOnReset && canvas.model.view.zoom === undefined)
                Qt.callLater(canvas.fitUnlessViewed)
            canvas.fitOnReset = false
        }
        function onViewMoveRequested() { canvas.applyView() }
        function onZoomRequested(factor) { canvas.zoomAt(canvas.width / 2, canvas.height / 2, factor) }
        function onFitRequested() { canvas.fit() }
    }

    // Esc closes the drop list or a pinned warnings card first, before the window's keys (Leave group, Cancel run) see it. The links picked by a
    // click let go on the same press and do not keep it: Esc is also what it was on a canvas with no link picked. A key that has a shortcut
    // comes to ShortcutOverride first and is not sent on as a key press when it is accepted, so the links let go in both places.
    Keys.onShortcutOverride: event => {
        if (event.key !== Qt.Key_Escape)
            return
        canvas.model.clearLinkSelection()
        event.accepted = dropChoice.node !== undefined || warningsNode !== ""
    }
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape && canvas.dropChoice.node !== undefined) {
            canvas.chooseDrop(null)
            event.accepted = true
            return
        }
        if (event.key === Qt.Key_Escape && canvas.warningsNode !== "") {
            canvas.closeWarnings()
            event.accepted = true
            return
        }
        if (event.key === Qt.Key_Escape) // no shortcut took it (nothing to leave or cancel): the links still let go
            canvas.model.clearLinkSelection()
        if (event.key === Qt.Key_Z && !(event.modifiers & ~Qt.ShiftModifier) && canvas.model.selectedCompare() !== "") {
            // Z held peeks at 100% of the selected Compare Images node's larger picture (#420); nothing else owns Z in
            // the canvas and compare contexts (the Canvas view's Z is the zoom tool, a context of its own).
            if (!event.isAutoRepeat)
                canvas.peekCompare(true)
            event.accepted = true
            return
        }
        if (event.key === Qt.Key_Space) {
            // A Space press alone does nothing; held, a drag pans (12.3).
            if (!event.isAutoRepeat)
                canvas.spaceHeld = true
            event.accepted = true
        }
    }
    Keys.onReleased: event => {
        if (event.key === Qt.Key_Z && canvas.peekItem) {
            if (!event.isAutoRepeat)
                canvas.peekCompare(false)
            event.accepted = true
            return
        }
        if (event.key === Qt.Key_Space) {
            if (!event.isAutoRepeat)
                canvas.spaceHeld = false
            event.accepted = true
        }
    }

    Rectangle {
        anchors.fill: parent
        color: canvas.look.canvas
    }
    // The dot grid (11): a dot every 6u in world space, a major one every fifth, in one draw.
    // Minor dots fade out between zoom 0.5 and 0.35. The software renderer has no shaders.
    Loader {
        anchors.fill: parent
        active: GraphicsInfo.api !== GraphicsInfo.Software
        sourceComponent: ShaderEffect {
            readonly property size size: Qt.size(width, height)
            readonly property point origin: Qt.point(world.x, world.y)
            readonly property real zoom: world.scale
            readonly property real spacing: 6 * canvas.look.unit
            readonly property real minorAlpha: Math.max(0, Math.min(1, (world.scale - 0.35) / 0.15))
            readonly property real minorRadius: 0.9
            readonly property real majorRadius: 1.2
            readonly property color dotColor: canvas.look.dot
            readonly property color majorColor: canvas.look.dotMajor
            fragmentShader: "qrc:/canvas/shaders/grid.frag.qsb"
        }
    }

    MouseArea {
        id: input
        objectName: "canvasInput"
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
        cursorShape: canvas.gesture === "resize" ? canvas.cornerCursor(canvas.resizeCorner)
                   : canvas.gesture === "" && canvas.hoverCorner.corner !== undefined
                     ? canvas.cornerCursor(canvas.hoverCorner.corner)
                   : canvas.gesture === "" && canvas.hoverFrameEdge.edge !== undefined
                     ? canvas.cornerCursor(canvas.hoverFrameEdge.edge)
                   : canvas.gesture === "pan" ? Qt.ClosedHandCursor
                   : canvas.spaceHeld ? Qt.OpenHandCursor : Qt.ArrowCursor

        onPressed: mouse => press(mouse)
        onPositionChanged: mouse => move(mouse)
        onReleased: mouse => release(mouse)
        onCanceled: canvas.model.gesture.cancel()
        onDoubleClicked: mouse => doubleClick(mouse)
        onWheel: wheel => turn(wheel)

        function press(mouse) {
            canvas.closeWarnings() // a pinned warnings card goes at a click elsewhere
            if (canvas.dropChoice.node !== undefined)
                canvas.chooseDrop(null) // so does a wire waiting for its port
            // A second button while one holds a gesture is left out of it (no context menu mid-drag).
            if (!canvas.model.gesture.admit(mouse.button, mouse.buttons))
                return
            // A field on the canvas (a widget being typed into) gives up its focus first: the
            // canvas is its focus scope, so forceActiveFocus alone would hand focus back to it.
            if (canvas.Window.activeFocusItem)
                canvas.Window.activeFocusItem.focus = false
            canvas.forceActiveFocus()
            // In the magnifier only a port is taken (a wire starts); a press anywhere else closes
            // it and is a press on the canvas under it.
            if (canvas.inLens(mouse.x, mouse.y) && canvas.portUnder(mouse.x, mouse.y).node === undefined)
                canvas.closeLens()
            const onCut = cutHandle.visible && Math.hypot(mouse.x - cutHandle.cx, mouse.y - cutHandle.cy) <= cutHandle.width / 2
            if (canvas.hoverLink.mark !== undefined)
                canvas.tagPressedAt = Qt.point(mouse.x, mouse.y)
            // A press on a Frame's edge resizes it: which one is asked before the gesture clears the hover.
            const at = canvas.toWorld(mouse.x, mouse.y)
            const edge = canvas.frameEdgeAt(at, canvas.model.nodeAt(at.x, at.y) !== "", false)
            canvas.model.gesture.press(Qt.point(mouse.x, mouse.y), at, mouse.button,
                                       mouse.modifiers, canvas.portTolerance(mouse.x, mouse.y), onCut)
            canvas.resizingFrame = canvas.gesture === "resize" && canvas.pressedNode === "" ? (edge.frame ?? "") : ""
            if (canvas.gesture === "link") {
                canvas.lensSource = canvas.inLens(mouse.x, mouse.y)
                canvas.hoverProblem = ""
            }
        }

        function move(mouse) {
            canvas.model.gesture.move(Qt.point(mouse.x, mouse.y), canvas.toWorld(mouse.x, mouse.y),
                                      canvas.portTolerance(mouse.x, mouse.y), mouse.modifiers)
            if (canvas.gesture === "pan") {
                world.x = canvas.panStart.x + mouse.x - canvas.pressAt.x
                world.y = canvas.panStart.y + mouse.y - canvas.pressAt.y
            } else if (canvas.gesture === "link") {
                const port = canvas.portUnder(mouse.x, mouse.y)
                canvas.hoverProblem = port.node !== undefined
                    ? canvas.model.dragProblem(port.node, port.port, port.output, true) : ""
                canvas.updateHover(mouse.x, mouse.y)
            }
        }

        function release(mouse) {
            // A link let go over a control panel goes nowhere: the node under it is not what the person sees there.
            if (canvas.gesture === "link" && canvas.panelAt(mouse.x, mouse.y)) {
                canvas.model.gesture.cancel()
                return
            }
            canvas.model.gesture.release(Qt.point(mouse.x, mouse.y), canvas.toWorld(mouse.x, mouse.y),
                                         mouse.button, mouse.modifiers, canvas.portTolerance(mouse.x, mouse.y))
        }
        function doubleClick(mouse) {
            canvas.model.gesture.doubleClick(Qt.point(mouse.x, mouse.y), canvas.toWorld(mouse.x, mouse.y),
                                             mouse.button, canvas.portTolerance(mouse.x, mouse.y))
        }

        function turn(wheel) {
            // A touchpad is told by its scroll phase alone. Never by the device type (Qt on
            // Wayland calls an ordinary mouse a "touchpad": seen on the owner's machine, type
            // TouchPad, phase none, angle 120, pixel 15) and never by pixelDelta (a mouse wheel
            // can carry one, and a high-resolution wheel sends fractions of a notch).
            const trackpad = wheel.phase !== Qt.NoScrollPhase
            const pixels = wheel.pixelDelta.x !== 0 || wheel.pixelDelta.y !== 0
            const zooms = (wheel.modifiers & Qt.ControlModifier)
                || (!trackpad && canvas.navigation === "legacy")
            if (zooms) {
                const steps = (trackpad && pixels ? wheel.pixelDelta.y / 50 : wheel.angleDelta.y / 120)
                canvas.zoomAt(wheel.x, wheel.y, Math.pow(1.1, steps))
            } else if (trackpad && pixels) {
                canvas.panBy(wheel.pixelDelta.x, wheel.pixelDelta.y)
            } else {
                canvas.panBy(wheel.angleDelta.x / 2, wheel.angleDelta.y / 2)
            }
        }
    }

    // Each Frame's switch (5.1), by id: state, title and the check's warning.
    readonly property var switches: model.frameSwitches

    // A Frame title's size in world units (#72): it zooms with the canvas, as ComfyUI's group
    // titles do, down to 10 px on screen, where it stops so it still reads.
    readonly property real frameTitleWorld: Math.max(look.frameTitleSize, Math.ceil(10 / world.scale))

    // The height of a Frame's title band in world units (at least a node header): what the gesture
    // module takes a press on a Frame's title to be.
    readonly property real frameBand: Math.max(model.headerHeight, frameTitleWorld + 4 * look.unit / Math.min(1, world.scale))

    Binding { target: canvas.model.gesture; property: "navigation"; value: canvas.navigation }
    Binding { target: canvas.model.gesture; property: "spaceHeld"; value: canvas.spaceHeld }
    Binding { target: canvas.model.gesture; property: "tier"; value: canvas.tier }
    // A list input's items have rows and wire ends of their own at full detail only (12.6).
    Binding { target: canvas.model; property: "itemRows"; value: canvas.tier === 0 }
    Binding { target: canvas.model.gesture; property: "zoom"; value: world.scale }
    Binding { target: canvas.model.gesture; property: "panX"; value: world.x }
    Binding { target: canvas.model.gesture; property: "panY"; value: world.y }
    Binding { target: canvas.model.gesture; property: "frameBand"; value: canvas.frameBand }
    // What the gesture module asks the window for.
    Connections {
        target: canvas.model.gesture
        function onPanStarted() { canvas.panStart = Qt.point(world.x, world.y) }
        function onPanFinished() { canvas.rememberView() }
        function onPressStarted() { canvas.clearHover() }
        // The hovered wire's cut handle removes its link (8.2).
        function onCutHandlePressed() {
            const l = canvas.hoverLink
            if (l.mark !== undefined)
                return
            canvas.clearHover()
            canvas.model.disconnectInput(l.toNode, l.toPort, l.item)
        }
        function onFinished(kind) {
            canvas.hoverPort = ({})
            if (kind === "link")
                canvas.hoverProblem = ""
        }
        function onDropRequested(node, at) { canvas.dropOnNode(node, at.x, at.y) }
        function onLinkReleased(from, at) { canvas.linkReleased(from, at.x, at.y) }
        function onSearchRequested(at) { canvas.searchRequested(at.x, at.y) }
        function onContextMenuRequested(at) { canvas.contextMenuRequested(at.x, at.y) }
        // A double click on a picture: the viewer of its kind, when the node has a picture to show (#62, #73).
        function onViewerRequested(kind, node) { canvas.openViewer(kind, node, null) }
    }

    // The viewer of a node's result, of the kind a double-click on it opens (CanvasModel::pictureViewer, resultPreview), from the
    // card or from a control panel. `from`: what has the keys again when the text window closes (the large views, which are
    // popups, give them back themselves).
    function openViewer(kind, node, from) {
        if (["compare", "paint", "text", "media"].indexOf(kind) < 0 && !(App.runs && App.runs.imageFile(node) !== ""))
            return
        model.endMove()
        if (kind === "text") // a text result's excerpt: the whole result, read-only, in the text window (#715)
            openTextResult(node)
        else if (kind === "media")
            openMedia(node)
        else if (kind === "compare")
            openCompare(node)
        else if (kind === "crop")
            openCrop(node)
        else if (kind === "paint")
            openPaint(node) // Paint: its layers over the input picture, or a blank canvas
        else if (kind === "mask")
            openMask(node) // Paint Mask: its picture is the editor's; Load Image's is the large view
        else
            openImage(node)
        textReturn = kind === "text" ? from : null
    }
    property Item textReturn: null

    // The large view of a Compare Images node (#62): its viewer on the full files.
    function openCompare(node) {
        // Made on the first use: the window keeps its item budget (#5).
        if (!compareDialog)
            compareDialog = compareDialogComponent.createObject(canvas, {canvasModel: canvas.model})
        compareDialog.openFor(node)
    }
    // The large views of any node's picture and of a Crop's frame (#73), made on first use.
    function openImage(node) {
        if (!imageDialog)
            imageDialog = imageDialogComponent.createObject(canvas, {canvasModel: canvas.model})
        imageDialog.openFor(node)
    }
    // The large view of a video: the same player, bigger (#116), made on first use.
    function openMedia(node) {
        if (!mediaDialog)
            mediaDialog = mediaDialogComponent.createObject(canvas, {canvasModel: canvas.model})
        mediaDialog.openFor(node)
    }
    // What a note's rendering takes from the look: the theme's text colours and the type scale, in world units.
    function noteStyle(noteId, focusedLink) {
        return {noteId: noteId, textPx: look.textSize, mono: "monospace", strong: look.text, link: look.accent, focusedLink: focusedLink,
                focus: Qt.alpha(look.accent, 0.3), imageWidth: Math.round(58 * look.unit)}
    }
    // The text window on a note: its Markdown, with the note itself drawn as it is typed, and a preview under the text.
    function openNoteText(note) {
        if (!visible)
            return
        if (!textDialog)
            textDialog = textDialogComponent.createObject(canvas, {edits: model.widgets, canvasModel: model})
        textDialog.openForNote(note)
    }
    // Add note: at the menu's point, else under the pointer when it is over the canvas, else in the middle of the view; then its text.
    function addNoteAt(target) {
        const at = target.x !== undefined ? Qt.point(target.x, target.y) : pointerWorld()
        openNoteText(model.addNote(at.x, at.y))
    }
    // The text window of a node's text input (#715), made on the first use: `input` empty is the node's first multiline input.
    function openText(node, input) {
        if (!visible) // a Graph that is not shown has no text to edit (Alt+T on the App page names the hidden graph's selection)
            return
        if (!textDialog)
            textDialog = textDialogComponent.createObject(canvas, {edits: model.widgets, canvasModel: model})
        textDialog.openFor(node, input)
    }
    // ... read-only on the whole text a node's last run made (a double-click on its text excerpt, as a double-click on a picture
    // opens its large view).
    function openTextResult(node) {
        if (!visible)
            return
        if (!textDialog)
            textDialog = textDialogComponent.createObject(canvas, {edits: model.widgets, canvasModel: model})
        textDialog.openForResult(node)
    }
    // ... read-only on the skill a node follows (#945).
    function openSkill(node, input) {
        if (!visible)
            return
        if (!textDialog)
            textDialog = textDialogComponent.createObject(canvas, {edits: model.widgets, canvasModel: model})
        textDialog.openForSkill(node, input)
    }
    // Back into a field focusedTextField() gave, after the keys were elsewhere (the help panel).
    function reopenTextField(field: Item) {
        (field as InputWidget)?.openEditor()
    }
    // The text input (a line or multiline widget) whose inline editor holds the focus: its InputWidget, else null.
    function focusedTextField() {
        for (let item = Window.activeFocusItem; item; item = item.parent) {
            const host = item.host
            if (host && host.nodeId !== undefined && host.editingText && (host.kind === "multiline" || host.kind === "line"))
                return host
        }
        return null
    }
    property var textDialog: null
    Component {
        id: textDialogComponent
        TextDialog {
            onClosed: {
                const back = canvas.textReturn
                canvas.textReturn = null
                if (canvas.visible)
                    (back && back.visible ? back : canvas).forceActiveFocus()
            }
        }
    }
    property var mediaDialog: null
    Component {
        id: mediaDialogComponent
        MediaDialog {}
    }
    // The mask editor of a node with a mask input (#174, spec 14.4), made on the first use: the picture
    // is Load Image's file (also when the node crops or resizes it), or the one arriving at Paint Mask's image, the mask the one
    // stored; OK sets the input as one undo step. Nothing opens without a picture: a notice says why.
    function openMask(node) {
        const state = model.maskState(node)
        if (state.input === undefined || state.editable === false)
            return
        const picture = App.runs ? App.runs.filePicture(node) : ({})
        if (picture.url === undefined) {
            App.workflows.notify(state.over ? qsTr("Run the node above first: there is no picture to paint on yet.")
                                 : picture.reshapedLink ? qsTr("Turn Resize and Crop off, or set the file on the node, to paint a mask.")
                                 : qsTr("Pick an image first: there is no picture to paint on yet."))
            return
        }
        if (!maskDialog)
            maskDialog = maskDialogComponent.createObject(canvas, {look: App.theme.look})
        maskDialog.nodeId = node
        maskDialog.imageSource = picture.url
        maskDialog.imageSize = Qt.size(picture.width, picture.height)
        maskDialog.maskPath = App.runs.inputFile(state.path)
        maskDialog.open()
    }
    property var maskDialog: null
    Component {
        id: maskDialogComponent
        MaskEditor {
            property string nodeId
            onSaved: path => canvas.model.setMaskPath(nodeId, path)
        }
    }
    // The paint window of a node with a paint input (#181, spec 14.4): the MaskEditor with its layers, on the
    // picture arriving at the node's image input, or a blank canvas of its Width and Height (else the size
    // the stored painting has); OK sets the input as one undo step. A linked picture that has not run says so.
    function openPaint(node) {
        const state = model.paintState(node)
        if (state.input === undefined || state.editable === false)
            return
        let picture = ""
        let size = Qt.size(state.width, state.height)
        if (state.linked) {
            const found = App.runs ? App.runs.inputPicture(node, state.over) : ({})
            if (found.file === undefined) {
                App.workflows.notify(qsTr("Run the node above first: there is no picture to paint on yet."))
                return
            }
            picture = found.file
            size = Qt.size(found.width, found.height)
        }
        if (!paintDialog)
            paintDialog = paintDialogComponent.createObject(canvas, {look: App.theme.look})
        const stored = App.runs ? App.runs.inputFile(state.path) : ""
        if (size.width <= 0 || size.height <= 0)
            size = stored !== "" ? paintDialog.paintCanvas.fileSize(stored) : Qt.size(0, 0)
        if (size.width <= 0 || size.height <= 0) {
            App.workflows.notify(qsTr("Connect a picture, or set Width and Height: there is no canvas to paint on yet."))
            return
        }
        paintDialog.nodeId = node
        paintDialog.pictureFile = picture
        paintDialog.imageSize = size
        paintDialog.paintPath = stored
        paintDialog.open()
    }
    property var paintDialog: null
    Component {
        id: paintDialogComponent
        MaskEditor {
            property string nodeId
            objectName: "paintEditor"
            layers: true
            onSaved: path => {
                const problem = canvas.model.setPaintPath(nodeId, path)
                if (problem !== "")
                    App.workflows.notify(problem)
            }
        }
    }
    // The region picker of a Canvas Region (#213), made on the first use.
    function openRegion(node) {
        if (!regionDialog)
            regionDialog = regionDialogComponent.createObject(canvas, {edits: model.widgets})
        regionDialog.openFor(node)
    }
    property var regionDialog: null
    Component {
        id: regionDialogComponent
        RegionDialog {}
    }
    function openCrop(node) {
        // Load Image's crop is of its own file: there must be one, picked on the node.
        if (!model.isCrop(node)) {
            const state = model.cropRect(node)
            if (state.editable !== true)
                return
            // A crop left on a file that now comes from a link cannot be framed: the button takes it off.
            if (state.linkedFile && state.set) {
                if (model.setCropRect(node, {x: 0, y: 0, width: 0, height: 0}))
                    App.workflows.notify(qsTr("Crop removed. Set the file on the node to crop it again."))
                return
            }
            if (state.linkedFile || !App.runs || App.runs.filePicture(node).url === undefined) {
                App.workflows.notify(state.linkedFile ? qsTr("Set the file on the node to crop it.")
                                                      : qsTr("Pick an image first: there is no picture to crop yet."))
                return
            }
        }
        if (!cropDialog)
            cropDialog = cropDialogComponent.createObject(canvas, {canvasModel: canvas.model})
        cropDialog.openFor(node)
    }
    property var imageDialog: null
    Component {
        id: imageDialogComponent
        ImageDialog {}
    }
    property var cropDialog: null
    Component {
        id: cropDialogComponent
        CropDialog {}
    }
    // Hold-to-peek: the node's viewer is the one asked; a release, a lost focus or a lost window gives the view back.
    property var peekItem: null
    function peekCompare(down, cancel) {
        if (down) {
            const node = canvas.model.selectedCompare()
            for (let i = 0; !peekItem && i < nodes.count; ++i) {
                const item = nodes.itemAt(i) as CanvasNode
                if (item && item.nodeId === node)
                    peekItem = item.compareItem
            }
            if (peekItem)
                peekItem.peekDown()
        } else if (peekItem) {
            peekItem.peekUp(cancel === true)
            peekItem = null
        }
    }
    onActiveFocusChanged: if (!activeFocus) peekCompare(false, true)
    Connections {
        target: canvas.Window.window
        function onActiveChanged() { if (!canvas.Window.window.active) canvas.peekCompare(false, true) }
    }
    function copyCompareView(node) {
        let viewer = compareDialog && compareDialog.visible && compareDialog.nodeId === node ? compareDialog.viewer : null
        for (let i = 0; !viewer && i < nodes.count; ++i) {
            const item = nodes.itemAt(i) as CanvasNode
            if (item && item.nodeId === node)
                viewer = item.compareItem
        }
        if (viewer)
            viewer.grab(result => App.imageActions.copyImage(result.image))
    }
    // Copy view (compare.copy-view): the viewer open in the large view, else the node's own.
    Connections {
        target: App.imageActions
        function onViewCopyRequested(node) { canvas.copyCompareView(node) }
    }
    property var compareDialog: null
    Component {
        id: compareDialogComponent
        CompareDialog {}
    }

    PinchHandler {
        // A trackpad pinch arrives as a native zoom gesture; two fingers on a touch screen
        // also pan.
        target: null
        onScaleChanged: delta => canvas.zoomAt(centroid.position.x, centroid.position.y, delta)
        onTranslationChanged: delta => canvas.panBy(delta.x, delta.y)
    }

    Item {
        id: world
        objectName: "world"
        transformOrigin: Item.TopLeft

        // Frames (5.1, 10): flat regions in a role's tint, no shadow, no header bar.
        Repeater {
            model: canvas.model.frames
            delegate: Rectangle {
                id: frameBox
                required property var modelData
                readonly property var role: canvas.look.role(modelData.color || "muted")
                readonly property var info: canvas.switches[modelData.id]
                // The switch sits at the title's end, clear of the corner's resize square (12 screen px). A Frame too narrow
                // for it beside a title has none: its menu and keys switch it.
                readonly property bool switchShown: canvas.tier === 0 && modelData.width >= 40 * canvas.look.unit
                readonly property real switchRight: Math.max(3 * canvas.look.unit, 14 / world.scale)
                // What the title leaves free at the end: the switch (11u), its warning sign (6u) and a gap.
                readonly property real titleEnd: !switchShown ? 3 * canvas.look.unit
                    : switchRight + (12 + (info && info.warning !== "" ? 6 : 0)) * canvas.look.unit
                x: modelData.x
                y: modelData.y
                width: modelData.width
                height: modelData.height
                radius: canvas.look.corner
                color: role.frame
                border.width: 1
                border.color: role.frameEdge
                // The marks of a node's resize corners (ResizeMark, docs/canvas-look.md 10), in all four while the pointer is over
                // the Frame or it is being resized. The corner under the pointer is in `text`, and so are the two ends of an edge:
                // a Frame resizes by its sides as well. Zoomed out they keep their size on screen, as the hit band does.
                Loader {
                    id: frameMarks
                    readonly property var frame: parent.modelData
                    readonly property bool resizing: canvas.gesture === "resize" && canvas.resizingFrame === frame.id
                    readonly property string activeEdge: resizing ? canvas.resizeCorner
                        : canvas.hoverFrameEdge.frame === frame.id ? canvas.hoverFrameEdge.edge : ""
                    active: resizing || (canvas.gesture === "" && canvas.hoverFrame === frame.id)
                    anchors.fill: parent
                    sourceComponent: Item {
                        Repeater {
                            model: ["nw", "ne", "sw", "se"]
                            ResizeMark {
                                required property string modelData
                                readonly property bool aimed: frameMarks.activeEdge.length === 1 ? modelData.indexOf(frameMarks.activeEdge) >= 0
                                                                                                : modelData === frameMarks.activeEdge
                                objectName: "frameResizeMark-" + frameMarks.frame.id + "-" + modelData
                                corner: modelData
                                nodeCorner: canvas.look.corner
                                unit: canvas.look.unit / (canvas.tier === 0 ? 1 : world.scale)
                                color: aimed ? canvas.look.text : canvas.look.label
                                x: modelData.endsWith("w") ? 0 : frameMarks.width - width
                                y: modelData.startsWith("n") ? 0 : frameMarks.height - height
                            }
                        }
                    }
                }
                Text {
                    // Zoomed out, the title is drawn above the nodes instead (below).
                    visible: canvas.tier === 0 && canvas.renamingFrame !== parent.modelData.id
                    id: frameTitle
                    x: 3 * canvas.look.unit
                    y: 2 * canvas.look.unit
                    width: parent.width - x - frameBox.titleEnd
                    text: parent.modelData.title
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    objectName: "frameTitleText"
                    color: parent.role.frameTitle
                    font.pixelSize: canvas.frameTitleWorld
                    font.weight: Font.DemiBold
                }
                // The switch (5.1), with the compile check's warning before it when switching off would starve a node outside.
                Loader {
                    id: frameSwitch
                    active: frameBox.switchShown
                    anchors.fill: parent
                    sourceComponent: Item {
                        Item {
                            id: warningSign
                            visible: toggle.warning !== ""
                            objectName: "frameSwitchWarning-" + frameBox.modelData.id
                            width: 6 * canvas.look.unit
                            height: toggle.height
                            x: toggle.x - width
                            y: toggle.y
                            Glyph {
                                anchors.centerIn: parent
                                look: canvas.look
                                name: "triangle-alert"
                                // A fault only once the Frame is off; before that it is what a press would do.
                                color: toggle.position === "off" ? canvas.look.error : canvas.look.label
                                font.pixelSize: canvas.frameTitleWorld
                            }
                            HoverHandler { id: warningHover }
                            ToolTip.visible: warningHover.hovered
                            ToolTip.delay: canvas.look.tooltipDelay
                            ToolTip.text: toggle.warning
                        }
                        FrameSwitch {
                            id: toggle
                            objectName: "frameSwitch-" + frameBox.modelData.id
                            activeFocusOnTab: false // the keys switch it by command (frame.switch)
                            look: canvas.look
                            model: canvas.model
                            frame: frameBox.modelData.id
                            info: frameBox.info
                            x: frameBox.width - frameBox.switchRight - width
                            y: Math.round(2 * canvas.look.unit + (frameTitle.implicitHeight - height) / 2)
                        }
                    }
                }
                // The title edited in place (a double-click on it, Rename Frame; #74).
                Loader {
                    id: frameTitleEdit
                    readonly property var frame: parent.modelData
                    readonly property color ink: parent.role.frameTitle
                    active: canvas.renamingFrame === frame.id
                    x: 3 * canvas.look.unit
                    y: 2 * canvas.look.unit
                    width: parent.width - x - frameBox.titleEnd
                    sourceComponent: TitleEditor {
                        initial: frameTitleEdit.frame.title
                        color: frameTitleEdit.ink
                        font.pixelSize: canvas.frameTitleWorld
                        font.weight: Font.DemiBold
                        onDone: keep => {
                            if (keep)
                                canvas.model.renameFrame(frameTitleEdit.frame.id, text)
                            canvas.renamingFrame = ""
                        }
                    }
                }
            }
        }

        // Notes (10, spec 4.5): a comment is Markdown, drawn as rich text and a rule, nothing more at rest. The text is the theme's `label` and
        // `text`, the sizes are the type scale's. What may be in it (no HTML, no picture from the network, three kinds of link) is the
        // model's renderNote. Selected: the rule is the accent and a thin accent edge shows; a link under the pointer or under the keys
        // says where it goes in a small pill under the note (docs/canvas-look.md 10).
        Repeater {
            model: canvas.tier === 0 ? canvas.model.comments : []
            delegate: Item {
                id: note
                required property var modelData
                readonly property bool selected: canvas.model.selectedNote === modelData.id
                readonly property var rendered: canvas.model.renderNote(modelData.text, canvas.noteStyle(modelData.id, selected ? canvas.model.noteLink : -1))
                readonly property real gutter: 2 + 2.5 * canvas.look.unit
                // The link the keys are on, when the note is selected.
                readonly property var focused: selected && canvas.model.noteLink >= 0 ? rendered.links[canvas.model.noteLink] : undefined
                property real dx: 0
                property real dy: 0
                objectName: "note_" + modelData.id
                x: modelData.x + dx
                y: modelData.y + dy
                width: Math.max(20 * canvas.look.unit, modelData.width)
                height: Math.max(body.height, canvas.look.textSize * 1.4) + 4
                // The model needs the height as drawn: a Frame move carries the notes whose middle lies in it.
                onHeightChanged: canvas.model.setNoteHeight(modelData.id, height)
                Component.onCompleted: canvas.model.setNoteHeight(modelData.id, height)
                Rectangle {
                    visible: note.selected
                    x: -canvas.look.unit
                    y: -canvas.look.unit / 2
                    width: parent.width + 2 * canvas.look.unit
                    height: parent.height + canvas.look.unit
                    radius: canvas.look.smallCorner
                    color: "transparent"
                    border.width: 1
                    border.color: canvas.look.accent
                }
                Rectangle {
                    width: 2
                    height: parent.height
                    color: note.selected ? canvas.look.accent : canvas.look.hairlineStrong
                }
                // A press that is not on a link: select the note, drag to move it (one undo step), right-click for its menu, double-click to write.
                MouseArea {
                    id: grab
                    objectName: "noteArea"
                    anchors.fill: parent
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    property point origin
                    property bool moved: false
                    onPressed: mouse => {
                        canvas.forceActiveFocus()
                        canvas.model.selectNote(note.modelData.id)
                        origin = mapToItem(world, mouse.x, mouse.y)
                        moved = false
                        if (mouse.button === Qt.RightButton) {
                            const at = mapToItem(canvas, mouse.x, mouse.y)
                            canvas.menuRequested("note", at.x, at.y)
                        }
                    }
                    onPositionChanged: mouse => {
                        if (!pressed || !(pressedButtons & Qt.LeftButton))
                            return
                        const at = mapToItem(world, mouse.x, mouse.y)
                        if (!moved && Math.hypot(at.x - origin.x, at.y - origin.y) * world.scale < 4)
                            return
                        moved = true
                        note.dx += at.x - origin.x
                        note.dy += at.y - origin.y
                        origin = at // before the note moved under the pointer
                    }
                    onReleased: mouse => {
                        if (moved && mouse.button === Qt.LeftButton)
                            canvas.model.moveNote(note.modelData.id, note.x, note.y)
                    }
                    onDoubleClicked: mouse => {
                        if (mouse.button === Qt.LeftButton)
                            canvas.openNoteText(note.modelData.id)
                    }
                }
                NoteText {
                    id: body
                    x: note.gutter
                    y: 2
                    width: parent.width - x
                    model: canvas.model
                    look: canvas.look
                    html: note.rendered.html
                    empty: note.modelData.text === ""
                    placeholder: qsTr("Empty note: double-click to write")
                    focusedHref: note.focused ? note.focused.href : ""
                    onOpening: canvas.model.selectNote(note.modelData.id)
                }
                // Where the link under the pointer or under the keys goes: a web address in full, a node or Frame by its name.
                NoteTip {
                    objectName: "noteLinkTip"
                    look: canvas.look
                    info: body.info
                    x: note.gutter
                    y: parent.height + canvas.look.unit
                }
            }
        }

        // Wires (8): one Shape each, constant at rest; a state changes only opacity, and the
        // casing layer above draws the highlighted ones again. Dimmed while a link is dragged.
        Item {
            id: wireLayer
            visible: !canvas.model.linksHidden
            opacity: canvas.dragging ? 0.3125 : 1 // with each wire's 0.8: 0.25

            Repeater {
                id: wires
                objectName: "wires"
                model: canvas.model.links
                delegate: Shape {
                    id: wire
                    required property string path
                    required property string color
                    required property bool muted
                    required property bool tagged
                    required property bool drawn
                    required property string fromNode
                    required property string fromPort
                    required property string toNode
                    required property string toPort
                    required property real x1
                    required property real y1
                    required property real x2
                    required property real y2
                    // A tagged link is a stub at rest (8.4) and a faint wire in the map and overview. It is a wire when a node at an end or
                    // the link is selected, or Show tagged is on (`drawn`, whatever the count: the casing layer below draws no more than
                    // maxHighlights of them, and a Select all must not make a link vanish).
                    visible: !tagged || canvas.tier !== 0 || drawn
                    opacity: tagged && canvas.tier !== 0 && !drawn ? 0.3 : muted ? 0.4 : 0.8
                    ShapePath {
                        // Width changes only with the zoom tier: 4 px in the overview.
                        strokeWidth: canvas.tier === 2 ? 4 : 2
                        strokeColor: canvas.portColor(wire.color)
                        fillColor: "transparent"
                        capStyle: ShapePath.RoundCap
                        PathSvg { path: wire.path }
                    }
                }
            }

            // Tagged links (8.4): each end shows a 40 px stub that fades out in the type's color, and the source node's title on its
            // line in `label`. The model places them (link_tags.cpp: the title elides in the middle, and is shortened or hidden where it
            // would run into a node or another title). Under the casing layer: a lit wire is drawn over its stub.
            Binding { target: canvas.model; property: "tagFont"; value: canvas.look.labelSize }
            Repeater {
                objectName: "tagMarks"
                model: canvas.model.tagList
                // The model changes a mark in place, so a mark that stays keeps its item when another one moves.
                delegate: Item {
                    id: tag
                    required property string markId
                    required property var rows
                    required property real portX
                    required property real portY
                    required property real dir
                    required property string color
                    required property string title
                    required property string text
                    required property real fontPx
                    required property real lineX
                    required property real labelX
                    required property real labelWidth
                    required property bool elided
                    required property string accessibleName
                    required property rect hit
                    readonly property color ink: canvas.portColor(tag.color)
                    readonly property bool toward: tag.dir > 0
                    // The tag's hit area, which is also what assistive tools get.
                    x: tag.hit.x
                    y: tag.hit.y
                    width: tag.hit.width
                    height: tag.hit.height
                    Accessible.role: Accessible.Button
                    Accessible.name: tag.accessibleName
                    Accessible.description: qsTr("Click to select the link, or press J with the pointer on it to go along it")
                    Accessible.onPressAction: canvas.model.selectLinks(tag.rows)
                    Rectangle {
                        x: tag.lineX - tag.x
                        y: tag.portY - 1 - tag.y
                        width: 40
                        height: 2
                        gradient: Gradient {
                            orientation: Gradient.Horizontal
                            GradientStop { position: 0; color: Qt.rgba(tag.ink.r, tag.ink.g, tag.ink.b, tag.toward ? 0.85 : 0) }
                            GradientStop { position: 1; color: Qt.rgba(tag.ink.r, tag.ink.g, tag.ink.b, tag.toward ? 0 : 0.85) }
                        }
                        // The title whole, when the tag shows it shortened or not at all.
                        ToolTip.visible: tag.elided && canvas.hoverLink.mark === tag.markId
                        ToolTip.delay: canvas.look.tooltipDelay
                        ToolTip.text: tag.title
                    }
                    Text {
                        visible: tag.text !== ""
                        x: (tag.toward ? tag.labelX : tag.labelX - tag.labelWidth) - tag.x
                        y: tag.portY - height / 2 - tag.y
                        width: tag.labelWidth
                        text: tag.text // elided in the model, which knows how much is left
                        textFormat: Text.PlainText
                        horizontalAlignment: tag.toward ? Text.AlignLeft : Text.AlignRight
                        font.pixelSize: tag.fontPx
                        color: canvas.look.label
                    }
                }
            }

            // The selection's wires and the hovered one: a 6 px casing in the canvas color
            // under a 2.5 px stroke. At rest this layer has no items.
            Repeater {
                model: canvas.tier === 0 ? canvas.highlightRows : []
                delegate: Shape {
                    id: lit
                    required property int modelData
                    // The wires delegate (an inline Shape with path and color), so not a type to name.
                    readonly property var wire: wires.itemAt(modelData)
                    visible: wire !== null
                    ShapePath {
                        strokeWidth: 6
                        strokeColor: canvas.look.canvas
                        fillColor: "transparent"
                        capStyle: ShapePath.RoundCap
                        PathSvg { path: lit.wire ? lit.wire.path : "" }
                    }
                    ShapePath {
                        strokeWidth: 2.5
                        strokeColor: lit.wire ? canvas.portColor(lit.wire.color) : "transparent"
                        fillColor: "transparent"
                        capStyle: ShapePath.RoundCap
                        PathSvg { path: lit.wire ? lit.wire.path : "" }
                    }
                }
            }

            // The wire a drop would insert the node into (#949): the hover's casing with an accent rail each side, at
            // least 2 px on screen, so it reads at any zoom and around the node that lies on it.
            // Made only while there is one: an Instantiator, whose rows are objects, so the window has no item for it (#5).
            // Appended to the layer, so the running dots and reroute points after it are raised to stay over it.
            Instantiator {
                model: canvas.spliceRow >= 0 ? 1 : 0
                delegate: Shape {
                    id: spliceMark
                    parent: wireLayer
                    objectName: "spliceWire"
                    readonly property var wire: canvas.spliceRow >= 0 ? wires.itemAt(canvas.spliceRow) : null
                    readonly property real line: canvas.tier === 2 ? 4 : 2.5
                    readonly property real rail: Math.max(2, 2 / world.scale)
                    visible: wire !== null
                    ShapePath {
                        strokeWidth: spliceMark.line + 3 + 2 * spliceMark.rail
                        strokeColor: canvas.look.accent
                        fillColor: "transparent"
                        capStyle: ShapePath.RoundCap
                        PathSvg { path: spliceMark.wire ? spliceMark.wire.path : "" }
                    }
                    ShapePath {
                        strokeWidth: spliceMark.line + 3
                        strokeColor: canvas.look.canvas
                        fillColor: "transparent"
                        capStyle: ShapePath.RoundCap
                        PathSvg { path: spliceMark.wire ? spliceMark.wire.path : "" }
                    }
                    ShapePath {
                        strokeWidth: spliceMark.line
                        strokeColor: spliceMark.wire ? canvas.portColor(spliceMark.wire.color) : "transparent"
                        fillColor: "transparent"
                        capStyle: ShapePath.RoundCap
                        PathSvg { path: spliceMark.wire ? spliceMark.wire.path : "" }
                    }
                }
            }

            // Into a running node (8.2): a 7 px dot in the wire's color with a 2 px canvas ring
            // travels the wire every 900 ms. Only while a run is going, at the full tier.
            Repeater {
                objectName: "runningDots"
                model: canvas.windowRuns && canvas.tier === 0 ? canvas.windowRuns.runningWires : []
                delegate: Item {
                    id: dot
                    required property var modelData
                    z: 1 // over the splice mark
                    // The wire's own, live path (a node that moves or grows under a run bends it); the snapshot
                    // is only the first look, before the wire's item exists.
                    readonly property var wire: wires.itemAt(dot.modelData.row)
                    readonly property string wirePath: wire ? wire.path : dot.modelData.path
                    visible: !wire || wire.visible // not along a tagged link drawn as a stub
                    PathInterpolator {
                        id: along
                        path: Path {
                            PathSvg { path: dot.wirePath }
                        }
                        NumberAnimation on progress {
                            from: 0
                            to: 1
                            duration: 900
                            loops: Animation.Infinite
                        }
                    }
                    Rectangle {
                        x: along.x - 5.5
                        y: along.y - 5.5
                        width: 11
                        height: 11
                        radius: 5.5
                        color: canvas.look.canvas
                        Rectangle {
                            x: 2
                            y: 2
                            width: 7
                            height: 7
                            radius: 3.5
                            color: canvas.portColor(dot.modelData.color)
                        }
                    }
                }
            }

            // Reroute points: a 10 px dot in the wire's color with a 2 px canvas ring.
            Repeater {
                model: canvas.tier <= 1 ? canvas.model.reroutes : []
                delegate: Rectangle {
                    required property var modelData
                    z: 1 // over the splice mark
                    x: modelData.x - 7
                    y: modelData.y - 7
                    width: 14
                    height: 14
                    radius: 7
                    color: canvas.look.canvas
                    Rectangle {
                        x: 2
                        y: 2
                        width: 10
                        height: 10
                        radius: 5
                        color: canvas.portColor(parent.modelData.color)
                    }
                }
            }
        }

        // Node shadows (7): one pre-painted 9-slice texture per level, shared by every node,
        // in their own layer so they draw in one batch; off below the readable zoom. A node at
        // rest is level 1, a selected one 2, and the selected nodes being dragged 4 (lifted).
        Item {
            id: shadowLayer
            objectName: "shadows"
            visible: canvas.tier === 0
            readonly property bool lifting: canvas.gesture === "move" && canvas.travelled
            Repeater {
                model: canvas.model.nodes
                delegate: BorderImage {
                    required property real posX
                    required property real posY
                    required property real nodeWidth
                    required property real nodeHeight
                    required property bool selected
                    required property string mode
                    readonly property int level: selected ? (shadowLayer.lifting ? 4 : 2) : 1
                    readonly property int reach: canvas.shadowMargins[level - 1]
                    readonly property int edge: reach + canvas.look.corner + 1
                    x: posX - reach
                    y: posY - reach
                    width: nodeWidth + 2 * reach
                    height: nodeHeight + 2 * reach
                    opacity: mode === "mute" ? 0.4 : 1
                    source: level === 4 ? canvas.look.shadow4 : level === 2 ? canvas.look.shadow2 : canvas.look.shadow1
                    border.left: edge
                    border.top: edge
                    border.right: edge
                    border.bottom: edge
                    smooth: true
                }
            }
        }

        Repeater {
            id: nodes
            objectName: "nodes"
            model: canvas.model.nodes
            delegate: CanvasNode {
                canvasModel: canvas.model
                canvasView: canvas
                look: canvas.look
                linkDrag: canvas.linkDrag
                detailArea: canvas.detailArea
                tier: canvas.tier
                hovered: canvas.hoveredNode === nodeId || canvas.hoverItem.fromNode === nodeId
                pointed: canvas.hoveredNode === nodeId
                hoverKey: canvas.hoverPort.node === nodeId ? (canvas.hoverPort.output ? "o:" : "i:") + canvas.hoverPort.port : ""
                activeCorner: canvas.gesture === "resize" ? (canvas.pressedNode === nodeId ? canvas.resizeCorner : "")
                            : canvas.hoverCorner.node === nodeId ? canvas.hoverCorner.corner : ""
            }
        }

        // The live frame of a running node whose picture is hidden: beside its card, over the others.
        // An item exists only while a node has a frame (and while it fades): the Instantiator's rows
        // are objects, not items.
        Component {
            id: liveFrameComponent
            LiveFrame { look: canvas.look }
        }
        Instantiator {
            model: canvas.model.nodes
            delegate: QtObject {
                id: row
                required property string liveFrame
                required property real liveAspect
                required property string liveText
                required property string liveStage
                required property string runState
                required property real posX
                required property real posY
                required property real nodeWidth
                required property real nodeHeight
                property var overlay: null
                function open() {
                    if ((liveFrame === "" && liveText === "" && liveStage === "") || overlay)
                        return
                    overlay = liveFrameComponent.createObject(world, {source: row})
                    overlay.gone.connect(() => {
                        const gone = overlay
                        overlay = null
                        if (gone)
                            gone.destroy()
                    })
                }
                onLiveFrameChanged: open()
                onLiveTextChanged: open()
                onLiveStageChanged: open()
                Component.onCompleted: open()
                Component.onDestruction: if (overlay) overlay.destroy()
            }
        }

        // Zoomed out, frame titles sit above the nodes on their frame's fill, so the frames
        // read as the map; at least 10 px on screen.
        Repeater {
            model: canvas.tier > 0 ? canvas.model.frames : []
            delegate: Rectangle {
                required property var modelData
                readonly property var role: canvas.look.role(modelData.color || "muted")
                visible: canvas.renamingFrame !== modelData.id // edited in place below (#74)
                readonly property real s: 1 / world.scale
                x: modelData.x + 3 * canvas.look.unit
                y: modelData.y + 2 * canvas.look.unit
                width: Math.min(titleText.implicitWidth + 4 * s, modelData.width - 6 * canvas.look.unit)
                height: titleText.implicitHeight
                color: role.frame
                Text {
                    id: titleText
                    x: 2 * parent.s
                    width: parent.width - 4 * parent.s
                    text: parent.modelData.title
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    objectName: "frameTitleText"
                    color: parent.role.frameTitle
                    font.pixelSize: canvas.frameTitleWorld
                    font.weight: Font.DemiBold
                }
            }
        }

        // Control panels (4.5.2): above the wires and the nodes (whose z is their stacking order), panned and zoomed with them.
        // Each takes its own presses, hover and wheel; the one taken last is in front. A move changes places only, so the panels
        // stay through it. An Instantiator, not a Repeater: with no panel the window has no item for them (its item budget, #5).
        // A place per panel, keyed by its id (placePanels), so the panels there stay as they are (their keys, a field being typed
        // into) when another comes or goes.
        ListModel { id: panelPlaces }
        Connections {
            target: canvas.model.nodes
            enabled: canvas.panelList.length > 0
            function onDataChanged() { Qt.callLater(canvas.readPanelValues) }
        }
        Instantiator {
            id: panelObjects
            model: panelPlaces
            delegate: ControlPanel {
                required property int index
                required property string key
                parent: world
                panel: canvas.panelList.find(entry => entry.id === key) ?? ({id: key, title: "", x: 0, y: 0, sections: []})
                canvasView: canvas
                values: canvas.panelValues
                // Under a node's live frame; in the file's order, which a panel back from an undo is not made in.
                z: canvas.frontPanel === panelId ? 500001 : 500000 + index / (panelObjects.count + 1)
            }
        }

        // A picked wire over the nodes, so it can be followed across them, and a ring around the nodes it joins (8.2). The
        // port marks at its ends are drawn again on top, or the wire and the ring would cover them. None of it takes the
        // pointer. Made only while a
        // wire is picked: an Instantiator, as for the splice mark, so at rest the window has no item for it (#5).
        Instantiator {
            model: canvas.pickedRows.length > 0 ? 1 : 0
            delegate: Item {
                id: pickedLayer
                parent: world
                objectName: "pickedWires"
                z: 550000 // over the nodes and a control panel, under a dragged link's target ring
                visible: !canvas.model.linksHidden
                readonly property real line: Math.max(2.5, 2 / world.scale)
                function card(nodeId) {
                    for (let i = 0; i < nodes.count; ++i) {
                        const item = nodes.itemAt(i)
                        if (item && item.nodeId === nodeId)
                            return item
                    }
                    return null
                }
                Repeater {
                    model: canvas.pickedRows
                    delegate: Shape {
                        id: over
                        required property int modelData
                        readonly property var wire: wires.itemAt(modelData)
                        visible: wire !== null
                        ShapePath {
                            strokeWidth: pickedLayer.line + 3.5
                            strokeColor: canvas.look.canvas
                            fillColor: "transparent"
                            capStyle: ShapePath.RoundCap
                            PathSvg { path: over.wire ? over.wire.path : "" }
                        }
                        ShapePath {
                            strokeWidth: pickedLayer.line
                            strokeColor: over.wire ? canvas.portColor(over.wire.color) : "transparent"
                            fillColor: "transparent"
                            capStyle: ShapePath.RoundCap
                            PathSvg { path: over.wire ? over.wire.path : "" }
                        }
                    }
                }
                Repeater {
                    model: canvas.linkEnds
                    delegate: Rectangle {
                        required property var modelData
                        objectName: "linkEndRing"
                        readonly property var card: pickedLayer.card(modelData.node)
                        // A group's ring goes around its whole stack, as its selection ring does (CanvasNode).
                        readonly property real stack: card && card.groupSize > 0 ? canvas.look.unit : 0
                        // Outside the selection ring's 4 px, so a selected end shows both.
                        readonly property real reach: 4 + border.width
                        visible: card !== null
                        x: card ? card.x - reach : 0
                        y: card ? card.y - reach : 0
                        width: card ? card.width + 2 * reach + stack : 0
                        height: card ? card.height + 2 * reach + stack : 0
                        // The card's own corner (CanvasNode's), out by the reach.
                        readonly property int corner: canvas.look.nodeStyle === "compact"
                                                      ? Math.round(canvas.look.params.cornerGroup * canvas.look.unit) : canvas.look.corner
                        radius: corner > 0 ? corner + reach : 0
                        color: "transparent"
                        border.width: pickedLayer.line
                        border.color: canvas.portColor(modelData.color)
                    }
                }
                // Two a wire, its output's and its input's, as CanvasNode draws them; none in the overview, as there.
                Repeater {
                    model: canvas.tier <= 1 ? 2 * canvas.pickedRows.length : 0
                    delegate: PortDot {
                        required property int index
                        readonly property bool output: index % 2 === 0
                        readonly property var wire: wires.itemAt(canvas.pickedRows[Math.floor(index / 2)] ?? -1)
                        readonly property var card: wire ? pickedLayer.card(output ? wire.fromNode : wire.toNode) : null
                        // A collapsed node has one mark a side, in its first port's shape and color.
                        readonly property var port: {
                            if (!card)
                                return null
                            const ports = output ? card.outputs : card.inputs
                            return (card.collapsed ? ports[0] : ports.find(p => p.name === (output ? wire.fromPort : wire.toPort))) ?? null
                        }
                        objectName: "pickedPort"
                        visible: port !== null
                        x: wire ? (output ? wire.x1 : wire.x2) - width / 2 : 0
                        y: wire ? (output ? wire.y1 : wire.y2) - height / 2 : 0
                        shape: port ? port.shape : "circle"
                        fill: port ? canvas.portColor(port.color) : "transparent"
                        body: canvas.look.nodeStyle === "compact" ? canvas.look.canvas : canvas.look.body
                        corner: canvas.look.nodeStyle === "compact" ? Math.round(canvas.look.params.cornerGroup * canvas.look.unit)
                                                                  : canvas.look.corner
                        mask: port !== null && !card.collapsed && port.role === "mask"
                        // A list input with links has a plain mark on each item's row.
                        list: port !== null && !card.collapsed && port.list === true && !(port.items && port.items[0].linked)
                    }
                }
            }
        }

        // The valid target under a dragged link: a 2 px accent ring outside a 2 px body gap
        // around the port's grown mark (docs/canvas-look.md 5), 14 px filled or 10 hollow.
        Rectangle {
            id: targetRing
            z: 600000 // over the nodes and a control panel
            readonly property string shape: canvas.hoverPort.shape || "circle"
            readonly property bool round: shape === "circle" || shape === "ring"
            readonly property int mark: canvas.hoverPort.wired && shape !== "ring" && canvas.hoverPort.role !== "mask" ? 14 : 10
            visible: canvas.dragging && canvas.hoverPort.node !== undefined && canvas.hoverProblem === ""
            x: (canvas.hoverPort.x || 0) - width / 2
            y: (canvas.hoverPort.y || 0) - height / 2
            width: Math.round(mark * 1.4) + 8
            height: width
            radius: round ? width / 2 : Math.min(canvas.look.corner, 2) + 4
            rotation: shape === "diamond" ? 45 : 0
            scale: shape === "diamond" ? 0.8 : 1
            color: "transparent"
            border.width: 2
            border.color: canvas.look.accent
            Rectangle {
                anchors.fill: parent
                anchors.margins: 2
                radius: targetRing.round ? width / 2 : Math.max(0, targetRing.radius - 2)
                color: "transparent"
                border.width: 2
                border.color: canvas.look.body
            }
        }

        // The link being dragged, over the nodes: from its port to the pointer, or snapped to
        // the port under it when that can take it; dashed in the error color when it cannot.
        Shape {
            id: draggedLink
            z: 600000
            objectName: "draggedLink"
            // The default (geometry) renderer drew this wire as only its casing after a frame
            // had been drawn with the pointer still on the start port (a degenerate curve).
            preferredRendererType: Shape.CurveRenderer
            visible: canvas.dragging
            readonly property bool invalid: canvas.hoverProblem !== ""
            readonly property bool snapped: canvas.hoverPort.node !== undefined && !invalid
            // Over a list input's rows the wire ends at the insertion line.
            readonly property bool inserting: canvas.insertAt.node !== undefined
            readonly property point end: inserting ? Qt.point(canvas.insertAt.x, canvas.insertAt.y)
                                       : snapped ? Qt.point(canvas.hoverPort.x, canvas.hoverPort.y)
                                                 : canvas.toWorld(canvas.pointer.x, canvas.pointer.y)
            readonly property point start: Qt.point(canvas.linkDrag.x || 0, canvas.linkDrag.y || 0)
            // Always drawn from the output side to the input side.
            readonly property point a: canvas.linkDrag.output ? start : end
            readonly property point b: canvas.linkDrag.output ? end : start
            readonly property real dx: canvas.bend(a.x, b.x)
            ShapePath {
                strokeWidth: draggedLink.invalid ? 0 : 6
                strokeColor: draggedLink.invalid ? "transparent" : canvas.look.canvas
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                startX: draggedLink.a.x
                startY: draggedLink.a.y
                PathCubic {
                    x: draggedLink.b.x
                    y: draggedLink.b.y
                    control1X: draggedLink.a.x + draggedLink.dx
                    control1Y: draggedLink.a.y
                    control2X: draggedLink.b.x - draggedLink.dx
                    control2Y: draggedLink.b.y
                }
            }
            ShapePath {
                strokeWidth: 2.5
                strokeColor: draggedLink.invalid ? canvas.look.error : canvas.portColor(canvas.linkDrag.color || "any")
                strokeStyle: draggedLink.invalid ? ShapePath.DashLine : ShapePath.SolidLine
                dashPattern: [2.4, 2]
                fillColor: "transparent"
                capStyle: ShapePath.FlatCap
                startX: draggedLink.a.x
                startY: draggedLink.a.y
                PathCubic {
                    x: draggedLink.b.x
                    y: draggedLink.b.y
                    control1X: draggedLink.a.x + draggedLink.dx
                    control1Y: draggedLink.a.y
                    control2X: draggedLink.b.x - draggedLink.dx
                    control2Y: draggedLink.b.y
                }
            }
        }
    }

    // Where cards overlap, nothing of a lower card takes the pointer: over the nodes, this does for the canvas input wherever the
    // card on top has no control of its own, and on its resize corner. Asked at each event, so a card that moved is seen at once.
    MouseArea {
        anchors.fill: parent
        acceptedButtons: input.acceptedButtons
        cursorShape: input.cursorShape
        containmentMask: QtObject {
            function contains(point: point): bool { return canvas.covers(point.x, point.y) }
        }
        onPressed: mouse => input.press(mouse)
        onPositionChanged: mouse => input.move(mouse)
        onReleased: mouse => input.release(mouse)
        onCanceled: canvas.model.gesture.cancel()
        onDoubleClicked: mouse => input.doubleClick(mouse)
        onWheel: wheel => input.turn(wheel)
    }

    // Nothing a card shows has a wheel handler of its own, which a wheel would reach through whatever lies over it: the wheel
    // is given to it from here, above the cards.
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.NoButton
        onWheel: wheel => wheel.accepted = canvas.cardWheel(wheel)
    }

    // The hovered wire's cut handle at its midpoint: a click removes the link.
    Rectangle {
        id: cutHandle
        objectName: "cutHandle"
        readonly property real cx: world.x + (canvas.hoverLink.midX || 0) * world.scale
        readonly property real cy: world.y + (canvas.hoverLink.midY || 0) * world.scale
        // Not on a tag (a tagged link drawn as a stub): its wire is not drawn, the handle would sit in the tag's own click area, and a source's tag
        // stands for several links.
        // Nor under the pointer right after a click on a tag (tagPressedAt).
        readonly property bool underTagClick: canvas.tagPressedAt !== null
            && Math.hypot(cx - canvas.tagPressedAt.x, cy - canvas.tagPressedAt.y) <= width
        visible: canvas.hoverLink.row !== undefined && canvas.hoverLink.mark === undefined && !underTagClick && canvas.gesture === ""
                 && canvas.tier === 0
        x: cx - width / 2
        y: cy - height / 2
        width: 18
        height: 18
        radius: 9
        color: canvas.look.popup
        border.width: 1
        border.color: canvas.look.hairlineStrong
        Glyph {
            anchors.centerIn: parent
            name: "x"
            look: canvas.look
            color: canvas.look.text
            font.pixelSize: 12
        }
    }

    // The marquee, in canvas coordinates.
    Rectangle {
        visible: canvas.gesture === "marquee" && canvas.travelled
        x: Math.min(canvas.pressAt.x, canvas.pointer.x)
        y: Math.min(canvas.pressAt.y, canvas.pointer.y)
        width: Math.abs(canvas.pointer.x - canvas.pressAt.x)
        height: Math.abs(canvas.pointer.y - canvas.pressAt.y)
        color: Qt.alpha(canvas.look.accent, 0.1)
        border.width: 1
        border.color: canvas.look.accent
    }

    // Why the port under a dragged link cannot take it (12.6, docs/canvas-look.md 8.2).
    Item {
        id: reason
        objectName: "linkProblem"
        visible: canvas.gesture === "link" && canvas.hoverProblem !== ""
        x: Math.min(canvas.pointer.x + 14, canvas.width - width - 8)
        y: Math.min(canvas.pointer.y + 14, canvas.height - height - 8)
        width: Math.min(problemText.implicitWidth + 14 + 3.5 * canvas.look.unit + 2, 380)
        height: Math.max(problemText.implicitHeight, 14) + 2.5 * canvas.look.unit + 2
        Shadow {
            target: reasonBox
            level: 3
            look: canvas.look
        }
        Rectangle {
            id: reasonBox
            anchors.fill: parent
            radius: Math.min(canvas.look.popupCorner, 6)
            color: canvas.look.popup
            border.width: 1
            border.color: canvas.look.error
            Glyph {
                x: 1.75 * canvas.look.unit
                anchors.verticalCenter: parent.verticalCenter
                name: "circle-x"
                look: canvas.look
                color: canvas.look.error
            }
            Text {
                id: problemText
                x: 1.75 * canvas.look.unit + 14 + 1.5 * canvas.look.unit
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, 380 - x - 2.25 * canvas.look.unit)
                text: canvas.hoverProblem // the type names bold
                textFormat: Text.StyledText // lint:markup CanvasModel::problem escapes every name (styled)
                wrapMode: Text.Wrap
                color: canvas.look.text
                font.pixelSize: canvas.look.labelSize
            }
        }
    }

    // A wire let go on a node's body (#74, as ComfyUI): it connects to the one port there that
    // fits (the one free one, when an input has a link already), and when several free ones do a
    // short list asks which; the drag stays open until a pick, Esc or a click elsewhere.
    property var dropChoice: ({})
    Item {
        id: lens
        objectName: "lens"
        readonly property real pad: 2 * canvas.look.unit
        // Read again when a node changes (a resize).
        readonly property rect box: canvas.lensOpen && canvas.nodesTick >= 0 ? canvas.model.nodeRect(canvas.lensNode)
                                                                               : Qt.rect(0, 0, 0, 0)
        // Centred on the node where it sits on screen, inside the canvas.
        readonly property real cx: world.x + (box.x + box.width / 2) * world.scale
        readonly property real cy: world.y + (box.y + box.height / 2) * world.scale
        visible: canvas.lensOpen
        z: 9
        width: box.width * lensWorld.scale + 2 * pad
        height: box.height * lensWorld.scale + 2 * pad
        x: Math.max(8, Math.min(cx - width / 2, canvas.width - width - 8))
        y: Math.max(8, Math.min(cy - height / 2, canvas.height - height - 8))
        Shadow {
            target: lensBox
            level: 3
            look: canvas.look
        }
        Rectangle {
            id: lensBox
            anchors.fill: parent
            radius: Math.min(canvas.look.popupCorner, 12)
            color: canvas.look.canvas
            border.width: 1
            border.color: canvas.look.hairlineStrong
        }
        Item {
            anchors.fill: parent
            clip: true
            Item {
                id: lensWorld
                objectName: "lensWorld"
                transformOrigin: Item.TopLeft
                scale: 1 // readable: the node at zoom 1
                x: lens.pad - lens.box.x * scale
                y: lens.pad - lens.box.y * scale
                Repeater {
                    model: canvas.lensOpen ? canvas.model.lensNodes : null
                    delegate: CanvasNode {
                        lensCopy: true
                        canvasModel: canvas.model
                        canvasView: canvas
                        look: canvas.look
                        linkDrag: canvas.linkDrag
                        detailArea: Qt.rect(-1e7, -1e7, 2e7, 2e7)
                        tier: 0
                        hovered: canvas.hoveredNode === nodeId
                        pointed: canvas.hoveredNode === nodeId
                        hoverKey: canvas.hoverPort.node === nodeId
                                  ? (canvas.hoverPort.output ? "o:" : "i:") + canvas.hoverPort.port : ""
                        activeCorner: ""
                    }
                }
            }
        }
    }
    function dropOnNode(node, px, py) {
        const targets = model.dropTargets(node)
        const free = targets.filter(t => t.free)
        if (targets.length === 0) {
            model.endLinkDrag()
            return
        }
        if (targets.length === 1 || free.length === 1) {
            const t = free.length === 1 ? free[0] : targets[0]
            model.endLinkDrag(node, t.port, t.output)
            return
        }
        dropChoice = {node: node, targets: targets, x: px, y: py}
    }
    // The drag ended another way (an edit, an undo): the list goes with it.
    Connections {
        target: canvas.model
        function onLinkDragChanged() {
            if (canvas.dropChoice.node !== undefined && canvas.model.linkDrag.node === undefined)
                canvas.dropChoice = ({})
        }
    }
    function chooseDrop(target) {
        const node = dropChoice.node
        dropChoice = ({})
        if (target)
            model.endLinkDrag(node, target.port, target.output)
        else
            model.endLinkDrag()
    }
    Item {
        id: dropMenu
        objectName: "dropChooser"
        visible: canvas.dropChoice.node !== undefined
        z: 10
        x: Math.max(8, Math.min((canvas.dropChoice.x || 0) + 8, canvas.width - width - 8))
        y: Math.max(8, Math.min((canvas.dropChoice.y || 0) + 8, canvas.height - height - 8))
        width: 52 * canvas.look.unit
        height: dropColumn.implicitHeight + 2 * canvas.look.unit
        Shadow {
            target: dropBox
            level: 3
            look: canvas.look
        }
        Rectangle {
            id: dropBox
            anchors.fill: parent
            radius: Math.min(canvas.look.popupCorner, 8)
            color: canvas.look.popup
            border.width: 1
            border.color: canvas.look.hairlineStrong
            Column {
                id: dropColumn
                x: canvas.look.unit
                y: canvas.look.unit
                width: parent.width - 2 * canvas.look.unit
                Repeater {
                    model: canvas.dropChoice.targets || []
                    delegate: Rectangle {
                        id: dropRow
                        required property var modelData
                        objectName: "dropTarget-" + modelData.port
                        width: dropColumn.width
                        height: 7 * canvas.look.unit
                        radius: canvas.look.smallCorner
                        color: dropArea.containsMouse ? canvas.look.menuRow : "transparent"
                        Text {
                            textFormat: Text.PlainText
                            x: 2 * canvas.look.unit
                            anchors.verticalCenter: parent.verticalCenter
                            width: parent.width - 4 * canvas.look.unit
                            elide: Text.ElideRight
                            text: dropRow.modelData.free ? dropRow.modelData.label
                                                         : qsTr("%1 (replaces its link)").arg(dropRow.modelData.label)
                            color: canvas.look.text
                            font.pixelSize: canvas.look.labelSize
                        }
                        MouseArea {
                            id: dropArea
                            anchors.fill: parent
                            hoverEnabled: true
                            onClicked: canvas.chooseDrop(dropRow.modelData)
                        }
                    }
                }
            }
        }
    }

    // The selection toolbar (#74, as ComfyUI's selection toolbox): over the selection, its common
    // commands, Enter on a group and Open Image on a node with one, and "…" for the node's menu.
    // Each button is a command, shown and enabled as the menus say. Made only while shown.
    property int nodesTick: 0 // the nodes' changes (a move, a bypass, a new image): read again
    Connections {
        target: canvas.model.nodes
        function onDataChanged() { canvas.nodesTick++ }
        function onRowsInserted() { canvas.nodesTick++ }
        function onRowsRemoved() { canvas.nodesTick++ }
        function onModelReset() { canvas.nodesTick++ }
    }
    // A new selection changes which commands apply once the registry has heard of it too.
    Connections {
        target: canvas.model
        function onSelectionChanged() { Qt.callLater(() => canvas.nodesTick++) }
    }
    Loader {
        active: canvas.selectionToolbarShown && canvas.model.selection.length > 0 && canvas.gesture === "" && canvas.renamingNode === ""
                && canvas.renamingFrame === ""
                && canvas.dropChoice.node === undefined && !canvas.lensOpen
        z: 8
        sourceComponent: Item {
            id: toolbar
            objectName: "selectionToolbar"
            readonly property var selection: canvas.model.selection
            readonly property var target: selection.length === 1 ? {node: selection[0]} : ({})
            // The selection's box on screen, read again when a node changes (nodesTick).
            readonly property rect box: canvas.nodesTick >= 0 ? boxOf(selection) : Qt.rect(0, 0, 0, 0)
            function boxOf(ids) {
                let left = Infinity, top = Infinity, right = -Infinity, bottom = -Infinity
                for (const id of ids) {
                    const r = canvas.model.nodeRect(id)
                    if (r.width <= 0)
                        continue
                    left = Math.min(left, r.x)
                    top = Math.min(top, r.y)
                    right = Math.max(right, r.x + r.width)
                    bottom = Math.max(bottom, r.y + r.height)
                }
                if (left === Infinity)
                    return Qt.rect(0, 0, 0, 0)
                return Qt.rect(world.x + left * world.scale, world.y + top * world.scale,
                               (right - left) * world.scale, (bottom - top) * world.scale)
            }
            visible: box.width > 0
            width: buttons.implicitWidth + 2 * canvas.look.unit
            height: 9 * canvas.look.unit
            x: Math.max(8, Math.min(box.x + box.width / 2 - width / 2, canvas.width - width - 8))
            // Above the selection; below it when there is no room above.
            y: box.y - height - 2 * canvas.look.unit >= 8 ? box.y - height - 2 * canvas.look.unit
                                                           : Math.min(box.y + box.height + 2 * canvas.look.unit,
                                                                      canvas.height - height - 8)
            // No shadow: it would fall on the selection just under it, its ring included.
            Rectangle {
                id: toolbarBox
                anchors.fill: parent
                radius: Math.min(canvas.look.popupCorner, 10)
                color: canvas.look.popup
                border.width: 1
                border.color: canvas.look.hairline
            }
            Row {
                id: buttons
                anchors.centerIn: parent
                spacing: canvas.look.unit / 2
                Repeater {
                    // Always there: Bypass, Frame, Delete (off when they cannot act), the colors and
                    // the menu; the rest only where they apply.
                    model: [{command: "run.to-here", glyph: "arrow-right-to-line"},
                            {command: "run.from-here", glyph: "arrow-right-from-line"},
                            {command: "node.bypass", glyph: "corner-down-right"},
                            {command: "colors", glyph: "palette"}, {command: "frame.make", glyph: "frame"},
                            {command: "group.enter", glyph: "log-in"}, {command: "node.open-image", glyph: "image"},
                            {command: "edit.delete", glyph: "trash-2"}, {command: "more", glyph: "ellipsis"}]
                    delegate: Rectangle {
                        id: button
                        required property var modelData
                        readonly property bool menu: modelData.command === "colors" || modelData.command === "more"
                        // Read again when a node or the selection changes (nodesTick).
                        readonly property var entry: canvas.nodesTick < 0 ? ({})
                            : menu ? ({available: true, enabled: true, label: ""})
                            : App.commands.entry(modelData.command, toolbar.target)
                        readonly property bool always: menu || ["node.bypass", "frame.make", "edit.delete"]
                                                                 .indexOf(modelData.command) >= 0
                        objectName: "toolbar-" + modelData.command
                        visible: entry.available === true && (always || entry.enabled === true)
                        width: 7 * canvas.look.unit
                        height: 7 * canvas.look.unit
                        radius: canvas.look.smallCorner
                        color: buttonArea.containsMouse && entry.enabled ? canvas.look.menuRow : "transparent"
                        opacity: entry.enabled ? 1 : 0.4
                        Accessible.role: Accessible.Button
                        Accessible.name: entry.label || modelData.command
                        Glyph {
                            anchors.centerIn: parent
                            look: canvas.look
                            name: button.modelData.glyph
                            color: buttonArea.containsMouse && button.entry.enabled ? canvas.look.text
                                                                                    : canvas.look.label
                        }
                        MouseArea {
                            id: buttonArea
                            anchors.fill: parent
                            hoverEnabled: true
                            enabled: button.entry.enabled === true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                const at = button.mapToItem(canvas, 0, button.height + canvas.look.unit)
                                if (button.modelData.command === "more")
                                    canvas.menuRequested("node", at.x, at.y)
                                else if (button.modelData.command === "colors")
                                    canvas.menuRequested("colors", at.x, at.y)
                                else
                                    App.commands.triggerOn(button.modelData.command, toolbar.target)
                            }
                        }
                    }
                }
            }
        }
    }

    // --- control panels (4.5.2) ---

    // The panel taken last (drawn in front), and the title edited in place: `renamingSection` -1 is the panel's own.
    property string frontPanel: ""
    readonly property var panelList: model.panels
    // Bumps, once per event loop pass, when a node's data changes: the items read their node's value again.
    property int panelValues: 0
    function readPanelValues() { ++panelValues }
    function placePanels() {
        const ids = panelList.map(entry => entry.id)
        for (let i = panelPlaces.count - 1; i >= 0; --i)
            if (ids.indexOf(panelPlaces.get(i).key) < 0)
                panelPlaces.remove(i)
        for (let i = 0; i < ids.length; ++i)
            if (i >= panelPlaces.count || panelPlaces.get(i).key !== ids[i])
                panelPlaces.insert(i, {key: ids[i]})
        while (panelPlaces.count > ids.length)
            panelPlaces.remove(panelPlaces.count - 1)
    }
    onPanelListChanged: placePanels()
    property string renamingPanel: ""
    property int renamingSection: -1
    function panelItem(id) {
        for (let i = 0; i < panelObjects.count; ++i) {
            const panel = panelObjects.objectAt(i) as ControlPanel
            if (panel && panel.panelId === id)
                return panel
        }
        return null
    }
    // The control panel drawn on top at a canvas point, or null: the canvas's own hit tests do not look under it.
    function panelAt(px, py) {
        let found = null
        for (let i = 0; i < panelObjects.count; ++i) {
            const panel = panelObjects.objectAt(i) as ControlPanel
            if (panel && panel.contains(panel.mapFromItem(canvas, px, py)) && (!found || panel.z >= found.z))
                found = panel
        }
        return found
    }
    // A panel the keys go to is shown whole (as near as it fits) and at a zoom its controls are drawn at.
    function showPanel(panel) {
        if (tier !== 0)
            zoomAt(width / 2, height / 2, 1 / world.scale)
        const at = panel.mapToItem(canvas, 0, 0), w = panel.width * world.scale, h = panel.height * world.scale
        const margin = 6 * look.unit
        const shift = (from, size, room) => from < margin || size > room - 2 * margin ? margin - from
                                          : from + size > room - margin ? room - margin - from - size : 0
        const dx = shift(at.x, w, width), dy = shift(at.y, h, height)
        if (dx !== 0 || dy !== 0)
            panBy(dx, dy)
    }
    // F6 and Shift+F6: the keys to the next or the previous panel.
    function stepPanel(step) {
        const count = panelObjects.count
        if (count === 0)
            return
        let at = -1
        for (let i = 0; i < count; ++i)
            if ((panelObjects.objectAt(i) as ControlPanel).holdsFocus())
                at = i
        const next = panelObjects.objectAt(at < 0 ? (step > 0 ? 0 : count - 1) : (at + step + count) % count) as ControlPanel
        frontPanel = next.panelId
        showPanel(next)
        next.focusFirst()
    }
    function focusPanelStop(id, at) {
        const panel = panelItem(id)
        if (panel)
            panel.focusStop(at)
    }
    // Add control panel: at the menu's point, else under the pointer when it is over the canvas, else in the middle of the view.
    function addPanelAt(target) {
        const at = target.x !== undefined ? Qt.point(target.x, target.y) : pointerWorld()
        frontPanel = model.addPanel(at.x, at.y)
    }
    Connections {
        target: canvas.model
        function onPanelAddRequested(target) { canvas.addPanelAt(target) }
        function onPanelStepRequested(step) { canvas.stepPanel(step) }
        function onPanelRenameRequested(panel, section) {
            canvas.renamingSection = section
            canvas.renamingPanel = panel
        }
    }

    // The node or Frame whose title is edited in place (#74), or "".
    property string renamingNode: ""
    property string renamingFrame: ""
    Connections {
        target: canvas.model
        function onNodeRenameRequested(node) { canvas.renamingNode = node }
        // Alt+T from an inline text field is for that field, not for the selected node.
        function onTextEditRequested(node) {
            const field = canvas.focusedTextField()
            if (field)
                canvas.openText(field.nodeId, field.name)
            else if (node !== "")
                canvas.openText(node, "")
        }
        function onSkillViewRequested(node) { canvas.openSkill(node, canvas.model.widgets.skillInput(node)) }
        function onFrameRenameRequested(frame) { canvas.renamingFrame = frame }
        function onNoteEditRequested(note) { canvas.openNoteText(note) }
        function onNoteAddRequested(target) { canvas.addNoteAt(target) }
    }
    // Where nodes run (#405): the menu of the targets that can run the nodes it is opened for (the header mark's press, or the node.run-on command from
    // the node menu or the Node menu), one choice pinning every node the target can run in one undo step.
    function openRunOn(ids, anchor) {
        if (!App.runOn || ids.length === 0)
            return
        App.runOn.refresh()
        runOnMenu.forNodes = ids
        runOnMenu.entries = App.runOn.nodeEntries(ids)
        const at = anchor.mapToItem(Overlay.overlay, 0, anchor.height)
        runOnMenu.wantX = at.x
        runOnMenu.wantY = at.y
        runOnMenu.anchorHeight = anchor.height
        runOnMenu.anchorWidth = anchor.width
        runOnMenu.open()
    }
    // The services are asked when the menu opens: the rows are made again as their answers arrive, so one that answers late is there.
    Connections {
        target: App.runOn
        function onChanged() {
            if (runOnMenu.visible && App.runOn)
                runOnMenu.entries = App.runOn.nodeEntries(runOnMenu.forNodes)
        }
    }
    WidgetMenu {
        id: runOnMenu
        objectName: "runOnNodeMenu"
        look: canvas.look
        parent: Overlay.overlay
        property var forNodes: []
        onPicked: v => {
            if (typeof v === "string" && v.startsWith("default:"))
                App.runOn.makeDefault(forNodes, v.substring(8)) // "Make X the workflow default"
            else
                App.runOn.pinNodes(forNodes, v)
            canvas.forceActiveFocus()
        }
    }
    Connections {
        target: canvas.model
        function onRunOnAsked(ids) {
            const rect = canvas.model.nodeRect(ids[0])
            const at = world.mapToItem(canvas, rect.x, rect.y + rect.height)
            canvas.openRunOn(ids, anchorProbe.at(at.x, at.y))
        }
    }
    // Jumping along a link (#838): the keys act on the port under the pointer, or on the pointed list row, as the model reads them.
    Binding {
        target: canvas.model.jumps
        property: "hovered"
        value: canvas.hoverPort.node !== undefined ? canvas.hoverPort
               : canvas.hoverItem.node !== undefined ? ({node: canvas.hoverItem.node, port: canvas.hoverItem.port, output: false, item: canvas.hoverItem.item})
               : canvas.hoverLink.stub !== undefined ? canvas.hoverLink.stub // a tag's stub is at a port: J goes along its link (8.4)
               : ({})
    }
    // Several places to go from a port ("Go to target" on an output with several links): a list of the node and the input, which
    // says where each runs when they do not all run in one place (Places per node).
    WidgetMenu {
        id: jumpMenu
        objectName: "jumpMenu"
        look: canvas.look
        parent: Overlay.overlay
        onPicked: v => {
            canvas.model.jumps.goTo(v)
            canvas.forceActiveFocus()
        }
        onClosed: canvas.forceActiveFocus()
    }
    function openJumpChoice(destinations, node, pin) {
        const pins = new Set([pin])
        for (const d of destinations)
            pins.add(d.pin)
        const places = pins.size > 1 && App.runOn !== null
        jumpMenu.entries = destinations.map(d => ({
            text: d.text,
            value: d,
            detail: [d.detail, places ? App.runOn.targetText(d.pin) : ""].filter(s => s !== "").join(" \u00b7 ")
        }))
        const rect = canvas.model.nodeRect(node)
        const at = world.mapToItem(canvas, rect.x, rect.y + rect.height)
        const anchor = anchorProbe.at(at.x, at.y)
        const on = anchor.mapToItem(Overlay.overlay, 0, anchor.height)
        jumpMenu.wantX = on.x
        jumpMenu.wantY = on.y
        jumpMenu.anchorHeight = anchor.height
        jumpMenu.anchorWidth = 0
        jumpMenu.open()
    }
    Connections {
        target: canvas.model.jumps
        function onChoiceAsked(destinations, node, pin) { canvas.openJumpChoice(destinations, node, pin) }
    }
    // A point as an item, for a menu opened from a key (it is placed under the node's card).
    Item {
        id: anchorProbe
        width: 1
        height: 1
        function at(x, y) {
            anchorProbe.x = x
            anchorProbe.y = y
            return anchorProbe
        }
    }
    // A node's warnings (docs/canvas-look.md 9, #72): one card for the canvas, shown while a
    // node's warning count is hovered, kept up by a click until a click elsewhere, Esc or a change
    // of level. Its text can be selected and copied.
    property string warningsNode: ""
    property bool warningsPinned: false
    function showWarnings(nodeId, warnings, badge, pin) {
        if (warningsPinned && !pin)
            return // a card kept up by a click stays as it is while other badges are hovered
        warningsPinned = pin
        warningsNode = nodeId
        warningsTip.text = warnings.join("\n")
        // A model that is not on disk but whose same weights are (#605): the hover card says so, the card kept up offers "Use my file", one
        // press, one undo step.
        warningsTip.offers = model.widgets.onDiskOffers(nodeId)
        const at = badge.mapToItem(canvas, badge.width, badge.height)
        warningsTip.x = Math.max(8, Math.min(at.x - warningsTip.width, canvas.width - warningsTip.width - 8))
        warningsTip.y = Math.min(at.y + canvas.look.unit, canvas.height - warningsTip.height - 8)
    }
    function hideWarnings() {
        if (!warningsPinned)
            warningsNode = ""
    }
    function closeWarnings() {
        const hadFocus = warningsTip.focusInside
        warningsPinned = false
        warningsNode = ""
        warningsWaiting = ""
        if (hadFocus)
            canvas.forceActiveFocus() // Escape gives the focus back to the canvas
    }
    // The input whose file is being read for the card kept up (the card stays until it is set), else "".
    property string warningsWaiting: ""
    // A card pinned from the keyboard puts the focus on its first button; Tab moves between the offers.
    function focusWarnings() {
        Qt.callLater(function () {
            const item = warningsTip.offerItem
            if (item && warningsPinned && item.firstButton)
                item.firstButton.forceActiveFocus()
        })
    }
    Connections {
        target: canvas.model.widgets
        function onHashingChanged() {
            if (canvas.warningsWaiting === "" || canvas.model.widgets.hashState(canvas.warningsNode, canvas.warningsWaiting).name !== undefined)
                return
            canvas.closeWarnings() // the file was read (or could not be): the input says which
        }
    }
    Connections {
        target: canvas.model
        function onScopeChanged() { canvas.closeWarnings() }
    }

    Item {
        id: warningsTip
        objectName: "warningsTip"
        property alias text: warningsText.text
        visible: canvas.warningsNode !== ""
        z: 10
        property var offers: []
        readonly property Item offerItem: offersLoader.item as Item
        // The focus is on one of the card's buttons (the card itself is a plain Item, so the window's focus item is walked up).
        readonly property bool focusInside: {
            let at = Window.activeFocusItem
            while (at && at !== warningsTip)
                at = at.parent
            return at === warningsTip
        }
        width: Math.max(Math.min(warningsText.implicitWidth, 360), offerItem ? offerItem.implicitWidth : 0) + 3.5 * canvas.look.unit + 14 + 2
        height: warningsText.height + (offerItem ? offerItem.height + canvas.look.unit : 0) + 2.5 * canvas.look.unit + 2
        PopupCard {
            id: warningsBox
            anchors.fill: parent
            look: canvas.look
            Glyph {
                x: 1.75 * canvas.look.unit
                y: 1.25 * canvas.look.unit + 1
                name: "triangle-alert"
                look: canvas.look
                color: canvas.look.label
            }
            TextEdit {
                id: warningsText
                x: 1.75 * canvas.look.unit + 14 + 1.5 * canvas.look.unit
                y: 1.25 * canvas.look.unit + 1
                width: Math.min(implicitWidth, 360)
                readOnly: true
                selectByMouse: true
                wrapMode: TextEdit.Wrap
                textFormat: TextEdit.PlainText
                color: canvas.look.text
                selectionColor: canvas.look.accent
                selectedTextColor: canvas.look.accentForeground
                font.pixelSize: canvas.look.labelSize
            }
            // The files of the same model that are here: what the missing one can be swapped for (#605). Made only when there are some.
            // Hovered, a line says so; kept up, "Use my file" is a button, with the file and its tier beside it.
            Loader {
                id: offersLoader
                active: warningsTip.offers.length > 0
                x: warningsText.x
                y: warningsText.y + warningsText.height + canvas.look.unit
                sourceComponent: Column {
                    id: offersColumn
                    objectName: "warningsOffers"
                    spacing: canvas.look.unit
                    readonly property Item firstButton: offersRepeater.count > 0 ? offersRepeater.itemAt(0)?.button ?? null : null
                    Repeater {
                        id: offersRepeater
                        model: warningsTip.offers
                        delegate: Row {
                            id: offer
                            required property var modelData
                            readonly property Item button: useButton
                            readonly property bool reading: canvas.warningsWaiting === offer.modelData.input
                            spacing: canvas.look.unit
                            ThemedButton {
                                id: useButton
                                objectName: "useOnDisk-" + offer.modelData.input
                                visible: canvas.warningsPinned
                                enabled: !offer.reading
                                text: offer.reading ? qsTr("Reading your file…") + (canvas.model.widgets.hashRevision >= 0 ? canvas.readingPercent(offer.modelData.input) : "") : qsTr("Use my file")
                                Accessible.name: qsTr("Use my file: %1 (%2)").arg(offer.modelData.file).arg(offer.modelData.same)
                                Keys.onReturnPressed: event => KitKeys.press(event, () => useButton.clicked())
                                Keys.onEnterPressed: event => KitKeys.press(event, () => useButton.clicked())
                                onClicked: {
                                    const failed = canvas.model.widgets.setDiskModel(canvas.warningsNode, offer.modelData.input, offer.modelData.path)
                                    if (failed === "" && canvas.model.widgets.hashState(canvas.warningsNode, offer.modelData.input).name !== undefined)
                                        canvas.warningsWaiting = offer.modelData.input // the file is read first: the card stays and says so
                                    else
                                        canvas.closeWarnings()
                                }
                            }
                            Text {
                                textFormat: Text.PlainText
                                anchors.verticalCenter: parent.verticalCenter
                                // Kept up: the file and its tier beside the button, cut in the middle when long. Hovered: the whole sentence,
                                // wrapped, because its end says how to keep the card up.
                                width: canvas.warningsPinned ? Math.min(implicitWidth, 300) : Math.min(implicitWidth, 340)
                                text: canvas.warningsPinned ? qsTr("%1 (%2)").arg(offer.modelData.file).arg(offer.modelData.same)
                                                            : qsTr("Use my file: %1 (%2). Click the warning to keep this card up.").arg(offer.modelData.file).arg(offer.modelData.same)
                                wrapMode: canvas.warningsPinned ? Text.NoWrap : Text.Wrap
                                elide: canvas.warningsPinned ? Text.ElideMiddle : Text.ElideNone
                                color: canvas.look.text
                                font.pixelSize: canvas.look.labelSize
                            }
                        }
                    }
                }
            }
        }
    }
    // " 42%" while the file of the input is read, else "".
    function readingPercent(input) {
        const state = model.widgets.hashState(warningsNode, input)
        return state.progress !== undefined && state.progress > 0 ? " " + Math.round(state.progress * 100) + "%" : ""
    }

    // A node's error chip was clicked (4.7): the run pill lists the errors, and the node comes
    // to the middle of the view, selected, as a click on its row there does.
    function showNodeError(nodeId) {
        if (!canvas.windowRuns)
            return
        const pill = runPill.item as RunPill
        if (pill)
            pill.listOpen = true
        canvas.windowRuns.showError(nodeId)
    }

    // Inside a group (5.2, docs/canvas-look.md 10): where the canvas is, outside in, a pill as the
    // zoom and run ones are; a click on a level goes back to it.
    Item {
        objectName: "breadcrumb"
        visible: canvas.breadcrumbShown && canvas.model.inGroup
        x: Math.max(4 * canvas.look.unit, canvas.leadingClear + 2 * canvas.look.unit)
        y: 4 * canvas.look.unit
        width: crumbBox.width
        height: crumbBox.height
        Shadow {
            target: crumbBox
            level: 2
            look: canvas.look
        }
        Rectangle {
            id: crumbBox
            width: crumbs.implicitWidth + 6 * canvas.look.unit
            height: 7 * canvas.look.unit
            radius: Math.min(canvas.look.popupCorner, 14)
            color: canvas.look.popup
            border.width: 1
            border.color: canvas.look.hairline
        }
        Row {
            id: crumbs
            x: 3 * canvas.look.unit
            anchors.verticalCenter: crumbBox.verticalCenter
            spacing: canvas.look.unit
            Repeater {
                model: [{id: "", title: qsTr("Workflow")}].concat(canvas.model.breadcrumb)
                delegate: Row {
                    id: crumb
                    required property var modelData
                    required property int index
                    readonly property bool last: index === canvas.model.breadcrumb.length
                    spacing: canvas.look.unit
                    Text {
                        textFormat: Text.PlainText
                        visible: crumb.index > 0
                        anchors.verticalCenter: parent.verticalCenter
                        text: "\u203a"
                        color: canvas.look.label
                        font.pixelSize: canvas.look.labelSize
                    }
                    Glyph {
                        visible: crumb.index > 0
                        anchors.verticalCenter: parent.verticalCenter
                        look: canvas.look
                        name: "layers"
                        color: crumb.last ? canvas.look.text : canvas.look.label
                        font.pixelSize: 12
                    }
                    Text {
                        objectName: "crumb" + crumb.index
                        anchors.verticalCenter: parent.verticalCenter
                        text: crumb.modelData.title
                        textFormat: Text.PlainText
                        color: crumb.last ? canvas.look.text : canvas.look.label
                        font.pixelSize: canvas.look.labelSize
                        font.weight: crumb.last ? Font.DemiBold : Font.Normal
                        font.underline: !crumb.last && crumbArea.containsMouse
                        MouseArea {
                            id: crumbArea
                            anchors.fill: parent
                            enabled: !crumb.last
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: canvas.model.groups.leaveTo(crumb.index)
                        }
                    }
                }
            }
        }
    }

    // The run, top right (11). Beside the floating run toolbar when that is at the same height, never under it: the room between them caps
    // its width, and with too little room for its line (a narrow canvas, the bar dragged right, a long line) it sits under the bar instead.
    Loader {
        id: runPill
        objectName: "runPill"
        readonly property real u: canvas.look.unit
        readonly property Item bar: canvas.floatingBar
        readonly property bool besideBar: bar !== null && bar.visible && bar.y < 11 * u && bar.y + bar.height > 4 * u
        readonly property real room: besideBar ? canvas.width - 4 * u - (bar.x + bar.width + 2 * u) : canvas.width - 8 * u
        // Under the bar also when its whole line does not fit beside it (a long download line at 1280 px): cut there, it could not be read.
        // Judged by the widest line of this run, so the pill does not jump between the two places as its line changes.
        readonly property bool underBar: besideBar && (room < 40 * u || widest > room)
        readonly property real lineWidth: item !== null ? item.naturalWidth : 0
        property real widest: 0
        readonly property bool runBusy: canvas.windowRuns !== null && canvas.windowRuns.busy
        onLineWidthChanged: widest = Math.max(widest, lineWidth)
        onRunBusyChanged: if (runBusy) widest = lineWidth // a new run starts from its own line
        active: canvas.runPillShown && canvas.windowRuns !== null
        x: canvas.width - width - 4 * u
        y: underBar ? bar.y + bar.height + u : 4 * u
        sourceComponent: RunPill {
            look: canvas.look
            runs: canvas.windowRuns
            maxWidth: runPill.underBar ? canvas.width - 8 * runPill.u : runPill.room
        }
    }

    // The zoom, bottom left (11).
    Item {
        objectName: "zoomPill"
        visible: canvas.zoomPillShown
        x: 4 * canvas.look.unit
        y: canvas.height - height - 4 * canvas.look.unit
        width: zoomText.implicitWidth + 6 * canvas.look.unit
        height: 7 * canvas.look.unit
        Shadow {
            target: zoomBox
            level: 2
            look: canvas.look
        }
        Rectangle {
            id: zoomBox
            anchors.fill: parent
            radius: Math.min(canvas.look.popupCorner, 14)
            color: canvas.look.popup
            border.width: 1
            border.color: canvas.look.hairline
            Text {
                textFormat: Text.PlainText
                id: zoomText
                anchors.centerIn: parent
                text: Math.round(world.scale * 100) + "%"
                color: canvas.look.label
                font.pixelSize: canvas.look.textSize
                font.features: { "tnum": 1 }
            }
        }
    }
    // Click-to-expose while the app builder is picking (#393): over everything, taking only the left button. Made only
    // while picking, so the canvas keeps its items the rest of the time (the default-window item count, spec 12.1).
    Component {
        id: appPickLayerComponent
        AppPickLayer {
            objectName: "appPickLayer"
            anchors.fill: parent
            look: canvas.look
            model: canvas.model
            panX: world.x
            panY: world.y
            zoom: world.scale
        }
    }
    property Item appPickLayer: null
    Connections {
        target: canvas.model ? canvas.model.appBuilder : null
        function onStateChanged() {
            const picking = canvas.model.appBuilder.picking
            if (picking && !canvas.appPickLayer)
                canvas.appPickLayer = appPickLayerComponent.createObject(canvas) as Item
            else if (!picking && canvas.appPickLayer) {
                canvas.appPickLayer.destroy()
                canvas.appPickLayer = null
            }
        }
    }

}
