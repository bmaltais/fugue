import QtQuick
import QtQuick.Layouts
import Fugue
import "../kit"

// The panel's seed, as the App view's seed field is (apps/AppSeedInput.qml): the number in a recessed well, − and + to step it by one
// (Fixed only, held at the ends of the range), a dice for another number, and under them the mode, Random or Fixed. Random sends no
// seed: the well says "New each run". The mode and the number live in PhotoCraftPanel; this only shows them.
ColumnLayout {
    id: row
    required property PhotoCraftPanel panel
    required property CanvasLook look
    readonly property bool random: panel.seedMode === "random"
    readonly property var steps: panel.seedSteps
    readonly property bool narrow: width > 0 && width < 47 * look.unit // not room for the number, − and + and the dice on one line
    readonly property var modes: ["random", "fixed"]
    spacing: look.unit
    enabled: !panel.running

    GridLayout {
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
            opacity: row.random ? 0.6 : 1
            TextInput {
                id: input
                objectName: "photoCraftSeed"
                anchors { fill: parent; leftMargin: 2 * row.look.unit; rightMargin: 2 * row.look.unit }
                verticalAlignment: TextInput.AlignVCenter
                clip: true
                enabled: !row.random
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
            Text {
                anchors { fill: parent; leftMargin: 2 * row.look.unit; rightMargin: 2 * row.look.unit }
                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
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
                enabled: !row.random
                onTapped: row.panel.rollSeed()
            }
        }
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
