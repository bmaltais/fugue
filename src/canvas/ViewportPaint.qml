pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// The mask painted on a 3D view's face (Select Splat Region, #1110, spec 14.7): the Mask editor's tools over the view's frame, the
// mask kept as the node's own input. Rotate hands the pointer to the view; Frame fills a dragged box (Alt erases), Brush and Eraser
// paint (Photoshop's marquee and Quick Mask, Blender's tool modes). The pieces are the mask editor's: MaskTools, MaskToolStrip,
// MaskOptionsBar, MaskLayer and BrushPen, so a stroke is the one gesture of every surface that paints a mask. The mask is
// `maskSize` pixels, the frame the node renders, and lies over the whole frame; the view holds still while a painting tool is current
// (a camera moved takes the paint away, in the model). It knows nothing of nodes: `paint` says what is stored and whether it may be
// changed, `painted(path)` says what a person made of it.
//
// Input:  look, board (the view's frame item, which the mask lies on), paint ({available, path, file, hint}: `file` is the stored mask's
//         file, empty for none; the Clear button stays while a mask is stored, whatever `available` says), maskSize.
// Output: painted(path): the mask stored after a stroke or a shape ("" for none); pressedAt (a press on the mask).
Item {
    id: root
    required property CanvasLook look
    required property Item board
    property var paint: ({})
    property size maskSize: Qt.size(0, 0)

    readonly property bool available: paint.available === true && maskSize.width > 0
    // A mask is stored: it can be cleared whether or not painting is available (a link or a window turned the tools off).
    readonly property bool stored: (paint.path ?? "") !== ""
    // A painting tool is current: the view holds still, and the mask is shown over it.
    readonly property bool painting: available && tools.tool !== "hand"
    readonly property bool shaping: pen.shaping
    readonly property alias tools: maskTools
    // The stored mask this layer shows, so that what was just stored is not read back, and an undo or a redo is.
    property string shown
    property string error
    signal painted(string path)
    signal pressedAt

    function cancelShape() {
        if (!pen.shaping)
            return false
        pen.cancel()
        return true
    }
    function load() {
        shown = paint.path ?? ""
        if (paint.file !== undefined && paint.file !== "")
            maskLayer.loadMask(paint.file)
        else
            maskLayer.reset()
    }
    onPaintChanged: if ((paint.path ?? "") !== shown) load()
    onAvailableChanged: if (!available) maskTools.tool = "hand"

    MaskTools {
        id: maskTools
        imageSize: root.maskSize.width > 0 ? root.maskSize : Qt.size(0, 0)
        words: ({hand: {name: qsTr("Rotate"), tip: qsTr("Rotate: drag to turn the view")},
                 region: {name: qsTr("Frame"), tip: qsTr("Frame: drag a box to fill the mask; Alt erases it")},
                 brush: {name: qsTr("Brush"), tip: qsTr("Brush: paint the mask")},
                 eraser: {name: qsTr("Eraser"), tip: qsTr("Eraser: take paint away")}})
        tool: "hand"
    }
    // The pen's view of the frame: the picture never moves or zooms, so a point is its place in the frame.
    QtObject {
        id: frameView
        readonly property real imageScale: root.maskSize.width > 0 ? root.board.width / root.maskSize.width : 1
        readonly property real zoom: 1
        readonly property bool actual: false
        readonly property real centerX: 0.5
        readonly property real centerY: 0.5
        readonly property real aw: 1
        readonly property real ah: 1
        function pointAt(x: real, y: real): point {
            return Qt.point(root.board.width > 0 ? x / root.board.width : 0, root.board.height > 0 ? y / root.board.height : 0)
        }
        function zoomAt(x: real, y: real, factor: real) {}
        function setView(view: var) {}
    }

    MaskLayer {
        id: maskLayer
        objectName: "regionMaskLayer"
        anchors.fill: parent
        visible: root.painting
        imageSize: root.maskSize
        originX: root.board.x
        originY: root.board.y
        zoom: frameView.imageScale
        tint: Qt.alpha(root.look.accent, 0.5)
        brushOpacity: maskTools.brushOpacity
        onImageSizeChanged: root.load()
        Component.onCompleted: root.load()
    }
    BrushPen {
        id: pen
        objectName: "regionMaskPen"
        x: root.board.x
        y: root.board.y
        width: root.board.width
        height: root.board.height
        visible: root.painting
        look: root.look
        viewer: frameView
        zooms: false // the view holds still: the wheel and the middle button go on to the canvas
        target: maskLayer
        imageSize: root.maskSize
        tool: maskTools.tool
        brushSize: maskTools.brushSize
        brushHardness: maskTools.brushHardness
        prefix: "regionMask"
        onPressedAt: root.pressedAt()
        onResize: (size, hardness) => { maskTools.brushSize = size; maskTools.brushHardness = hardness }
        // A stroke or a shape is done: the mask is stored (nothing painted is no file) and said.
        onPainted: root.store()
    }
    function store() {
        error = ""
        const path = maskLayer.empty ? "" : maskLayer.store("splat-region")
        if (path === "" && !maskLayer.empty) {
            error = maskLayer.lastError() !== "" ? maskLayer.lastError() : qsTr("The mask could not be saved.")
            return
        }
        shown = path // this layer already has it
        painted(path)
    }

    MaskToolStrip {
        id: strip
        objectName: "regionMaskStrip"
        visible: root.available || root.stored
        tools: root.available // unavailable: the Clear button alone
        anchors.left: parent.left
        anchors.leftMargin: root.look.unit
        anchors.top: parent.top
        anchors.topMargin: root.look.unit
        height: Math.min(contentHeight, parent.height - 2 * root.look.unit)
        look: root.look
        model: maskTools
        prefix: "regionMask"
        keyTips: false // the Canvas view's keys are not this face's
        onPicked: tool => maskTools.tool = tool
        ViewButton {
            objectName: "regionMaskClear"
            look: root.look
            width: strip.width
            glyph: "trash-2"
            danger: true
            tip: qsTr("Clear the mask")
            enabled: root.stored || !maskLayer.empty
            onTapped: {
                maskLayer.reset()
                root.shown = ""
                root.painted("")
            }
        }
    }
    // Where the strip ends, for what else sits at the view's start (the chips).
    readonly property real stripWidth: strip.visible ? strip.width + 2 * look.unit : 0
    readonly property real room: width - strip.width - 5 * look.unit // what the options bar has, beside the strip
    // The brush's size and hardness, over the top of the view beside the strip, for the tools that paint with it.
    Rectangle {
        objectName: "regionMaskOptionsBack"
        visible: root.painting && maskTools.brushing
        anchors.left: strip.right
        anchors.leftMargin: root.look.unit
        anchors.top: parent.top
        anchors.topMargin: root.look.unit
        width: Math.min(options.childrenRect.width, root.room) + 2 * root.look.unit
        height: options.height + 2 * root.look.unit
        radius: root.look.smallCorner
        color: Qt.rgba(0, 0, 0, 0.6)
        MaskOptionsBar {
            id: options
            x: root.look.unit
            y: root.look.unit
            width: root.room
            look: root.look
            model: maskTools
            prefix: "regionMask"
            maskOptions: false
            brushDetails: false
        }
    }
    // Why the tools are off.
    Text {
        textFormat: Text.PlainText
        objectName: "regionMaskHint"
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 5 * root.look.unit
        width: parent.width - 2 * root.look.unit
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        visible: root.paint.available === false && root.paint.hint !== undefined && root.paint.hint !== ""
        color: "white"
        style: Text.Outline
        styleColor: "black"
        font.pixelSize: root.look.captionSize
        text: root.paint.hint ?? ""
    }
    Text {
        textFormat: Text.PlainText
        objectName: "regionMaskError"
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: root.look.unit
        width: parent.width - 2 * root.look.unit
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        visible: root.error !== ""
        color: root.look.error
        style: Text.Outline
        styleColor: "black"
        font.pixelSize: root.look.captionSize
        text: root.error
    }
}
