pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// A node's picture with its painted mask over it (#174, spec 14.4): Load Image's own picture, or the
// one arriving at Paint Mask's image input. The picture is the node's usual thumbnail; the mask is a
// MaskLayer over it, read from `maskFile` at no more than 1024 px on a side, the overlay of the editor
// (the accent at half strength). Made only at full detail and only for a node whose mask is painted, so
// a node without one stays a plain thumbnail. It takes no input: FugueCanvas takes every press, the
// double click that opens the editor (Paint Mask) or the large view (Load Image) included.
Item {
    id: root
    required property CanvasModel canvasModel
    required property string nodeId
    required property CanvasLook look
    property alias source: thumbnail.source
    property alias info: thumbnail.info
    property alias text: thumbnail.text
    property string maskFile // the painted mask's file, empty for none
    property bool compact: false // the Compact node card's picture corner (Thumbnail's)
    property size pixels: canvasModel.previewSize(nodeId)
    // A cropped Load Image's result: the part of the file the picture is (CanvasRuns::slotCrop), empty for the whole of it.
    // The mask is the whole file's, so the same part of it is drawn.
    property var crop: ({})
    property rect kept // what a cropping Load Image keeps of the whole file shown: the rest is dimmed, the paint with it
    readonly property bool cut: crop.fileWidth > 0 && pixels.width > 0
    readonly property size painted: cut ? Qt.size(crop.fileWidth, crop.fileHeight) : pixels
    readonly property alias overlayLayer: overlay

    // The mask is kept this small: the face is a thumbnail, the editor has the full size.
    readonly property real longest: 1024
    readonly property real shrink: Math.min(1, longest / Math.max(1, painted.width, painted.height))
    readonly property real fit: pixels.width > 0 ? Math.min(width / pixels.width, height / pixels.height) : 1

    Thumbnail {
        id: thumbnail
        anchors.fill: parent
        look: root.look
        full: true
        compact: root.compact
        Item {
            x: root.cut ? (root.width - width) / 2 : 0
            y: root.cut ? (root.height - height) / 2 : 0
            width: root.cut ? root.pixels.width * root.fit : root.width
            height: root.cut ? root.pixels.height * root.fit : root.height
            clip: root.cut
            MaskLayer {
                id: overlay
                objectName: "maskOverlay"
                // Screen pixels of one pixel of the painted file.
                readonly property real across: root.cut ? parent.width / root.crop.width : root.fit
                anchors.fill: parent
                visible: root.maskFile !== "" && root.pixels.width > 0 && root.text === ""
                imageSize: Qt.size(Math.max(1, Math.round(root.painted.width * root.shrink)),
                                   Math.max(1, Math.round(root.painted.height * root.shrink)))
                zoom: across / root.shrink
                originX: root.cut ? -root.crop.x * across : (width - root.pixels.width * root.fit) / 2
                originY: root.cut ? (height - root.crop.height * across) / 2 - root.crop.y * across
                                  : (height - root.pixels.height * root.fit) / 2
                tint: Qt.alpha(root.look.accent, 0.5)
                function reload() {
                    if (root.maskFile !== "" && root.pixels.width > 0)
                        loadMask(root.maskFile)
                    else
                        reset()
                }
                onImageSizeChanged: reload()
                Component.onCompleted: reload()
                Connections {
                    target: root
                    function onMaskFileChanged() { overlay.reload() }
                }
            }
        }
        Loader {
            active: root.kept.width > 0 && thumbnail.painted.width > 0 && root.pixels.width > 0
            anchors.fill: parent
            sourceComponent: CropDim {
                corner: thumbnail.rounded ? thumbnail.corner : 0
                imageSize: root.pixels
                originX: thumbnail.painted.x
                originY: thumbnail.painted.y
                zoom: thumbnail.painted.width / root.pixels.width
                rect: root.kept
            }
        }
    }
    Connections {
        target: root.canvasModel
        function onPreviewSizeChanged(node) { if (node === root.nodeId) root.pixels = root.canvasModel.previewSize(root.nodeId) }
    }
}
