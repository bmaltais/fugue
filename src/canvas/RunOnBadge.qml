import QtQuick
import QtQuick.Controls
import Fugue
import "../kit/KitKeys.js" as KitKeys

// Where a node runs (#405, spec 8.3), as a mark in its header's meta row (docs/ui-ergonomics.md 2026-11-28 "Run on from the node's header"): the
// kind's glyph, `monitor` this computer, `server` a paired host, `cloud` a RunPod pod or a service (never `pin`: that means Pin in place). It
// is on every node a provider serves, and follows the workflow's default as a quiet glyph in the label ink; a node set to run elsewhere (or a node the default cannot run) has a quiet
// `current` pill and the text ink. A node whose group gives its pin is a follower, its tooltip says "From the group: RunPod".
// It is the control too: a press, or Enter or Space with the focus on it, opens the menu of the targets that can run the node's kind
// (FugueCanvas.openRunOn). The hit area is 24 px whatever the mark's size; the layout sees only the mark.
Item {
    id: badge
    objectName: "runOnBadge"
    required property CanvasLook look
    required property string nodeId
    // App.runOn.badgeFor(): {placeable, text, target, kind, state, pinned, inherited, differs, source, billed}.
    required property var info
    property string note: ""
    // The service off this machine the node's work is sent to ("<service> (<host>)", 8.2, #404): said once, in the tooltip.
    property string routedTo: ""
    readonly property bool unwell: info.state === "not_running" || info.state === "not_answering"
    readonly property bool differs: info.differs === true
    readonly property string glyph: info.kind === "host" ? "server" : info.kind === "cloud" || (!info.target && routedTo !== "") ? "cloud" : "monitor"
    readonly property string targetName: info.target ? App.runOn.targetText(info.target) : routedTo !== "" ? routedTo : qsTr("This computer")
    readonly property string tip: (info.source === "pin" ? qsTr("Pinned to %1: this node always runs there.").arg(targetName)
          : info.source === "group" ? qsTr("From the group: %1").arg(targetName)
          : info.source === "model" ? qsTr("Runs on %1, where its model is.").arg(targetName)
          : differs ? qsTr("Runs on %1: the workflow default cannot run it.").arg(targetName)
          : targetName === qsTr("This computer") ? qsTr("Runs on this computer (the workflow default).")
          : qsTr("Runs on %1, the workflow default.").arg(targetName))
         + (unwell ? " " + (info.state === "not_running" ? qsTr("It is not running: press to start it (it asks first).") : qsTr("It is not answering.")) : "")
         + (routedTo !== "" ? " " + qsTr("Its inputs are sent to %1.").arg(routedTo) : "")
         + " " + (info.source === "default" && !differs && !info.target ? qsTr("Click to choose another place.") : qsTr("Press to choose where this node runs."))
         + (note !== "" ? "\n" + note : "")
    signal tapped

    width: differs ? mark.implicitWidth + 2 * pad : mark.implicitWidth
    height: differs ? mark.implicitHeight + 2 * pad : mark.implicitHeight
    readonly property real pad: Math.round(look.unit / 2)

    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: info.source === "pin" ? qsTr("Runs on %1, pinned").arg(targetName)
                     : info.source === "group" ? qsTr("Runs on %1, from its group").arg(targetName)
                     : differs ? qsTr("Runs on %1, set apart from the default").arg(targetName)
                     : qsTr("Runs on %1, the workflow default").arg(targetName)
    Accessible.description: tip
    Accessible.onPressAction: badge.tapped()
    Keys.onReturnPressed: event => KitKeys.press(event, () => badge.tapped())
    Keys.onEnterPressed: event => KitKeys.press(event, () => badge.tapped())
    Keys.onSpacePressed: event => KitKeys.press(event, () => badge.tapped())
    onActiveFocusChanged: if (!activeFocus) note = ""

    Rectangle {
        anchors.fill: parent
        visible: badge.differs
        radius: height / 2
        color: badge.look.selectedRow
        border.width: 1
        border.color: badge.look.hairlineStrong
    }
    Glyph {
        id: mark
        anchors.centerIn: parent
        look: badge.look
        name: badge.glyph
        color: badge.differs || badge.unwell ? (badge.unwell ? badge.look.error : badge.look.text) : badge.look.label
    }
    Rectangle {
        anchors.fill: parent
        anchors.margins: -2
        visible: badge.activeFocus && FocusInput.keyboard
        color: "transparent"
        radius: height / 2
        border.width: 2
        border.color: badge.look.accent
    }
    // A 24 px hit area around the mark, as far outside it as needed.
    MouseArea {
        anchors.centerIn: parent
        width: Math.max(parent.width, 24)
        height: Math.max(parent.height, 24)
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: badge.tapped()
        onContainsMouseChanged: badge.note = containsMouse && badge.info.source === "pin" ? App.runOn.mixNote(badge.nodeId) : ""
        ToolTip.visible: containsMouse
        ToolTip.delay: badge.look.tooltipDelay
        ToolTip.text: badge.tip
    }
}
