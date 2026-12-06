pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// The Straighten overlay on a picture (#953), drawn and edited on top of any viewer. It knows nothing of the viewer, a node or the
// canvas: give it the picture's pixel size, where the picture's corner is in this item's coordinates and how many view units one
// pixel is (`zoom`), and the angle; it draws the rectangle the angle keeps (the largest of the picture's shape with no empty
// corner, drawn as it lies on the unturned picture: along the drawn horizon) and lets a person draw a level line: a drag along the horizon (or any edge that should be level
// or upright) announces the angle that levels it. The maths is StraightenGeometry (engine/straighten.h), tested apart.
//
// Input:  look, imageSize, originX, originY, zoom, angle (degrees clockwise, 0 draws no frame), editable.
// Output: committed(angle) when a line is let go: the angle to set (not added to the old one: the picture is drawn as it is).
//         pressed on a press that lands on the picture.
// A press with Shift held, a middle press, and any press outside the picture or when not `editable` is not taken: the viewer
// under it pans. A line shorter than `minLine` screen pixels is a click and changes nothing.
Item {
    id: frame
    required property CanvasLook look
    property size imageSize: Qt.size(0, 0)
    property real originX: 0
    property real originY: 0
    property real zoom: 1
    property real angle: 0
    property bool editable: true
    // The CanvasNode showing it (none off the canvas): a press reaches the pointer only where that card is drawn on top (CardTopMask, #957).
    property var card: null
    property bool hint: true // say how to draw the line while there is none and the angle is 0
    readonly property real minLine: 8

    signal committed(real angle)
    signal pressed

    readonly property bool dragging: pointer.dragging
    // The angle drawn: the line's, while there is one.
    readonly property real shown: pointer.dragging && pointer.long ? pointer.draft : angle
    readonly property real keep: StraightenGeometry.keepScale(imageSize, shown)
    clip: true

    // What the angle keeps: a rectangle of the picture's shape turned about the picture's centre.
    Rectangle {
        objectName: "straightenKept"
        visible: frame.shown !== 0 && frame.keep > 0
        width: frame.imageSize.width * frame.keep * frame.zoom
        height: frame.imageSize.height * frame.keep * frame.zoom
        x: frame.originX + frame.imageSize.width * frame.zoom / 2 - width / 2
        y: frame.originY + frame.imageSize.height * frame.zoom / 2 - height / 2
        rotation: -frame.shown // QML turns clockwise; the kept rectangle on the unturned picture runs along the horizon the angle levels
        transformOrigin: Item.Center
        color: "transparent"
        border.width: 1
        border.color: Qt.rgba(0, 0, 0, 0.6)
        Rectangle {
            anchors.fill: parent
            anchors.margins: 1
            color: "transparent"
            border.width: 1
            border.color: "white"
        }
    }

    // The line being drawn: white on a dark one, so it reads on any picture.
    Item {
        id: line
        objectName: "straightenLine"
        visible: pointer.dragging && pointer.long
        x: pointer.start.x
        y: pointer.start.y
        readonly property real length: Math.hypot(pointer.end.x - pointer.start.x, pointer.end.y - pointer.start.y)
        width: length
        height: 0
        rotation: Math.atan2(pointer.end.y - pointer.start.y, pointer.end.x - pointer.start.x) * 180 / Math.PI
        transformOrigin: Item.TopLeft
        Rectangle { y: -2; width: line.length; height: 4; radius: 2; color: Qt.rgba(0, 0, 0, 0.6) }
        Rectangle { y: -1; width: line.length; height: 2; radius: 1; color: "white" }
    }

    // The angle, while a line is being drawn, or the hint for it.
    Rectangle {
        objectName: "straightenChip"
        readonly property bool showsHint: frame.editable && frame.hint && frame.angle === 0 && !pointer.dragging && frame.width >= 160
        visible: (pointer.dragging && pointer.long) || showsHint
        x: Math.max(0, Math.min(frame.originX + frame.look.unit, frame.width - width))
        y: frame.look.unit // at the top: the viewer's zoom badge is at the bottom left
        width: Math.min(chipText.implicitWidth + 2 * frame.look.unit, frame.width)
        height: chipText.implicitHeight + frame.look.unit
        radius: frame.look.smallCorner
        color: Qt.rgba(0, 0, 0, 0.7)
        Text {
            id: chipText
            textFormat: Text.PlainText
            anchors.centerIn: parent
            width: parent.width - 2 * frame.look.unit
            elide: Text.ElideRight
            text: pointer.dragging ? qsTr("%1°").arg(Number(pointer.draft).toLocaleString(Qt.locale(), "f", 1))
                                   : qsTr("Drag along the horizon to level it")
            color: "white"
            font.pixelSize: frame.look.captionSize
            font.features: { "tnum": 1 }
        }
    }

    MouseArea {
        id: pointer
        objectName: "straightenMouse"
        anchors.fill: parent
        containmentMask: CardTopMask { item: pointer; card: frame.card }
        acceptedButtons: Qt.LeftButton
        cursorShape: frame.editable ? Qt.CrossCursor : Qt.ArrowCursor
        enabled: frame.editable

        property bool dragging: false
        property point start
        property point end
        property real draft: 0
        // The line is long enough to be one (a press that has not moved is a click).
        readonly property bool long: Math.hypot(end.x - start.x, end.y - start.y) >= frame.minLine

        function onPicture(x, y) {
            const px = (x - frame.originX) / frame.zoom, py = (y - frame.originY) / frame.zoom
            return px >= 0 && py >= 0 && px <= frame.imageSize.width && py <= frame.imageSize.height
        }
        function follow(mouse) {
            end = Qt.point(mouse.x, mouse.y)
            if (long)
                draft = StraightenGeometry.levelAngle(start.x, start.y, end.x, end.y)
        }
        function cancel() {
            const was = dragging
            dragging = false
            return was
        }

        onPressed: mouse => {
            if ((mouse.modifiers & Qt.ShiftModifier) || !onPicture(mouse.x, mouse.y)) {
                mouse.accepted = false // the viewer under it pans
                return
            }
            start = Qt.point(mouse.x, mouse.y)
            end = start
            draft = frame.angle
            dragging = true
            frame.pressed()
        }
        onPositionChanged: mouse => {
            if (dragging)
                follow(mouse)
        }
        onReleased: mouse => {
            if (!dragging)
                return
            follow(mouse)
            dragging = false
            if (long && draft !== frame.angle)
                frame.committed(draft)
        }
        onCanceled: dragging = false
    }
    // Ends a drag with nothing written; true when there was one.
    function cancel() { return pointer.cancel() }
}
