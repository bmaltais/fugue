pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import Fugue

// The pointer of Object select (#238, canvas/object_select.h) over the Canvas view's picture: a click is the pixel under the pointer, a drag past
// the system's drag distance is a box around an object (the whole object), a drag below it is a click. It only maps the mouse to canvas pixels and
// asks the model (`model.click`, `model.drag`); how the result joins the selection is `tools.modeFor(modifiers)` (Shift adds, Alt subtracts, both
// intersect, else the row's mode). It draws `model.markers`: a 12 px circle per click (a + for New and Add, a minus for Subtract; hollow while the
// click waits, runs or is held, filled while its result is the selection shown) and the box's outline, and the box while it is dragged. A marker takes
// no pointer. The middle button and the wheel go to the viewer under it, as does a left drag with Space held; a press outside the picture is nobody's.
// The picture is never mirrored in right-to-left, so neither is this (the host sets LayoutMirroring.enabled: false).
Item {
    id: pointer
    required property CanvasLook look
    required property var viewer
    required property ObjectSelect model
    required property MaskTools tools
    property size imageSize: Qt.size(0, 0)
    property bool spaceHeld: false
    property string prefix: "canvasView"
    // A box is being dragged (Escape drops it: the host asks `cancel()`).
    readonly property bool dragging: area.live && area.dragging
    signal pressedAt
    function cancel() { area.live = false; area.dragging = false }

    readonly property real dot: 12 // a click's circle, in screen pixels, whatever the zoom
    // Canvas pixels to this item's pixels: the edge of pixel `n` is at imageX + n * imageScale.
    function sx(x) { return viewer.imageX + x * viewer.imageScale }
    function sy(y) { return viewer.imageY + y * viewer.imageScale }

    component Outline: Shape {
        id: outline
        required property rect box
        property bool hollow: false
        property real offset: 0
        ShapePath {
            strokeColor: Qt.rgba(0, 0, 0, 0.7)
            strokeWidth: 3
            fillColor: "transparent"
            startX: outline.box.left; startY: outline.box.top
            PathLine { x: outline.box.right; y: outline.box.top }
            PathLine { x: outline.box.right; y: outline.box.bottom }
            PathLine { x: outline.box.left; y: outline.box.bottom }
            PathLine { x: outline.box.left; y: outline.box.top }
        }
        ShapePath {
            strokeColor: "white"
            strokeWidth: 1.5
            strokeStyle: outline.hollow ? ShapePath.DashLine : ShapePath.SolidLine
            dashPattern: [4, 3]
            fillColor: "transparent"
            startX: outline.box.left; startY: outline.box.top
            PathLine { x: outline.box.right; y: outline.box.top }
            PathLine { x: outline.box.right; y: outline.box.bottom }
            PathLine { x: outline.box.left; y: outline.box.bottom }
            PathLine { x: outline.box.left; y: outline.box.top }
        }
    }

    // What was clicked or dragged, while its result is shown or on its way.
    Repeater {
        model: pointer.model.markers
        delegate: Item {
            id: marker
            required property var modelData
            objectName: pointer.prefix + "ObjectMarker"
            readonly property bool isBox: modelData.kind === "box"
            anchors.fill: parent
            Outline {
                anchors.fill: parent
                visible: marker.isBox
                hollow: marker.modelData.hollow
                box: marker.isBox ? Qt.rect(pointer.sx(marker.modelData.x1), pointer.sy(marker.modelData.y1),
                                            pointer.sx(marker.modelData.x2) - pointer.sx(marker.modelData.x1),
                                            pointer.sy(marker.modelData.y2) - pointer.sy(marker.modelData.y1)) : Qt.rect(0, 0, 0, 0)
            }
            Item {
                visible: !marker.isBox
                // The middle of the pixel clicked.
                x: marker.isBox ? 0 : pointer.sx(marker.modelData.x + 0.5)
                y: marker.isBox ? 0 : pointer.sy(marker.modelData.y + 0.5)
                Rectangle { // the dark halo, so it reads on any picture
                    x: -(pointer.dot + 4) / 2
                    y: x
                    width: pointer.dot + 4
                    height: width
                    radius: width / 2
                    color: "transparent"
                    border.width: 2
                    border.color: Qt.rgba(0, 0, 0, 0.6)
                }
                Rectangle {
                    x: -pointer.dot / 2
                    y: x
                    width: pointer.dot
                    height: width
                    radius: width / 2
                    color: marker.modelData.hollow ? "transparent" : pointer.look.accent
                    border.width: 2
                    border.color: "white"
                    Text {
                        anchors.centerIn: parent
                        visible: !marker.modelData.hollow
                        text: marker.modelData.sign ?? ""
                        color: pointer.look.accentForeground
                        font.pixelSize: 10
                        font.bold: true
                        renderType: Text.NativeRendering
                    }
                }
            }
        }
    }
    // The box while it is dragged.
    Outline {
        objectName: pointer.prefix + "ObjectDrag"
        anchors.fill: parent
        visible: pointer.dragging
        box: Qt.rect(Math.min(area.pressAt.x, area.at.x), Math.min(area.pressAt.y, area.at.y), Math.abs(area.at.x - area.pressAt.x), Math.abs(area.at.y - area.pressAt.y))
    }

    MouseArea {
        id: area
        objectName: pointer.prefix + "ObjectPointer"
        anchors.fill: parent
        enabled: !pointer.spaceHeld
        acceptedButtons: Qt.LeftButton
        cursorShape: Qt.CrossCursor
        property bool live: false // the press began on the picture and is not dropped
        property bool dragging: false
        property point pressAt: Qt.point(0, 0)
        property point at: Qt.point(0, 0)
        property int pressModifiers: 0

        // This item's coordinates to canvas pixels (fractions of one).
        function pixelAt(x, y) {
            const f = pointer.viewer.pointAt(x, y)
            return Qt.point(f.x * pointer.imageSize.width, f.y * pointer.imageSize.height)
        }
        onPressed: mouse => {
            const p = pixelAt(mouse.x, mouse.y)
            if (p.x < 0 || p.y < 0 || p.x >= pointer.imageSize.width || p.y >= pointer.imageSize.height) {
                mouse.accepted = false // off the picture: nobody's press
                return
            }
            pointer.pressedAt()
            live = true
            dragging = false
            pressAt = Qt.point(mouse.x, mouse.y)
            at = pressAt
            pressModifiers = mouse.modifiers
        }
        onPositionChanged: mouse => {
            if (!live)
                return
            at = Qt.point(mouse.x, mouse.y)
            if (!dragging && Math.hypot(at.x - pressAt.x, at.y - pressAt.y) >= Application.styleHints.startDragDistance)
                dragging = true
        }
        onReleased: mouse => {
            if (!live)
                return
            const mode = pointer.tools.modeFor(mouse.modifiers | pressModifiers)
            const a = pixelAt(pressAt.x, pressAt.y)
            if (dragging) {
                const b = pixelAt(mouse.x, mouse.y)
                // The edges of the box: the pixels it touches, from the left edge of the first to the right edge of the last.
                pointer.model.drag(Math.floor(Math.min(a.x, b.x)), Math.floor(Math.min(a.y, b.y)), Math.ceil(Math.max(a.x, b.x)), Math.ceil(Math.max(a.y, b.y)), mode)
            } else {
                pointer.model.click(Math.floor(a.x), Math.floor(a.y), mode)
            }
            live = false
            dragging = false
        }
        onCanceled: pointer.cancel()
    }
}
