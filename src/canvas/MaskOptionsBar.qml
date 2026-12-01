pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "widgets"

// The options bar of every surface that paints a mask (#230, #511): the Canvas view and the mask and paint windows. One row
// over the picture that wraps when narrow (Photoshop's options bar, Blender's tool settings), only what the current tool
// needs: the tool's name; Zoom in or out; what the brush paints (`target`, or `noTarget` when it has nothing to paint); Size,
// Hardness and Opacity; the mask's Overlay and Mask alone toggles and the menu of what is done to the whole mask
// (`operations`); for a tool that joins its result to the selection (the lasso, Object select, #238) the four modes New, Add, Subtract and Intersect,
// the one state MaskTools.selectMode that the task bar's row of a select action shows too. What only one surface has (the region's Snap, Free transform's numbers, Use selection) is declared in it and
// comes after. The tool and the brush are `model` (MaskTools); it knows nothing of the mask: `overlayToggled`, `aloneToggled`
// and `operated(value)` say what was asked.
Flow {
    id: bar
    required property CanvasLook look
    required property MaskTools model
    property string prefix: "mask" // the objectNames: <prefix>Options, <prefix>ToolName, <prefix>BrushSize, ...
    property string tone
    readonly property string kitTone: tone // read by the buttons (KitTone.js)
    property string title: model.toolName
    property bool toolOptions: true // off: only the name and the surface's own (Free transform)
    // What the brush paints: a chip, or nothing ("" with no `noTarget`: there is only the one mask). `paintable` false: the
    // brush has nothing to paint, and `noTarget` (buttons that give it something) takes the chip's place.
    property string target
    property string targetGlyph: "layers"
    property bool paintable: true
    property Component noTarget: null
    // The whole mask's controls; `hasOverlay` false leaves Overlay out.
    property bool maskOptions: true
    property bool hasOverlay: true
    property bool overlay: true
    property string overlayTip
    property bool alone: false
    property string aloneTip
    property var operations: [] // WidgetMenu entries; none: no menu (a mask window has them as buttons in its frame's bar)
    property string operationsTip
    property bool altSizes: true // Alt+drag on the picture sizes the brush
    property bool selectModes: false // the surface's lasso and Object select make a selection: the row of modes shows for them
    signal overlayToggled
    signal aloneToggled
    signal operated(var value)
    signal settled // a brush field was set: the surface takes the focus back
    readonly property real u: look.unit

    objectName: prefix + "Options"
    height: visible ? implicitHeight : 0
    spacing: u

    function openOperations() {
        const at = menuButton.mapToItem(Overlay.overlay, 0, menuButton.height)
        const menu = menuComponent.createObject(bar, {wantX: at.x, wantY: at.y, anchorWidth: 40 * u, anchorHeight: menuButton.height,
                                                      entries: bar.operations}) as WidgetMenu
        menu.picked.connect(value => bar.operated(value))
        menu.open()
    }
    Component {
        id: menuComponent
        WidgetMenu {
            id: menu
            look: bar.look
            parent: Overlay.overlay
            onClosed: menu.destroy()
        }
    }

    Text {
        objectName: bar.prefix + "ToolName"
        height: 7 * bar.u
        verticalAlignment: Text.AlignVCenter
        rightPadding: bar.u
        color: bar.look.label
        font.pixelSize: bar.look.labelSize
        text: bar.title
    }
    // Zoom: in or out with a click (Alt does the other).
    BarChunk {
        look: bar.look
        lead: false
        visible: bar.toolOptions && bar.model.tool === "zoom"
        ViewButton {
            objectName: bar.prefix + "ZoomIn"
            look: bar.look
            text: qsTr("Zoom in")
            tip: qsTr("A click zooms in; Alt+click zooms out")
            accented: false
            checkable: true
            current: !bar.model.zoomOut
            onTapped: bar.model.zoomOut = false
        }
        ViewButton {
            objectName: bar.prefix + "ZoomOut"
            look: bar.look
            text: qsTr("Zoom out")
            tip: qsTr("A click zooms out; Alt+click zooms in")
            accented: false
            checkable: true
            current: bar.model.zoomOut
            onTapped: bar.model.zoomOut = true
        }
    }
    // How a lasso's or a click's result joins the selection: the click's own modifiers (Shift adds, Alt subtracts, both intersect) override it.
    BarChunk {
        objectName: bar.prefix + "SelectModes"
        look: bar.look
        lead: false
        visible: bar.toolOptions && bar.selectModes && bar.model.joining
        Repeater {
            model: [{mode: "replace", text: qsTr("New"), tip: qsTr("The result is the selection")},
                    {mode: "add", text: qsTr("Add"), tip: qsTr("The result is added to the selection (Shift)")},
                    {mode: "subtract", text: qsTr("Subtract"), tip: qsTr("The result is taken from the selection (Alt)")},
                    {mode: "intersect", text: qsTr("Intersect"), tip: qsTr("Only what is in the selection and in the result stays selected (Shift+Alt)")}]
            delegate: ViewButton {
                required property var modelData
                objectName: bar.prefix + "SelectMode-" + modelData.mode
                look: bar.look
                text: modelData.text
                tip: modelData.tip
                accented: false
                checkable: true
                current: bar.model.selectMode === modelData.mode
                onTapped: bar.model.selectMode = modelData.mode
            }
        }
    }
    // What the brush paints.
    Rectangle {
        objectName: bar.prefix + "BrushTarget"
        visible: bar.toolOptions && bar.model.brushing && bar.paintable && bar.target !== ""
        width: targetRow.implicitWidth + 4 * bar.u
        height: 7 * bar.u
        radius: bar.look.smallCorner
        color: bar.look.selectedRow
        Accessible.role: Accessible.StaticText
        Accessible.name: targetText.text
        Row {
            id: targetRow
            anchors.centerIn: parent
            spacing: bar.u
            Glyph {
                anchors.verticalCenter: parent.verticalCenter
                look: bar.look
                name: bar.targetGlyph
                color: bar.look.text
            }
            Text {
                id: targetText
                objectName: bar.prefix + "BrushTargetText"
                anchors.verticalCenter: parent.verticalCenter
                color: bar.look.text
                font.pixelSize: bar.look.labelSize
                textFormat: Text.PlainText
                text: bar.target
            }
        }
    }
    Loader {
        active: bar.toolOptions && bar.model.brushing && !bar.paintable && bar.noTarget !== null
        visible: active
        sourceComponent: bar.noTarget
    }
    BarChunk {
        look: bar.look
        visible: bar.toolOptions && bar.model.brushing
        DragNumberField {
            objectName: bar.prefix + "BrushSize"
            width: 30 * bar.u
            look: bar.look
            label: qsTr("Size")
            tip: bar.altSizes ? qsTr("The brush's size in picture pixels ([ and ], Alt+drag on the picture)") : qsTr("The brush's size in picture pixels ([ and ])")
            value: bar.model.brushSize
            from: 1
            to: bar.model.maxBrush
            step: 1
            snap: 16
            curved: true
            wheelSteps: true
            defaultValue: 64
            format: v => qsTr("%1 px").arg(Math.round(v))
            parse: text => Number(String(text).replace("px", "").trim())
            onCommitted: v => bar.model.brushSize = v
            onFinished: bar.settled()
        }
        DragNumberField {
            objectName: bar.prefix + "BrushHardness"
            width: 30 * bar.u
            look: bar.look
            label: qsTr("Hardness")
            tip: bar.altSizes ? qsTr("How sharp the brush's edge is (Shift+[ and Shift+], Alt+drag up and down on the picture)")
                              : qsTr("How sharp the brush's edge is (Shift+[ and Shift+])")
            value: bar.model.brushHardness
            from: 0
            to: 1
            step: 0.01
            snap: 0.1
            wheelSteps: true
            defaultValue: 0.8
            format: v => qsTr("%1%").arg(Math.round(v * 100))
            parse: text => Number(String(text).replace("%", "").trim()) / 100
            onCommitted: v => bar.model.brushHardness = v
            onFinished: bar.settled()
        }
        DragNumberField {
            objectName: bar.prefix + "BrushOpacity"
            width: 30 * bar.u
            look: bar.look
            label: qsTr("Opacity")
            tip: qsTr("How much one stroke covers")
            value: bar.model.brushOpacity
            from: 0.01
            to: 1
            step: 0.01
            snap: 0.1
            wheelSteps: true
            defaultValue: 1
            format: v => qsTr("%1%").arg(Math.round(v * 100))
            parse: text => Number(String(text).replace("%", "").trim()) / 100
            onCommitted: v => bar.model.brushOpacity = v
            onFinished: bar.settled()
        }
    }
    // The whole mask.
    BarChunk {
        look: bar.look
        visible: bar.toolOptions && bar.maskOptions
        ViewButton {
            objectName: bar.prefix + "MaskOverlay"
            visible: bar.hasOverlay
            look: bar.look
            text: qsTr("Overlay")
            tip: bar.overlayTip
            accented: false
            checkable: true
            current: bar.overlay
            onTapped: bar.overlayToggled()
        }
        ViewButton {
            objectName: bar.prefix + "MaskAlone"
            look: bar.look
            text: qsTr("Mask alone")
            tip: bar.aloneTip
            accented: false
            checkable: true
            current: bar.alone
            onTapped: bar.aloneToggled()
        }
        ViewButton {
            id: menuButton
            visible: bar.operations.length > 0
            objectName: bar.prefix + "MaskMenu"
            look: bar.look
            glyph: "ellipsis"
            accented: false
            tip: bar.operationsTip
            onTapped: bar.openOperations()
        }
    }
}
