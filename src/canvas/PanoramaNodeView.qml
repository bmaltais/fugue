import QtQuick
import Fugue

// A 360 View node's look-around (spec 14.2): PanoramaView fed from the node's views (the model's panoramaViews) and the
// panorama arriving at its input, writing what a person does back as the node's `views` and `selected`, one undo step per
// gesture. The glue; the drawing is PanoramaView and the maths engine/panorama_view.h, which know nothing of nodes.
PanoramaView {
    id: root
    required property CanvasModel canvasModel
    required property string nodeId
    // The picture's thumbnail on the card; the file it came from is looked up again when that changes (another run, another picture).
    property url thumbnail
    property var values: canvasModel.panoramaViews(nodeId)

    views: values.views ?? []
    selected: values.selected ?? 0
    editable: values.editable !== false
    problem: values.problem ?? ""
    pixels: canvasModel.previewSize(nodeId)
    sizeMatch: values.sizeMatch ?? false
    size: values.size ?? 0
    fallback: thumbnail
    // The file is looked up again when the card's picture is another (a new run, another picture): `shown` is that dependency.
    function fileFor(shown: url): url {
        const file = App.runs ? App.runs.panoramaSource(nodeId) : "" // the input panorama, never the view the node made
        return file !== "" ? "file://" + file.split("/").map(encodeURIComponent).join("/") : shown
    }
    source: fileFor(thumbnail)

    Connections {
        target: root.canvasModel
        function onEdited() { root.values = root.canvasModel.panoramaViews(root.nodeId) }
        function onPreviewSizeChanged(node) { if (node === root.nodeId) root.pixels = root.canvasModel.previewSize(root.nodeId) }
    }
    onLooked: (camera, index) => canvasModel.setPanoramaCamera(nodeId, camera, index)
    onShaped: aspect => canvasModel.setPanoramaAspect(nodeId, aspect)
    onAdded: (yaw, pitch) => canvasModel.addPanoramaView(nodeId, yaw, pitch)
    onPicked: index => canvasModel.selectPanoramaView(nodeId, index)
    onRemoved: index => canvasModel.removePanoramaView(nodeId, index)
}
