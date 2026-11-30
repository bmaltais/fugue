pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// A Crop node's thumbnail at the lower zoom tiers (#73): the plain Thumbnail with the outside of the
// crop frame dimmed, so what is cut away still reads when the canvas is zoomed out. Only the four
// dim strips (CropDim) over the painted picture: no handles, no grid, no input (a press is the
// thumbnail's). The frame is the full-zoom face's (`CropGeometry.applied` of the node's numbers on
// the pixel size arriving at its input); with one of the four linked it is not known before a run,
// so nothing is dimmed. The strips are made only while there is a frame to draw.
Thumbnail {
    id: root
    required property CanvasModel canvasModel
    required property string nodeId
    property var values: canvasModel.cropRect(nodeId)
    property size pixels: canvasModel.previewSize(nodeId)
    readonly property var rect: values.editable === false || pixels.width <= 0 ? null : CropGeometry.applied(values, pixels)

    Connections {
        target: root.canvasModel
        function onEdited() { root.values = root.canvasModel.cropRect(root.nodeId) }
        function onPreviewSizeChanged(node) { if (node === root.nodeId) root.pixels = root.canvasModel.previewSize(root.nodeId) }
    }
    Loader {
        active: root.rect !== null && root.painted.width > 0
        anchors.fill: parent
        sourceComponent: CropDim {
            imageSize: root.pixels
            originX: root.painted.x
            originY: root.painted.y
            zoom: root.painted.width / root.pixels.width
            rect: root.rect
        }
    }
}
