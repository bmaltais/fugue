import QtQuick
import Fugue

// Node, Frame and control panel coloring, the color picker's first caller (#52): node.color.custom opens it on
// the color the selection, the Frame or the panel has now (else the last one used, else the accent), and
// what is picked becomes their layout color, one undo step.
Item {
    id: root

    // What the picked color goes to: the command's target (applyLayoutColor), empty for the selected nodes.
    property var target: ({})

    ColorPickerPopup {
        id: popup
        onPicked: color => App.layoutColors.apply(color, root.target)
    }
    readonly property alias popup: popup

    Connections {
        target: App.canvasModel
        function onColorPickRequested(target) {
            if (!App.colorHistory || !App.layoutColors)
                return
            root.target = target
            popup.openWith(App.layoutColors.current(target) || App.colorHistory.recent[0]
                           || App.colorHistory.normalize(String(App.theme.accent)) || "#ff8800")
        }
    }
}
