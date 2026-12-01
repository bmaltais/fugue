pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "widgets"

// How a result joins the selection (#238): New, Add, Subtract, Intersect, the one state MaskTools.selectMode. The options bar's row (the lasso, Object
// select) and the task bar's (a select action) are both this. `keys`: the surface's drags and clicks have keys for three of them, and the tips say so.
Repeater {
    id: modes
    required property CanvasLook look
    required property string prefix
    property MaskTools tools: null
    property bool keys: false
    model: [{mode: "replace", text: qsTr("New"), tip: qsTr("The result is the selection")},
            {mode: "add", text: qsTr("Add"), tip: modes.keys ? qsTr("The result is added to the selection (Shift)") : qsTr("The result is added to the selection")},
            {mode: "subtract", text: qsTr("Subtract"), tip: modes.keys ? qsTr("The result is taken from the selection (Alt)") : qsTr("The result is taken from the selection")},
            {mode: "intersect", text: qsTr("Intersect"), tip: modes.keys ? qsTr("Only what is in the selection and in the result stays selected (Shift+Alt)")
                                                                         : qsTr("Only what is in the selection and in the result stays selected")}]
    delegate: ViewButton {
        required property var modelData
        objectName: modes.prefix + "SelectMode-" + modelData.mode
        look: modes.look
        text: modelData.text
        tip: modelData.tip
        accented: false
        checkable: true
        current: modes.tools !== null && modes.tools.selectMode === modelData.mode
        onTapped: if (modes.tools !== null) modes.tools.selectMode = modelData.mode
    }
}
