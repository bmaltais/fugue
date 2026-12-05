import QtQuick
import QtQuick.Controls
import Fugue
import "../kit"

// A Frame's switch (spec 5.1), on the Frame's title and in a control panel: the kit's switch, on while the Frame's nodes run,
// off while they are bypassed, mixed when some are. A press asks the model: in mixed it bypasses the rest.
KitToggle {
    id: control

    required property var model  // the CanvasModel
    required property string frame
    required property var info   // CanvasModel.frameSwitches[frame]: {state, title, warning}, or undefined for a moment
    readonly property string position: info?.state ?? "none"
    // The compile check's words (a node outside the Frame would get nothing), said for the state the Frame is in.
    readonly property string warning: !info || info.warning === "" ? ""
        : position === "off" ? qsTr("While this Frame is off: %1").arg(info.warning)
                             : qsTr("If this Frame is switched off: %1").arg(info.warning)
    readonly property string hint: position === "on" ? qsTr("Bypass the nodes in this Frame")
        : position === "off" ? qsTr("Turn the nodes in this Frame back on")
        : position === "mixed" ? qsTr("Some nodes here are bypassed. Press to bypass the rest.")
                               : qsTr("There is no node here to switch off")

    checked: position === "on"
    mixed: position === "mixed"
    enabled: position !== "none"
    text: qsTr("Switch of Frame %1").arg(info?.title ?? "")
    onToggled: control.model.toggleFrameSwitch(control.frame)

    HoverHandler { id: over }
    ToolTip.visible: over.hovered
    ToolTip.delay: control.look.tooltipDelay
    ToolTip.text: warning === "" ? hint : hint + "\n" + warning
}
