import QtQuick
import Fugue
import "../kit"

// Where a node runs (#405, spec 8.3), on its card: a KitChip above the card's top right that is also its control. Its glyph says the kind of
// place (`monitor` this machine, `server` a paired host, `cloud` a service or a pod), a pinned one shows the pin glyph instead and the quiet
// marking (`current`), and its text is the target: the instance's name, "This computer", or "Automatic" when the node goes where Automatic
// puts it. A press opens the menu of the targets that can run this node's kind (FugueCanvas.openRunOn), so a person can pin it or follow the
// workflow again. The tooltip says what the choice means, and for a pinned node whose neighbours run elsewhere, that data between targets is
// uploaded or downloaded on every run.
KitChip {
    id: badge
    objectName: "runOnBadge"
    required property string nodeId
    // App.runOn.badgeFor(): {placeable, text, target, kind, state, pinned}.
    required property var info
    property string note: ""
    // The service off this machine the node's work is sent to ("<service> (<host>)", 8.2, #404): the chip says it, once, in its tooltip.
    property string routedTo: ""
    readonly property bool unwell: info.state === "not_running" || info.state === "not_answering"

    glyph: info.pinned === true ? "pin" : info.kind === "host" ? "server" : info.kind === "cloud" ? "cloud" : "monitor"
    text: info.target ? App.runOn.targetText(info.target) : routedTo !== "" ? routedTo : qsTr("Automatic")
    current: info.pinned === true
    maxTextWidth: 18 * look.unit
    tip: (info.pinned === true ? qsTr("Pinned to %1: this node always runs there.").arg(App.runOn.targetText(info.target))
          : info.inherited === true ? qsTr("Its group is pinned to %1: this node runs there.").arg(App.runOn.targetText(info.target))
          : info.target ? qsTr("Follows the workflow: it runs on %1.").arg(App.runOn.targetText(info.target))
          : qsTr("Runs wherever Automatic puts it."))
         + (unwell ? " " + (info.state === "not_running" ? qsTr("It is not running.") : qsTr("It is not answering.")) : "")
         + (routedTo !== "" ? " " + qsTr("Its inputs are sent to %1.").arg(routedTo) : "")
         + " " + qsTr("Press to choose where this node runs.")
         + (note !== "" ? "\n" + note : "")
    Accessible.name: qsTr("Runs on %1").arg(text)
    onHoveredChanged: note = hovered && info.pinned === true ? App.runOn.mixNote(nodeId) : ""
}
