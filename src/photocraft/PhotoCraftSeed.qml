import QtQuick
import QtQuick.Layouts
import Fugue

// The panel's seed, in the shape of the form's other rows and in PhotoCraft's look: its label in the label column and the mode, Random or Fixed,
// beside it. Random is the usual choice and sends no seed, so it is that one row. Fixed adds a row under the mode: the number in a field, − and +
// to step it by one (held at the ends of the range) and a dice for another number. The mode and the number live in PhotoCraftPanel; this only
// shows them.
ColumnLayout {
    id: row
    required property PhotoCraftPanel panel
    required property PhotoCraftTheme craft
    property real labelWidth: 88
    readonly property bool random: panel.seedMode === "random"
    readonly property var steps: panel.seedSteps
    readonly property var modes: ["random", "fixed"]
    readonly property var c: craft.colors
    readonly property var s: craft.sizes
    spacing: s.gapStack
    enabled: !panel.running && !panel.deciding

    RowLayout {
        Layout.fillWidth: true
        spacing: 0
        PhotoCraftLabel { craft: row.craft; text: qsTr("Seed"); column: row.labelWidth }
        PhotoCraftSegmented {
            objectName: "photoCraftSeedMode"
            craft: row.craft
            Layout.fillWidth: true
            options: [qsTr("Random"), qsTr("Fixed")]
            currentIndex: Math.max(0, row.modes.indexOf(row.panel.seedMode))
            text: qsTr("Seed mode")
            onMoved: index => row.panel.setSeedMode(row.modes[index])
        }
    }
    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: row.labelWidth
        visible: !row.random
        spacing: row.s.gapInline
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: row.s.control
            radius: row.s.radiusControl
            color: row.enabled ? row.c.surfaceSunken : row.c.stateDisabledFill
            border.width: input.activeFocus ? row.s.strokeFocus : 1
            border.color: input.activeFocus ? row.c.lineFocus : row.enabled ? row.c.lineControlEdge : row.c.lineDivider
            TextInput {
                id: input
                objectName: "photoCraftSeed"
                anchors { fill: parent; leftMargin: row.s.padControl; rightMargin: row.s.padControl }
                verticalAlignment: TextInput.AlignVCenter
                clip: true
                text: row.panel.seedText
                color: row.enabled ? row.c.textNormal : row.c.textDisabled
                selectionColor: row.c.stateTextSelection
                selectedTextColor: row.c.textNormal
                font.family: row.craft.font
                font.pixelSize: Math.round(row.s.monoSize)
                font.features: { "tnum": 1 }
                inputMethodHints: Qt.ImhDigitsOnly
                validator: RegularExpressionValidator { regularExpression: /^[0-9]{0,16}$/ }
                selectByMouse: true
                activeFocusOnTab: true
                Accessible.role: Accessible.EditableText
                Accessible.name: qsTr("Seed")
                onTextEdited: row.panel.setSeedText(text)
            }
        }
        PhotoCraftButton {
            objectName: "photoCraftSeedLess"
            craft: row.craft
            Layout.preferredWidth: row.s.button // square, so the number keeps the room
            visible: row.steps.shown
            kind: "ghost"
            text: "−"
            tip: qsTr("Lower the seed by 1")
            enabled: row.steps.down
            onTapped: row.panel.stepSeed(-1)
        }
        PhotoCraftButton {
            objectName: "photoCraftSeedMore"
            craft: row.craft
            Layout.preferredWidth: row.s.button // square, so the number keeps the room
            visible: row.steps.shown
            kind: "ghost"
            text: "+"
            tip: qsTr("Raise the seed by 1")
            enabled: row.steps.up
            onTapped: row.panel.stepSeed(1)
        }
        PhotoCraftButton {
            objectName: "photoCraftSeedRoll"
            craft: row.craft
            kind: "icon"
            glyph: "dices"
            tip: qsTr("A new random number")
            onTapped: row.panel.rollSeed()
        }
    }
}
