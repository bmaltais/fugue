import QtQuick
import Fugue

// The large view of any node's picture (#73): the full file, zoomed at the pointer with the wheel,
// panned by dragging, Fit and 100% (and 0 and 1), the pixel size and the zoom shown, Escape closes.
// `openFor(node)` opens it on the picture the node shows (its last result, else its input file's
// image: CanvasRuns.imageUrl). The frame, bar and keys are LargeViewDialog's; the viewer is
// CompareView in its single mode. A cropping Load Image shows what its card does: the whole file, the part cut away dimmed. A node whose result is a list (2.7) opens on the item its card shows, and Left and Right (and Page Up
// and Page Down) step through the items, the card following; the label says "2 / 4".
LargeViewDialog {
    id: root
    objectName: "imageDialog"
    name: "image"
    look: App.theme.look
    required property CanvasModel canvasModel
    property string nodeId
    readonly property alias viewer: view
    property rect kept // the part a cropping Load Image keeps of the file shown; no size: no dim
    zoomable: view

    function show(fit) {
        kept = canvasModel.previewCrop(nodeId)
        view.sourceA = !App.runs ? "" : kept.width > 0 ? App.runs.filePicture(nodeId).url : App.runs.imageUrl(nodeId)
        view.sizeA = canvasModel.previewSize(nodeId)
        const count = canvasModel.itemCount(nodeId)
        view.labelA = count >= 2 ? qsTr("%1 · %2 / %3").arg(canvasModel.nodeTitle(nodeId)).arg(canvasModel.item(nodeId) + 1).arg(count)
                                 : canvasModel.nodeTitle(nodeId)
        if (fit)
            view.fit()
    }
    function openFor(node) {
        nodeId = node
        show(true)
        open()
    }
    // One item back or forward; false when the node has no list or the end is reached.
    function step(delta) {
        const next = canvasModel.item(nodeId) + delta
        if (canvasModel.itemCount(nodeId) < 2 || next < 0 || next >= canvasModel.itemCount(nodeId))
            return false
        canvasModel.setItem(nodeId, next)
        show(true)
        return true
    }
    onKeyPressed: event => {
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))
            return
        const back = event.key === Qt.Key_Left || event.key === Qt.Key_PageUp
        const forward = event.key === Qt.Key_Right || event.key === Qt.Key_PageDown
        if ((back || forward) && root.step(forward ? 1 : -1))
            event.accepted = true
    }

    CompareView {
        id: view
        objectName: "imageViewer"
        anchors.fill: parent
        look: root.look
        mode: "single"
        showZoom: true
    }
    Item {
        anchors.fill: parent
        clip: true
        visible: root.kept.width > 0
        CropDim {
            imageSize: view.sizeA
            originX: view.imageX
            originY: view.imageY
            zoom: view.imageScale
            rect: root.kept
        }
    }
}
