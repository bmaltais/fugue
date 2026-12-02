import QtQuick
import QtQuick.Layouts
import Fugue
import "../kit"

// The panel's seed, in the shape of the form's other rows: its label at the left (`labelWidth`, the widest label of the form, so the choosers line
// up) and the mode, Random or Fixed, beside it. Random is the usual choice and sends no seed, so it is that one row. Fixed adds the App view's seed
// field (apps/AppSeedInput.qml) under the mode: the number in a recessed well, − and + to step it by one (held at the ends of the range) and a dice for
// another number. The mode and the number live in PhotoCraftPanel; this only shows them.

ColumnLayout {
    id: row
    required property PhotoCraftPanel panel
    required property CanvasLook look
    property real labelWidth: 0
    readonly property bool random: panel.seedMode === "random"
    readonly property var steps: panel.seedSteps
    readonly property bool narrow: number.width > 0 && number.width < 47 * look.unit // not room for the number, − and + and the dice on one line
    readonly property var modes: ["random", "fixed"]
    spacing: look.unit
    enabled: !panel.running && !panel.deciding

    RowLayout {
        Layout.fillWidth: true
        spacing: 2 * row.look.unit
        Text {
            horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
            Layout.preferredWidth: row.labelWidth
            text: qsTr("Seed")
            color: row.look.label
            font.pixelSize: row.look.labelSize
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }
        KitSegmented {
            objectName: "photoCraftSeedMode"
            look: row.look
            Layout.fillWidth: true
            options: [qsTr("Random"), qsTr("Fixed")]
            currentIndex: Math.max(0, row.modes.indexOf(row.panel.seedMode))
            text: qsTr("Seed mode")
            onMoved: index => row.panel.setSeedMode(row.modes[index])
        }
    }
    RowLayout {
        Layout.fillWidth: true
        visible: !row.random
        spacing: 2 * row.look.unit
        Item { Layout.preferredWidth: row.labelWidth }
        GridLayout {
            id: number
            Layout.fillWidth: true
            columns: row.narrow ? 1 : 2
            rowSpacing: row.look.unit
            columnSpacing: row.look.unit
            Rectangle {
                Layout.fillWidth: true
                Layout.minimumWidth: 16 * row.look.unit
                implicitHeight: 7 * row.look.unit
                radius: row.look.params.cornerWell * row.look.unit
                color: "transparent"
                KitWell { look: row.look; focused: input.activeFocus }
                TextInput {
                    id: input
                    objectName: "photoCraftSeed"
                    anchors { fill: parent; leftMargin: 2 * row.look.unit; rightMargin: 2 * row.look.unit }
                    verticalAlignment: TextInput.AlignVCenter
                    clip: true
                    text: row.panel.seedText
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
                    Accessible.name: qsTr("Seed")
                    onTextEdited: row.panel.setSeedText(text)
                }
            }
            RowLayout {
                spacing: row.look.unit
                KitChip {
                    objectName: "photoCraftSeedLess"
                    look: row.look
                    visible: row.steps.shown
                    text: "−"
                    tip: qsTr("Lower the seed by 1")
                    Accessible.name: tip
                    enabled: row.steps.down
                    onTapped: row.panel.stepSeed(-1)
                }
                KitChip {
                    objectName: "photoCraftSeedMore"
                    look: row.look
                    visible: row.steps.shown
                    text: "+"
                    tip: qsTr("Raise the seed by 1")
                    Accessible.name: tip
                    enabled: row.steps.up
                    onTapped: row.panel.stepSeed(1)
                }
                KitChip {
                    objectName: "photoCraftSeedRoll"
                    look: row.look
                    pill: !row.narrow
                    round: row.narrow
                    glyph: "dices"
                    tip: qsTr("A new random number")
                    onTapped: row.panel.rollSeed()
                }
            }
        }
    }
}
