import QtQuick
import QtQuick.Layouts
import Fugue
import "../kit"

// A seed as a node has it: the number in a recessed well (no Material outline, no floating label: the mode is said by the mode
// control alone) with a dice KitChip for a new number (under it when narrow), and under them the mode as a KitSegmented: Fixed (the run uses the number), Random (a new one every run, the field then shows "New each run") or Increment
// (the number, then the next after each run). The mode and the number live in AppView (setSeedMode, rollSeed, stepSeed, setValue);
// this only shows them. On Fixed, a − and a + after the number take 1 away or add 1 (held at the ends of the range, no wrap).
ColumnLayout {
    id: row
    required property var field
    required property AppView appView
    required property CanvasLook look
    property string mode: field.mode
    property var current: field.value
    readonly property bool random: mode === "random"
    // The − and + (AppView::seedSteps): {shown, down, up}, read again after each change of the number or the mode.
    property var steps: appView.seedSteps(field.key)
    spacing: look.unit
    // Not room for the number (16u), − and + (7u each), the dice (14u) and the gaps on one line (a large text size in a narrow window): the
    // buttons go under the number, the dice round. The same on every mode, so a change of it moves nothing.
    readonly property bool narrow: width > 0 && width < 47 * look.unit
    readonly property var modes: ["fixed", "random", "increment"]

    Connections {
        target: row.appView
        function onValueChanged(key) {
            if (key !== row.field.key)
                return
            row.mode = row.appView.seedMode(key)
            row.current = row.appView.valueOf(key)
            row.steps = row.appView.seedSteps(key)
        }
        function onValueTyped(key) {
            if (key === row.field.key)
                row.steps = row.appView.seedSteps(key)
        }
    }
    GridLayout {
        Layout.fillWidth: true
        columns: row.narrow ? 1 : 2
        rowSpacing: row.look.unit
        columnSpacing: row.look.unit
    Rectangle {
        id: well
        Layout.fillWidth: true
        Layout.minimumWidth: 16 * row.look.unit
        implicitHeight: 7 * row.look.unit
        radius: row.look.params.cornerWell * row.look.unit
        color: "transparent"
        KitWell { look: row.look; focused: input.activeFocus } // recessed, as every field
        opacity: row.random ? 0.6 : 1
        TextInput {
            id: input
            objectName: "appInput-" + row.field.key
            anchors { fill: parent; leftMargin: 2 * row.look.unit; rightMargin: 2 * row.look.unit }
            verticalAlignment: TextInput.AlignVCenter
            clip: true
            enabled: !row.random
            text: row.random || row.current === undefined || row.current === null ? "" : String(row.current)
            color: row.look.text
            selectionColor: row.look.accent
            selectedTextColor: row.look.accentForeground
            font.pixelSize: row.look.textSize
            font.features: { "tnum": 1 }
            inputMethodHints: Qt.ImhDigitsOnly
            validator: RegularExpressionValidator { regularExpression: /^[0-9]{0,16}$/ }
            selectByMouse: true
            activeFocusOnTab: true
            Accessible.role: Accessible.EditableText
            Accessible.name: row.field.label
            onTextEdited: {
                row.current = text
                row.appView.setValue(row.field.key, text)
            }
        }
        Text {
            textFormat: Text.PlainText
            anchors { fill: parent; leftMargin: 2 * row.look.unit; rightMargin: 2 * row.look.unit }
            verticalAlignment: Text.AlignVCenter
            visible: row.random
            text: qsTr("New each run")
            color: row.look.label
            font.pixelSize: row.look.textSize
            elide: Text.ElideRight
        }
    }
    RowLayout {
        spacing: row.look.unit
    KitChip {
        objectName: "appSeedLess-" + row.field.key
        look: row.look
        visible: row.steps.shown
        text: "−"
        tip: qsTr("Lower %1 by 1").arg(row.field.label)
        Accessible.name: tip
        enabled: row.steps.down
        onTapped: row.appView.stepSeed(row.field.key, -1)
    }
    KitChip {
        objectName: "appSeedMore-" + row.field.key
        look: row.look
        visible: row.steps.shown
        text: "+"
        tip: qsTr("Raise %1 by 1").arg(row.field.label)
        Accessible.name: tip
        enabled: row.steps.up
        onTapped: row.appView.stepSeed(row.field.key, 1)
    }
    KitChip {
        objectName: "appSeedRoll-" + row.field.key
        look: row.look
        pill: !row.narrow
        round: row.narrow
        glyph: "dices"
        tip: qsTr("A new random number")
        enabled: !row.random
        onTapped: row.appView.rollSeed(row.field.key)
    }
    }
    }
    KitSegmented {
        objectName: "appSeedMode-" + row.field.key
        look: row.look
        Layout.fillWidth: true
        options: [qsTr("Fixed"), qsTr("Random"), qsTr("Increment")]
        currentIndex: Math.max(0, row.modes.indexOf(row.mode))
        text: qsTr("%1 mode").arg(row.field.label)
        onMoved: index => row.appView.setSeedMode(row.field.key, row.modes[index])
    }
}
