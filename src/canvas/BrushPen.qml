pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import Fugue

// The pointer of a painted mask (#172, #230): the brush's ring and the press, drag and release that paint, erase, draw a
// lasso or a rectangle, size the brush (Alt+drag), pan (the middle button, or a left drag with Space held) and zoom (the
// wheel). One piece of code for every surface that paints a mask: the Mask editor and the paint window (MaskEditor.qml)
// and the Canvas view's mask brush (CanvasView.qml), so a stroke is the same gesture everywhere. It knows nothing of
// what it paints: `target` is a MaskLayer or a PaintLayer (beginStroke, strokeTo, endStroke, fillPolygon, fillRect), and
// `viewer` the CompareView under it (pointAt, zoomAt, setView, imageScale).
//
// Input: look, viewer, target, imageSize (the picture's pixels, which the points are in), tool ("brush", "eraser", "selbrush",
// "lasso", "region" for a rectangle), brushSize (picture pixels), brushHardness (0 to 1), spaceHeld, `flipErase` (the eraser paints and the
// brush erases: a layer mask, whose painted part is the hidden part), `prefix` (the objectNames: <prefix>Pointer,
// <prefix>BrushRing, <prefix>RectPreview). Output: `resize(size, hardness)` during an Alt+drag, `painted()` after each
// stroke or shape (a caller that batches strokes into one revision starts its idle there), `pressedAt()` on a press.
Item {
    id: pen
    required property CanvasLook look
    required property var viewer
    property var target: null
    property size imageSize: Qt.size(0, 0)
    property string tool: "brush"
    property real brushSize: 64
    property real brushHardness: 0.8
    property bool spaceHeld: false
    property bool flipErase: false
    property string prefix: "mask"
    // The lasso makes a SELECTION of the target (a MaskLayer, selectPolygon): it replaces it, Shift adds, Alt subtracts
    // (Photoshop's), Shift+Alt intersects. Off, the lasso paints or erases the target as the Mask editor's does.
    property bool selects: false
    // The wheel zooms and the middle button pans the viewer under the pen. Off where the viewer holds still (a 3D view's face): both go
    // on to whatever is behind, the canvas, so zooming and panning it over the face keep working while painting.
    property bool zooms: true
    // The surface's tools: how a lasso that selects joins its result (MaskTools.modeFor: the keys, else the row of modes, #238).
    property MaskTools tools: null
    // The Selection Brush (#380): Alt at the press subtracts instead of sizing the brush ([ and ] size it), and the tool is "selbrush".
    property bool altSubtracts: false
    // What a lasso or rectangle drag fills while it is on (the selection's red in the Canvas view).
    property color liveTint: Qt.alpha(look.accent, 0.2)
    signal resize(real size, real hardness)
    signal painted
    signal pressedAt

    readonly property bool erasing: tool === "eraser"
    readonly property bool brushing: tool === "brush" || tool === "eraser" || tool === "selbrush"
    readonly property alias area: mouse
    readonly property alias action: mouse.action
    // A lasso or rectangle drag is on (Escape drops it: the surface asks `cancel()`).
    readonly property bool shaping: mouse.action === "lasso" || mouse.action === "rect"
    function cancel() { mouse.cancelDrag() }

    // The lasso's outline and the rectangle, in view coordinates, while a drag is on.
    Shape {
        anchors.fill: parent
        visible: mouse.action === "lasso" && mouse.screenPath.length > 1
        ShapePath {
            strokeColor: Qt.rgba(0, 0, 0, 0.7)
            strokeWidth: 3
            fillColor: "transparent"
            PathPolyline { path: mouse.screenPath }
        }
        ShapePath {
            strokeColor: "white"
            strokeWidth: 1
            fillColor: pen.liveTint
            PathPolyline { path: mouse.screenPath }
        }
    }
    Rectangle {
        objectName: pen.prefix + "RectPreview"
        visible: mouse.action === "rect"
        x: Math.min(mouse.pressAt.x, mouse.at.x)
        y: Math.min(mouse.pressAt.y, mouse.at.y)
        width: Math.abs(mouse.at.x - mouse.pressAt.x)
        height: Math.abs(mouse.at.y - mouse.pressAt.y)
        color: pen.liveTint
        border.width: 1
        border.color: "white"
    }

    // The brush: its circle, and the hardness as an inner ring. Drawn dark under white so it reads on any picture.
    Item {
        id: ring
        objectName: pen.prefix + "BrushRing"
        readonly property bool shown: mouse.over && !pen.spaceHeld && pen.brushing && mouse.action !== "pan"
        // Sized only while shown. A hidden Rectangle still gets its paint node, and the software renderer draws a rounded one
        // through a corner pixmap of (2 x radius) squared: over an empty view (imageScale in the hundreds) the hidden rings were
        // 19000 px across, 4 GB of pixmaps and 1.7 s in the frame after a Canvas area opened (2026-11-29, #796).
        readonly property real diameter: shown ? Math.max(2, pen.brushSize * pen.viewer.imageScale) : 2
        readonly property point center: mouse.action === "resize" ? mouse.pressAt : mouse.at
        visible: shown
        x: center.x
        y: center.y
        component Circle: Rectangle {
            required property real across
            property color edge: "white"
            property real thickness: 1
            x: -across / 2
            y: -across / 2
            width: across
            height: across
            radius: across / 2
            color: "transparent"
            border.width: thickness
            border.color: edge
        }
        Circle { across: ring.diameter + 2; edge: Qt.rgba(0, 0, 0, 0.6); thickness: 1 }
        Circle { across: ring.diameter; edge: pen.erasing ? "#ff9f9a" : "white" }
        Circle {
            visible: pen.brushHardness < 0.97 && ring.diameter * pen.brushHardness > 6
            across: ring.diameter * pen.brushHardness
            edge: Qt.rgba(1, 1, 1, 0.55)
        }
        Rectangle { x: -1; y: -1; width: 3; height: 3; radius: 1.5; color: "white" }
    }

    MouseArea {
        id: mouse
        objectName: pen.prefix + "Pointer"
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: pen.zooms ? Qt.LeftButton | Qt.MiddleButton : Qt.LeftButton // the middle button pans
        preventStealing: true
        cursorShape: pen.spaceHeld ? (pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor)
                     : pen.brushing ? Qt.BlankCursor : Qt.CrossCursor

        property bool over: containsMouse
        property point at: Qt.point(0, 0)        // the pointer, in view coordinates
        property point pressAt: Qt.point(0, 0)   // where the press was
        property point last: Qt.point(0, 0)
        property string action: ""               // stroke, lasso, rect, pan, resize ("" when no drag)
        property var path: []                    // the lasso's points, in picture pixels
        property var screenPath: []              // the same, in view coordinates
        property real startSize: 64
        property real startHardness: 0.8
        property int pressModifiers: 0
        function cancelDrag() {
            action = ""
            path = []
            screenPath = []
        }

        // A tablet's pressure scales the brush; a mouse is full.
        PointHandler {
            id: stylus
            acceptedDevices: PointerDevice.Stylus
        }
        readonly property real pressure: stylus.active ? Math.max(0.05, stylus.point.pressure) : 1

        // View coordinates to picture pixels.
        function pixelAt(x, y) {
            const f = pen.viewer.pointAt(x, y)
            return Qt.point(f.x * pen.imageSize.width, f.y * pen.imageSize.height)
        }
        // What a paint or erase does to the target: a layer mask's painted part is its hidden part (`flipErase`).
        function erases(alt) { return (pen.erasing || alt) !== pen.flipErase }

        onPressed: mouse => {
            pen.pressedAt()
            pressModifiers = mouse.modifiers
            at = Qt.point(mouse.x, mouse.y)
            pressAt = at
            last = at
            const p = pixelAt(mouse.x, mouse.y)
            if (pen.spaceHeld || mouse.button === Qt.MiddleButton) {
                action = "pan"
            } else if ((mouse.modifiers & Qt.AltModifier) && pen.brushing && !pen.altSubtracts) {
                action = "resize"
                startSize = pen.brushSize
                startHardness = pen.brushHardness
            } else if (!pen.target) {
                action = ""
            } else if (pen.brushing) {
                action = "stroke"
                pen.target.beginStroke(erases(pen.altSubtracts && (mouse.modifiers & Qt.AltModifier) !== 0), pen.brushSize, pen.brushHardness, p.x, p.y, pressure)
            } else if (pen.tool === "lasso") {
                action = "lasso"
                path = [p]
                screenPath = [Qt.point(at.x, at.y)]
            } else {
                action = "rect"
            }
        }
        onPositionChanged: mouse => {
            at = Qt.point(mouse.x, mouse.y)
            if (!pressed)
                return
            const p = pixelAt(mouse.x, mouse.y)
            if (action === "stroke") {
                pen.target.strokeTo(p.x, p.y, pressure)
            } else if (action === "lasso") {
                const prior = screenPath[screenPath.length - 1]
                if (Math.abs(prior.x - at.x) + Math.abs(prior.y - at.y) >= 2) {
                    path = path.concat([p])
                    screenPath = screenPath.concat([Qt.point(at.x, at.y)])
                }
            } else if (action === "resize") {
                // Right grows and up hardens, as ComfyUI's Alt+drag does; the ring follows the pointer's edge.
                pen.resize(startSize + 2 * (at.x - pressAt.x) / pen.viewer.imageScale, startHardness + (pressAt.y - at.y) / 200)
            } else if (action === "pan") {
                if (!pen.viewer.actual && pen.viewer.zoom <= 1)
                    return // at Fit the picture stays put
                pen.viewer.setView({centerX: pen.viewer.centerX - (at.x - last.x) / (pen.viewer.aw * pen.viewer.imageScale),
                                    centerY: pen.viewer.centerY - (at.y - last.y) / (pen.viewer.ah * pen.viewer.imageScale)})
                last = at
            }
        }
        // The wheel zooms at the pointer, as the viewer's does (this area is over it).
        onWheel: wheel => {
            if (pen.zooms)
                pen.viewer.zoomAt(wheel.x, wheel.y, Math.pow(1.15, wheel.angleDelta.y / 120))
            else
                wheel.accepted = false
        }
        onReleased: mouse => finish(mouse.modifiers)
        // The press was taken away (the pen was hidden by a tool without it): a stroke ends where it is, a shape is dropped.
        onCanceled: if (pen.shaping) cancelDrag(); else finish(Qt.NoModifier)
        onContainsMouseChanged: if (!containsMouse && !pressed) action = ""

        function finish(modifiers) {
            const alt = (modifiers & Qt.AltModifier) !== 0
            let done = false
            if (action === "stroke") {
                pen.target.endStroke()
                done = true
            } else if (action === "lasso") {
                if (path.length >= 3) {
                    if (pen.selects) {
                        done = pen.target.selectPolygon(path, pen.tools.modeFor(modifiers | pressModifiers)) // one that changes nothing is nothing done
                    } else {
                        pen.target.fillPolygon(path, erases(alt))
                        done = true
                    }
                }
            } else if (action === "rect") {
                const a = pixelAt(pressAt.x, pressAt.y), b = pixelAt(at.x, at.y)
                if (Math.abs(b.x - a.x) >= 1 && Math.abs(b.y - a.y) >= 1) {
                    pen.target.fillRect(Math.min(a.x, b.x), Math.min(a.y, b.y), Math.abs(b.x - a.x), Math.abs(b.y - a.y), erases(alt))
                    done = true
                }
            }
            action = ""
            path = []
            screenPath = []
            if (done)
                pen.painted()
        }
    }
}
