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
}
