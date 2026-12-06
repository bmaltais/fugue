pragma ComponentBehavior: Bound
import QtQuick
import ".."

// A Fixed seed's − and + beside its dice (spec 6.2, docs/ui-ergonomics.md 2026-12-01): a press adds or takes away 1, one undo step each
// (WidgetEdit::stepSeed), and stops at the ends of the seed's range, where its button is dimmed and does nothing. Each has a 24 px press
// area, 2 px more above and below than the well, which is 20 px; the mark is drawn inside the well. No repeat on a hold: a number field's
// chevrons have none. Made the first time the seed is Fixed and the node is wide enough to keep its number readable (InputWidget.steppable).
Item {
    id: steps
    objectName: "seedSteps"
    required property InputWidget host
    anchors.fill: parent
    visible: host.steppable && !host.editingText
    z: 3

    component Step: Item {
        id: step
        required property InputWidget host
        required property int direction // -1 takes one away, 1 adds one
        required property string mark
        objectName: direction < 0 ? "seedLess" : "seedMore"
        readonly property bool usable: direction < 0 ? host.seedSteps.down : host.seedSteps.up
        // Before the dice's zone (its left; right to left its right): − first, + next to the dice.
        anchors.right: parent.right
        anchors.rightMargin: host.glyphZone + (direction < 0 ? 1 : 0) * host.stepSize
        y: Math.round((host.height - height) / 2)
        width: host.stepSize
        height: host.stepSize

        Rectangle {
            x: 1
            y: Math.round((step.height - height) / 2)
            width: step.width - 2
            height: step.host.height - 4
            radius: step.host.smallCorner
            color: step.host.look.selectedRow
            visible: step.usable && area.containsMouse
        }
        Text {
            textFormat: Text.PlainText
            anchors.centerIn: parent
            text: step.mark
            color: area.containsMouse && step.usable ? step.host.look.text : step.host.look.label
            opacity: step.usable ? 1 : 0.35
            font.pixelSize: step.host.labelPx
            font.weight: Font.Medium
        }
        MouseArea {
            id: area
            anchors.fill: parent
            containmentMask: CardTopMask { item: area; card: step.host.card }
            hoverEnabled: true
            preventStealing: true
            cursorShape: step.usable ? Qt.PointingHandCursor : Qt.ArrowCursor
            Accessible.role: Accessible.Button
            Accessible.name: step.direction < 0 ? qsTr("Lower %1 by 1").arg(step.host.port.label)
                                                : qsTr("Raise %1 by 1").arg(step.host.port.label)
            Accessible.onPressAction: step.press()
            onPressed: {
                step.host.keyHome = null
                step.host.giveFocusBack()
            }
            onClicked: step.press()
        }
        function press() {
            if (usable)
                host.edits.stepSeed(host.nodeId, host.name, direction)
        }
    }

    Step { host: steps.host; direction: -1; mark: "−" }
    Step { host: steps.host; direction: 1; mark: "+" }
}
