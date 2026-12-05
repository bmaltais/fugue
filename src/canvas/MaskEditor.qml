pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../kit"
import "../kit/KitKeys.js" as KitKeys

// The mask editor (#172, spec 14.4): a picture at full size to paint a mask on. A LargeViewDialog
// whose viewer is CompareView in `single` mode with a MaskLayer over it. It knows nothing of nodes:
// give it the picture and, if there is one, the mask to start from; it says what was saved.
//
// Its tools are the Canvas view's (#511): the strip at the start (MaskToolStrip), the options bar over the picture
// (MaskOptionsBar), the tools and the brush (MaskTools), the pointer (BrushPen, ViewToolPointer) and the keys (the registry's
// `canvas-view` commands, with the person's own bindings). A window has no layers to move and no selection, so it has no Move,
// Selection Brush or Quick Mask, and its lasso and rectangle fill the mask (Alt erases) where the Canvas view's select.
//
// `layers: true` is the paint window of the Paint node (#181) in the same frame: the pointer, brush,
// shapes, zoom, keys and undo are the same code, driving a PaintLayer (the layers drawn as the result
// will be) instead of a MaskLayer, with a layers panel at the right and a color swatch at the strip's
// foot. Its input is `paintPath` (a stored .ora, or empty), `pictureFile` (the input
// picture's file, empty for a blank canvas) and `imageSize` (the canvas, in pixels); `imageSource` is
// not used. It saves the layers as one .ora file: `saved(path)` says it, or an empty path when nothing
// is painted. A mask layer is painted white, whatever the color.
//
// Input:  imageSource (the picture), imageSize (its size in pixels, which the mask is in), maskPath
//         (the stored mask, an 8-bit gray PNG, or empty), look, and `stem` (the name the saved file
//         starts with; by default the picture's, then "-mask"). Then open().
// Output: saved(path) on OK: the mask stored in the inputs folder (`folder`, when a caller wants
//         another), or an empty path when nothing is painted (no mask); canceled() on Cancel, the
//         close button or Escape. Each open starts from `maskPath`, so a cancel drops the session.
//
// Keys: the Canvas view's: H, Z, M or R, L, B, E (X swaps), [ and ] size, Shift+[ and Shift+] hardness (Alt+drag does both),
// \ the overlay (anything but a stroke turns it on again), Alt+\ the mask alone, Ctrl+I inverts, Shift+Delete clears, Ctrl+Z and Ctrl+Shift+Z or Ctrl+Y. The wheel
// zooms, a middle drag or Space+drag pans, Home or 0 fits and 1 is 100% (the dialog's). Enter is OK; Escape drops a lasso or
// rectangle being drawn, else it is Cancel.
LargeViewDialog {
    id: root
    objectName: "maskEditor"
    name: "mask"
    tone: layers ? "sea" : "ember"

    property url imageSource
    property size imageSize: Qt.size(0, 0)
    property string maskPath
    // The paint window (see above) instead of the mask editor.
    property bool layers: false
    property string paintPath
    property string pictureFile
    property string stem: {
        const file = String(layers ? pictureFile : imageSource).split("?")[0].split("/").pop()
        const base = decodeURIComponent(file).replace(/\.[^.]*$/, "")
        return (base === "" ? (layers ? "paint" : "image") : base) + (layers ? "-paint" : "-mask")
    }
    property string folder
    onFolderChanged: { maskLayer.folder = folder; colorLayer.folder = folder }
    signal saved(string path)
    signal canceled

    property alias tool: maskTools.tool // hand, zoom, region (a rectangle), lasso, brush, eraser
    property alias brushSize: maskTools.brushSize
    property alias brushHardness: maskTools.brushHardness
    property alias brushOpacity: maskTools.brushOpacity
    property bool overlay: true // the mask's tint over the picture
    property bool maskAlone: false
    // The paint window's brush color (a mask layer ignores it).
    property color color: "#1a1a1a"
    MaskTools {
        id: maskTools
        imageSize: root.imageSize
        words: ({hand: {name: qsTr("Hand"), tip: qsTr("Hand: drag to pan; Space held does it with any tool")},
                 zoom: {name: qsTr("Zoom"), tip: qsTr("Zoom: click to zoom in, Alt+click to zoom out")},
                 region: {name: qsTr("Rectangle"), tip: qsTr("Rectangle: fill the area; Alt erases it")},
                 lasso: {name: qsTr("Lasso"), tip: qsTr("Lasso: fill an area drawn freehand; Alt erases it")},
                 brush: {name: qsTr("Brush"), tip: root.layers ? qsTr("Brush: paint the layer") : qsTr("Brush: paint the mask")},
                 eraser: {name: qsTr("Eraser"), tip: qsTr("Eraser; X swaps it with the brush")}})
    }
    // The mask editor's layer, and the paint window's; `canvasLayer` is the one in use. Both have the same calls.
    readonly property alias layer: maskLayer
    readonly property alias paintCanvas: colorLayer
    readonly property var canvasLayer: layers ? colorLayer : maskLayer
    readonly property var activeLayer: layers ? (colorLayer.layers.find(l => l.active) ?? null) : null
    readonly property alias viewer: pictureViewer
    property string error
    property bool spaceHeld: false
    property bool done: false

    zoomable: pictureViewer

    function keysOf(id) { return (App.commands.entry(id).keys ?? []).join(", ") }
    // The Canvas view's commands a mask window has: each tool's, the brush's, and what is done here.
    readonly property var commands: ({
        "canvas-view.undo": () => edit(() => canvasLayer.undo()),
        "canvas-view.redo": () => edit(() => canvasLayer.redo()),
        "canvas-view.mask-invert": () => edit(() => canvasLayer.invert()),
        "canvas-view.mask-reveal": () => edit(() => canvasLayer.clear()), // nothing painted, as on a layer mask revealed
        "canvas-view.mask-hide": () => edit(() => canvasLayer.fill()),
        "canvas-view.mask-overlay": () => overlay = !overlay,
        "canvas-view.mask-alone": () => maskAlone = !maskAlone})
    readonly property var brushCommands: ["swap", "smaller", "larger", "softer", "harder"].map(what => "canvas-view.brush-" + what)
    function runCommand(id) {
        if (commands[id])
            commands[id]()
        else
            maskTools.run(id)
    }
    // A change that is no stroke (a stroke shows while it is drawn): with the overlay off it would show nothing, so it is on again.
    function edit(change) {
        change()
        showEdit()
    }
    function showEdit() {
        if (!maskAlone && (!layers || (activeLayer && activeLayer.kind === "mask")))
            overlay = true
    }
    // The keys of those commands, as the Canvas view's dialog carries them (a modal window's keys are its own): one shortcut per
    // distinct key, made while the window is open, so the same press means the same thing on every keyboard layout. A key on two
    // commands is the person's own binding, else the first one's (two shortcuts with one key would be ambiguous: neither runs).
    readonly property var shortcutCommands: Object.keys(commands).concat(brushCommands, maskTools.strip.map(t => t.command))
    function shortcutKeys() {
        const keys = new Set()
        for (const id of shortcutCommands)
            for (const key of App.commands.entry(id).keys ?? [])
                keys.add(key)
        return Array.from(keys)
    }
    Instantiator {
        model: root.visible ? root.shortcutKeys() : []
        delegate: Shortcut {
            required property string modelData
            sequence: modelData
            enabled: !(App.commands.textFieldFocus && App.commands.belongsToTextField(modelData))
            onActivated: root.runCommand(App.commands.commandOf(modelData, root.shortcutCommands))
        }
    }
    // Escape while a shape is drawn drops the shape, wherever the focus is; else it is the dialog's, Cancel.
    Shortcut {
        sequence: "Escape"
        enabled: pen.shaping
        onActivated: pen.cancel()
    }
    function pickColor() { colorPicker.openWith(String(color)) }
    // OK: the mask (or the layers) is stored and its path said; nothing painted is no file, an empty path.
    function accept() {
        error = ""
        let path = ""
        if (!canvasLayer.empty) {
            path = canvasLayer.store(stem)
            if (path === "") {
                error = canvasLayer.lastError() !== "" ? canvasLayer.lastError()
                        : layers ? qsTr("The painting could not be saved.") : qsTr("The mask could not be saved.")
                return
            }
        }
        done = true
        saved(path)
        close()
    }
    function cancel() { close() }

    onAboutToShow: {
        done = false
        error = ""
        maskAlone = false
        overlay = true
        spaceHeld = false
        if (layers) {
            colorLayer.imageSize = imageSize
            colorLayer.reset()
            colorLayer.checker = pictureFile === ""
            if (pictureFile !== "" && !colorLayer.setPicture(pictureFile))
                error = colorLayer.lastError()
            else if (paintPath !== "" && !colorLayer.loadPaint(paintPath))
                error = colorLayer.lastError()
            else if (colorLayer.warning() !== "")
                error = colorLayer.warning()
        } else {
            maskLayer.imageSize = imageSize
            maskLayer.reset()
            if (maskPath !== "" && !maskLayer.loadMask(maskPath))
                error = maskLayer.lastError()
        }
        pictureViewer.fit()
    }
    onClosed: if (!done) canceled()
    onConfirm: accept()

    onKeyPressed: event => {
        if (event.key !== Qt.Key_Space)
            return
        if (!event.isAutoRepeat) spaceHeld = true
        event.accepted = true
    }
    onKeyReleased: event => {
        if (event.key === Qt.Key_Space && !event.isAutoRepeat)
            spaceHeld = false
    }

    // ---- the dialog's bar: Undo and Redo (the Canvas view's are in its Layers panel), what is done to the whole mask or
    // layer, one click each, then Fit, 100% and close --------------------------------------------------------------------

    tools: Row {
        spacing: root.look.unit
        ViewButton {
            objectName: "maskUndo"
            look: root.look
            glyph: "undo-2"
            tip: KitKeys.withKeys(qsTr("Undo (%1)"), root.keysOf("canvas-view.undo"))
            enabled: root.canvasLayer.canUndo
            onTapped: root.runCommand("canvas-view.undo")
        }
        ViewButton {
            objectName: "maskRedo"
            look: root.look
            glyph: "redo-2"
            tip: KitKeys.withKeys(qsTr("Redo (%1)"), root.keysOf("canvas-view.redo"))
            enabled: root.canvasLayer.canRedo
            onTapped: root.runCommand("canvas-view.redo")
        }
        Item { width: root.look.unit; height: 1 }
        ViewButton {
            objectName: "maskInvert"
            look: root.look
            glyph: "contrast"
            tip: KitKeys.withKeys(qsTr("Invert (%1)"), root.keysOf("canvas-view.mask-invert"))
            onTapped: root.runCommand("canvas-view.mask-invert")
        }
        ViewButton {
            objectName: "maskFill"
            look: root.look
            glyph: "paint-bucket"
            tip: root.layers ? qsTr("Fill the layer with the color") : qsTr("Fill the whole picture")
            onTapped: root.runCommand("canvas-view.mask-hide")
        }
        // The destructive one, apart by twice the gap, and undoable.
        Item { width: root.look.unit; height: 1 }
        ViewButton {
            objectName: "maskClear"
            look: root.look
            glyph: "trash-2"
            tip: KitKeys.withKeys(root.layers ? qsTr("Clear the layer (%1)") : qsTr("Clear the mask (%1)"), root.keysOf("canvas-view.mask-reveal"))
            danger: true
            onTapped: root.runCommand("canvas-view.mask-reveal")
        }
    }

    // ---- the tools, the picture, the mask over it and the pointer; mirrored right to left, the picture never ---------

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: root.rightToLeft
        LayoutMirroring.childrenInherit: true

        MaskOptionsBar {
            id: optionsBar
            width: parent.width
            look: root.look
            model: maskTools
            tone: root.tone
            target: root.activeLayer ? root.activeLayer.name : "" // the paint window's layer; a mask window has one mask
            targetGlyph: root.activeLayer && root.activeLayer.kind === "mask" ? "square-dashed" : "brush" // as PaintLayersPanel's
            paintable: !root.layers || colorLayer.canPaint
            overlay: root.overlay
            overlayTip: root.layers ? KitKeys.withKeys(qsTr("Show the mask layers over the picture (%1)"), root.keysOf("canvas-view.mask-overlay"))
                                    : KitKeys.withKeys(qsTr("Show the mask over the picture (%1)"), root.keysOf("canvas-view.mask-overlay"))
            alone: root.maskAlone
            aloneTip: root.layers ? KitKeys.withKeys(qsTr("Show the mask layers alone, white on black (%1)"), root.keysOf("canvas-view.mask-alone"))
                                  : KitKeys.withKeys(qsTr("Show the mask alone, white on black (%1)"), root.keysOf("canvas-view.mask-alone"))
            onOverlayToggled: root.overlay = !root.overlay
            onAloneToggled: root.maskAlone = !root.maskAlone
            onSettled: pictureViewer.forceActiveFocus()
        }
        MaskToolStrip {
            id: toolStrip
            anchors.top: boardFrame.top
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            look: root.look
            model: maskTools
            tone: root.tone
            onPicked: tool => root.tool = tool
            // The paint window's color, where Photoshop keeps its foreground color: the strip's foot. It opens the shared picker.
            Rectangle {
                id: swatch
                objectName: "paintColor"
                readonly property bool ring: swatchFocus.activeFocus && FocusInput.keyboard
                visible: root.layers
                width: 7 * root.look.unit
                height: 7 * root.look.unit
                radius: root.look.smallCorner
                color: root.color
                border.width: ring ? 2 : 1
                border.color: ring ? root.look.accent : root.look.hairlineStrong
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Brush color")
                FocusScope {
                    id: swatchFocus
                    anchors.fill: parent
                    activeFocusOnTab: swatch.visible
                    Keys.onReturnPressed: event => KitKeys.press(event, () => root.pickColor())
                    Keys.onEnterPressed: event => KitKeys.press(event, () => root.pickColor())
                    Keys.onSpacePressed: event => KitKeys.press(event, () => root.pickColor())
                }
                TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: root.pickColor() }
                HoverHandler { id: swatchHover; cursorShape: Qt.PointingHandCursor }
                ToolTip.visible: swatchHover.hovered
                ToolTip.delay: root.look.tooltipDelay
                ToolTip.text: qsTr("Brush color (opens the color picker)")
            }
        }
        Item {
            id: boardFrame
            anchors.top: optionsBar.bottom
            anchors.topMargin: root.look.unit
            anchors.bottom: parent.bottom
            anchors.left: toolStrip.right
            anchors.leftMargin: 2 * root.look.unit
            anchors.right: root.layers ? layersPanel.left : parent.right
            anchors.rightMargin: root.layers ? 2 * root.look.unit : 0

            Item {
                id: board
                anchors.fill: parent
                LayoutMirroring.enabled: false
                LayoutMirroring.childrenInherit: true
                // The board clips, not its layers: a MaskLayer or PaintLayer with `clip: true` of its own draws nothing (Qt 6.12,
                // the owner, 2026-11-25: no mask showed while painting).
                clip: true
                // The overlay, and with it off the stroke being drawn (the Canvas view's live trace).
                readonly property bool tinted: root.overlay || pen.action === "stroke"

                CompareView {
                    id: pictureViewer
                    objectName: "maskViewer"
                    anchors.fill: parent
                    look: root.look
                    mode: "single"
                    sourceA: root.layers ? "" : root.imageSource
                    sizeA: root.imageSize
                    labelA: ""
                    showSize: false // the status line under the picture says the size and the zoom
                    onActiveFocusChanged: if (!activeFocus) root.spaceHeld = false
                }
                MaskLayer {
                    id: maskLayer
                    objectName: "maskLayer"
                    anchors.fill: parent
                    visible: !root.layers && (board.tinted || root.maskAlone)
                    originX: pictureViewer.imageX
                    originY: pictureViewer.imageY
                    zoom: pictureViewer.imageScale
                    tint: Qt.alpha(root.look.accent, 0.5)
                    maskOnly: root.maskAlone
                    brushOpacity: root.brushOpacity
                }
                PaintLayer {
                    id: colorLayer
                    objectName: "paintLayer"
                    anchors.fill: parent
                    visible: root.layers
                    originX: pictureViewer.imageX
                    originY: pictureViewer.imageY
                    zoom: pictureViewer.imageScale
                    tint: Qt.alpha(root.look.accent, board.tinted ? 0.5 : 0)
                    maskOnly: root.maskAlone
                    color: root.color
                    brushOpacity: root.brushOpacity
                }

                // The pointer: the brush and the shapes (BrushPen), and Hand and Zoom (ViewToolPointer), the Canvas view's too.
                BrushPen {
                    id: pen
                    anchors.fill: parent
                    visible: maskTools.brushing || maskTools.shaping
                    look: root.look
                    viewer: pictureViewer
                    target: root.canvasLayer
                    imageSize: root.imageSize
                    tool: root.tool
                    brushSize: root.brushSize
                    brushHardness: root.brushHardness
                    spaceHeld: root.spaceHeld
                    onPressedAt: pictureViewer.forceActiveFocus()
                    onPainted: if (maskTools.shaping) root.showEdit()
                    onResize: (size, hardness) => { root.brushSize = size; root.brushHardness = hardness }
                }
                ViewToolPointer {
                    anchors.fill: parent
                    viewer: pictureViewer
                    tool: root.tool
                    zoomOut: maskTools.zoomOut
                    spaceHeld: root.spaceHeld
                }
            }
        }
        PaintLayersPanel {
            id: layersPanel
            visible: root.layers
            anchors.top: boardFrame.top
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            look: root.look
            painting: colorLayer
        }
    }
    ColorPickerPopup {
        id: colorPicker
        onPicked: c => root.color = c
    }

    // ---- the footer: the status line (zoom and size, or what is wrong), then Cancel and OK ----------------------------

    footer: Item {
        id: foot
        anchors.left: parent.left
        anchors.right: parent.right
        height: okButton.height
        Text {
            id: status
            objectName: "maskStatus"
            readonly property string warning: root.error !== "" ? root.error
                : root.layers && !colorLayer.canPaint ? qsTr("The picture is not painted on: pick a paint or mask layer.") : ""
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: parent.left
            width: Math.min(implicitWidth, foot.width - buttons.width - (copyError.visible ? copyError.width + root.look.unit : 0) - 2 * root.look.unit)
            elide: Text.ElideRight
            textFormat: Text.PlainText
            color: root.error !== "" ? root.look.error : root.look.label
            font.pixelSize: root.look.captionSize
            font.features: { "tnum": 1 }
            text: warning !== "" ? warning : qsTr("%1 · %2 × %3").arg(pictureViewer.zoomText).arg(root.imageSize.width).arg(root.imageSize.height)
        }
        KitCopyButton {
            id: copyError
            objectName: "maskErrorCopy"
            visible: root.error !== ""
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: status.right
            anchors.leftMargin: root.look.unit
            look: root.look
            copyText: root.error
        }
        KitDialogButtons {
            id: buttons
            anchors.right: parent.right
            ViewButton {
                objectName: "maskCancel"
                dialogRole: "cancel"
                look: root.look
                text: qsTr("Cancel")
                onTapped: root.cancel()
            }
            ViewButton {
                id: okButton
                objectName: "maskOk"
                look: root.look
                text: qsTr("OK")
                primary: true
                onTapped: root.accept()
            }
        }
    }
}
