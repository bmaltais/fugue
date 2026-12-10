import QtQuick
import Fugue

// A 3D view node's viewport (spec 14.6): ViewportView fed from the node's camera numbers (the model's viewCamera)
// and its last cloud, writing the camera a person settles on back as the node's numbers (one undo step per
// gesture). The glue; the drawing is ViewportView and the maths engine/view_camera.h, which know nothing of nodes.
// With a camera number linked the view still draws, but cannot be moved (its value is not known before a run).
ViewportView {
    id: root
    required property CanvasModel canvasModel
    required property string nodeId
    property var values: canvasModel.viewCamera(nodeId)

    camera: values.camera || ({})
    limits: values.limits || ({})
    shape: values.shape || ({})
    window: values.window || ({})
    editable: values.editable !== false
    // The mask painted on the face (Select Splat Region): what is stored, with its file, and the pixels it is painted at, the frame the node renders.
    paint: values.paint ? Object.assign({}, values.paint, {file: values.paint.path && App.runs ? App.runs.inputFile(values.paint.path) : ""}) : ({})
    maskSize: values.paint ? canvasModel.regionMaskSize(Math.round(cloud.sourceCamera.photoWidth ?? 0), Math.round(cloud.sourceCamera.photoHeight ?? 0))
                           : Qt.size(0, 0)

    Connections {
        target: root.canvasModel
        function onEdited() { root.values = root.canvasModel.viewCamera(root.nodeId) }
        // A shape that is linked is the last view's.
        function onPreviewSizeChanged(node: string) {
            if (node === root.nodeId)
                root.values = root.canvasModel.viewCamera(root.nodeId)
        }
    }
    onCommitted: c => canvasModel.setViewCamera(nodeId, c)
    onMaskPainted: path => canvasModel.setRegionMask(nodeId, path)
}
