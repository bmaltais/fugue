pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit"

// The row a node shows when the run ended at it, waiting for you (spec 9.10, #784): what it asks ("Click the ones to keep", "2 of 4
// picked", "Waiting for you") at the left and the Continue chip at the right, the chip 7u tall in a row of 8u (docs/ui-ergonomics.md). It
// knows nothing of runs: give it the node's `action` ({text, label, enabled}) and it says `continued` when the chip is pressed while it is
// enabled. A chip that cannot act yet is dimmed and its tip says what is missing.
Item {
    id: row
    required property CanvasLook look
    property var action: ({})
    signal continued

    readonly property bool ready: action.enabled === true

    Text {
        objectName: "waitingText"
        anchors.left: parent.left
        anchors.right: go.left
        anchors.rightMargin: row.look.unit
        anchors.verticalCenter: parent.verticalCenter
        text: row.action.text ?? ""
        textFormat: Text.PlainText
        elide: Text.ElideRight
        color: row.look.label
        font.pixelSize: row.look.captionSize
        font.features: { "tnum": 1 }
    }
    KitChip {
        id: go
        objectName: "continueButton"
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        look: row.look
        text: row.action.label ?? ""
        glyph: "play"
        bordered: true
        current: row.ready // the quiet selection fill while it can act, so it reads as enabled on a light theme too (the accent stays the surface's one primary)
        dimmed: !row.ready
        tip: row.ready ? qsTr("Run the rest of the workflow with this") : qsTr("Pick at least one picture first")
        onTapped: if (row.ready) row.continued()
    }
}
