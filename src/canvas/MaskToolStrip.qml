pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit/KitKeys.js" as KitKeys

// The tool strip of every surface that paints a mask (#230, #511): the Canvas view and the mask and paint windows. A narrow
// column at the start of the picture (Photoshop's toolbar, Blender's), one 28px glyph button per tool with its name and key in
// the tooltip, the current one in the quiet marking (D7) of the surface's `tone`; it scrolls when short, never wraps. Which
// tools, in which order, is `model` (MaskTools). Children declared in it go to the strip's foot, a chunk apart (Quick Mask,
// the paint window's color, as Photoshop's). Output: `picked(tool)`; the surface sets the tool.
Flickable {
    id: strip
    required property CanvasLook look
    required property MaskTools model
    property string prefix: "mask" // the objectNames: <prefix>ToolStrip, <prefix>Tool-<tool>
    property string tone
    // The tooltips name each tool's key; off on a surface where those keys do nothing (the 3D view's face, #1110).
    property bool keyTips: true
    // The tools are listed; off, the strip is its foot only (the 3D view's face keeps its Clear while painting is off, #1110).
    property bool tools: true
    readonly property string kitTone: tone // read by the buttons (KitTone.js)
    default property alias foot: footColumn.data
    signal picked(string tool)

    objectName: prefix + "ToolStrip"
    width: 7 * look.unit
    contentHeight: column.height
    clip: true
    interactive: contentHeight > height
    boundsBehavior: Flickable.StopAtBounds
    Column {
        id: column
        spacing: strip.look.unit
        Repeater {
            model: strip.tools ? strip.model.strip : []
            delegate: Column {
                id: slot
                required property var modelData
                topPadding: modelData.gap ? 3 * strip.look.unit : 0
                ViewButton {
                    objectName: strip.prefix + "Tool-" + slot.modelData.tool
                    look: strip.look
                    glyph: slot.modelData.glyph
                    width: strip.width
                    accented: false
                    checkable: true
                    current: strip.model.tool === slot.modelData.tool
                    tip: strip.keyTips ? KitKeys.withKeys(qsTr("%1 (%2)").arg(slot.modelData.tip), (App.commands.entry(slot.modelData.command).keys ?? []).join(", "))
                                         : slot.modelData.tip
                    Accessible.name: slot.modelData.name
                    Accessible.description: tip
                    onTapped: strip.picked(slot.modelData.tool)
                }
            }
        }
        Column {
            id: footColumn
            visible: children.length > 0
            topPadding: strip.tools ? 3 * strip.look.unit : 0
            spacing: strip.look.unit
        }
    }
}
