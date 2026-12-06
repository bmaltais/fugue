pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// One picture with the Straighten overlay on it (#953): a zoom and pan viewer (CompareView in its single mode) with a
// StraightenFrame over it, as CropView is for Crop. It knows nothing of nodes or the canvas: give it a picture, its pixel
// size and the angle; it announces the angle a person draws.
//
// Input:  source (the picture; a smaller copy is fine), pixels (the file's size), angle (degrees clockwise), editable, look,
//         and the viewer's own: `viewer` (zoom, pan, Fit, 100%, `wheelModifiers`, `interactive`).
// Output: committed(angle) at the end of a drawn line, pressed.
Item {
    id: root
    required property CanvasLook look
    property url source
    property size pixels: Qt.size(0, 0)
    property real angle: 0
    property bool editable: true
    property int wheelModifiers: Qt.NoModifier
    readonly property alias viewer: viewer
    // A rounded frame, as CompareView's (the Compact node card).
    property real cornerRadius: 0
    property color cornerColor: "transparent"
    // The CanvasNode showing it (none off the canvas): see CardTopMask.
    property var card: null

    signal committed(real angle)
    signal pressed

    CompareView {
        id: viewer
        objectName: "straightenViewer"
        anchors.fill: parent
        look: root.look
        mode: "single"
        sourceA: root.source
        sizeA: root.pixels
        labelA: ""
        showZoom: true
        wheelModifiers: root.wheelModifiers
        cornerRadius: root.cornerRadius
        cornerColor: root.cornerColor
        card: root.card
        onPressed: root.pressed()
    }
    Loader {
        anchors.fill: parent
        active: root.pixels.width > 0
        sourceComponent: StraightenFrame {
            look: root.look
            imageSize: root.pixels
            originX: viewer.imageX
            originY: viewer.imageY
            zoom: viewer.imageScale
            angle: root.angle
            editable: root.editable
            card: root.card
            onCommitted: a => root.committed(a)
            onPressed: root.pressed()
        }
    }
}
