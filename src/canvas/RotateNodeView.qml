import QtQuick
import Fugue

// A Rotate node's picture with its Straighten overlay (#953): StraightenView fed from the node's `angle` (the model's
// straightenAngle) and the pixel size of the picture arriving at its input, writing a drawn line back as the node's angle (one
// undo step per line). The glue; the drawing is StraightenView and the maths StraightenGeometry, which know nothing of nodes.
// With the angle linked the overlay is not drawn (its value is not known before a run).
StraightenView {
    id: root
    required property CanvasModel canvasModel
    required property string nodeId
    property var values: canvasModel.straightenAngle(nodeId)

    pixels: canvasModel.previewSize(nodeId)
    editable: values.editable !== false
    angle: values.editable === false ? 0 : (values.angle ?? 0)

    Connections {
        target: root.canvasModel
        function onEdited() { root.values = root.canvasModel.straightenAngle(root.nodeId) }
        function onPreviewSizeChanged(node) { if (node === root.nodeId) root.pixels = root.canvasModel.previewSize(root.nodeId) }
    }
    onCommitted: a => canvasModel.setStraightenAngle(nodeId, a)
}
