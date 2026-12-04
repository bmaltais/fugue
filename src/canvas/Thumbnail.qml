pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue

// A node's last image (docs/canvas-look.md 4.6): fitted on the well color, a 1 px outline
// inside, its size in a chip at the bottom left. Loaded off the main thread at no more than
// twice its size on screen. Its corner is the node's minus its 6 px inset, so square on square
// themes; a rounded corner is cut by a small shader (never a layer or a mask per thumbnail),
// and on the software renderer, which has no shaders, it stays square.
// A text too long for the slot (a Preview's, a Pause's held value) scrolls in it: the slot keeps its size.
Item {
    id: thumb
    // A scrolling text takes the plain wheel by itself (the magnifier's copy of a selected node); on a card of the canvas the
    // canvas gives it the wheel.
    property bool textOwnWheel: false
    property alias source: image.source
    property string info
    property string file // the file a Save Image wrote; empty for any other node
    property string text // shown in the image's place: a text or number result, a label
    required property CanvasLook look
    property bool full: true // the info chip only at the full zoom tier
    // The Compact node style (docs/canvas-look.md 20.14): a picture with the well's corner and its size badge at the bottom right.
    property bool compact: false
    readonly property real corner: compact ? Math.min(look.params.cornerWell * look.unit, 0.2 * Math.min(width, height)) : look.thumbCorner

    // Where the picture is painted inside the thumbnail (it is fitted on the well); no size until it loads.
    readonly property rect painted: Qt.rect((width - image.paintedWidth) / 2, (height - image.paintedHeight) / 2,
                                            image.paintedWidth, image.paintedHeight)

    readonly property bool rounded: corner > 0 && GraphicsInfo.api !== GraphicsInfo.Software

    Rectangle {
        anchors.fill: parent
        radius: thumb.corner
        color: thumb.look.well
    }
    Image {
        id: image
        anchors.fill: parent
        visible: !thumb.rounded
        fillMode: Image.PreserveAspectFit
        asynchronous: true
        cache: false
        mipmap: true
        sourceSize.width: Math.min(512, 2 * thumb.width)
    }
    Loader {
        active: thumb.rounded
        x: (thumb.width - image.paintedWidth) / 2
        y: (thumb.height - image.paintedHeight) / 2
        width: image.paintedWidth
        height: image.paintedHeight
        sourceComponent: ShaderEffect {
            readonly property variant source: image
            readonly property size size: Qt.size(width, height)
            readonly property real radius: thumb.corner
            fragmentShader: "qrc:/canvas/shaders/thumbnail.frag.qsb"
        }
    }
    // What fits, whole. When it is cut, the same words stand in a view that scrolls instead, made then and gone when a text fits
    // again (createObject, not a Loader: a node whose text fits pays no item, test_canvas_window counts them).
    Text {
        id: words
        visible: thumb.text !== "" && thumb.scroller === null
        x: Math.round(2 * thumb.look.unit)
        y: x
        width: parent.width - 2 * x
        height: parent.height - 2 * x
        text: thumb.full ? thumb.text : ""
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        elide: Text.ElideRight
        color: thumb.look.label
        font.pixelSize: thumb.look.labelSize
        font.features: { "tnum": 1 }
    }
    property Item scroller: null
    readonly property bool cut: full && words.truncated
    onCutChanged: scrollWhenCut()
    Component.onCompleted: scrollWhenCut()
    function scrollWhenCut() {
        if (cut && scroller === null) {
            scroller = scrollComponent.createObject(thumb)
        } else if (!cut && scroller !== null) {
            scroller.destroy()
            scroller = null
        }
    }
    Component {
        id: scrollComponent
        // Not interactive: a press and a drag on the words are the node's, a double-click opens the whole text (canvas_gesture). The
        // thumb scrolls it, and the wheel by way of the canvas (FugueCanvas.cardWheel).
        Flickable {
            id: view
            objectName: "textScroller"
            x: words.x
            y: words.y
            width: words.width
            height: words.height
            clip: true
            interactive: false
            contentWidth: width
            contentHeight: body.implicitHeight
            ScrollBar.vertical: FugueScrollBar {
                id: bar
                look: thumb.look
                ownWheel: thumb.textOwnWheel
                wheelModifiers: Qt.NoModifier // Ctrl+wheel zooms the canvas
            }
            Text {
                id: body
                x: bar.mirrored ? bar.breadth : 0
                width: view.width - bar.breadth
                text: words.text
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: words.color
                font: words.font
                onTextChanged: view.contentY = 0 // a new result starts at its top
            }
        }
    }
    Rectangle {
        anchors.fill: parent
        radius: thumb.corner
        color: "transparent"
        border.width: 1
        border.color: thumb.look.light ? Qt.rgba(0, 0, 0, 0.1) : Qt.rgba(1, 1, 1, 0.1)
    }
    // The chip sits on the image, not on the theme: white on black. It never passes the
    // picture: the file name (Save Image only) is elided in the middle, the extension kept, and
    // the size stays whole.
    Rectangle {
        id: chip
        objectName: "infoChip"
        z: 1 // over what a user of the thumbnail lays on the picture (a crop's dim, a painted mask)
        visible: thumb.full && (thumb.info !== "" || thumb.file !== "")
        x: thumb.compact ? parent.width - width - Math.round(1.5 * thumb.look.unit) : Math.round(1.5 * thumb.look.unit)
        y: parent.height - height - Math.round(1.5 * thumb.look.unit)
        readonly property real pad: 1.5 * thumb.look.unit
        width: Math.min(thumb.width - 3 * thumb.look.unit, fileText.implicitWidth + sizeText.implicitWidth + 2 * pad)
        height: sizeText.implicitHeight + thumb.look.unit
        radius: thumb.look.smallCorner
        color: Qt.rgba(0, 0, 0, 0.6)
        clip: true
        Text {
            id: sizeText
            objectName: "infoSize"
            anchors.right: parent.right
            anchors.rightMargin: chip.pad
            anchors.verticalCenter: parent.verticalCenter
            text: (thumb.file !== "" && thumb.info !== "" ? "\u00b7 " : "") + thumb.info
            textFormat: Text.PlainText
            color: "white"
            font.pixelSize: thumb.look.captionSize
            font.features: { "tnum": 1 }
        }
        Text {
            id: fileText
            objectName: "infoFile"
            x: chip.pad
            anchors.verticalCenter: parent.verticalCenter
            width: Math.min(implicitWidth, Math.max(0, thumb.width - 3 * thumb.look.unit - sizeText.implicitWidth - 2 * chip.pad - thumb.look.unit))
            text: thumb.file
            textFormat: Text.PlainText
            elide: Text.ElideMiddle
            color: "white"
            font.pixelSize: thumb.look.captionSize
            font.features: { "tnum": 1 }
        }
        HoverHandler { id: chipHover }
        ToolTip.visible: chipHover.hovered && thumb.file !== ""
        ToolTip.delay: App.theme.look.tooltipDelay
        ToolTip.text: thumb.file
    }
}
