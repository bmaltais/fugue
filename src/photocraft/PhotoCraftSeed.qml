import QtQuick
import QtQuick.Layouts
import Fugue

// The panel's seed, one row under Options (spec 4.2): its label in the label column, a mono number field and a dice. Empty is random (a new seed
// each run, none sent; the field says Random), a number is the seed that is sent. Up and Down in the field step it by one, the × inside empties
// it, the dice puts a new random number in it. The number lives in PhotoCraftPanel; this only shows it.
RowLayout {
    id: row
    required property PhotoCraftPanel panel
    required property PhotoCraftTheme craft
    property real labelWidth: 88
    readonly property var c: craft.colors
    readonly property var s: craft.sizes
    spacing: 0
    enabled: !panel.running && !panel.deciding

    PhotoCraftLabel { craft: row.craft; text: qsTr("Seed"); column: row.labelWidth }
    Rectangle {
        Layout.fillWidth: true
        Layout.rightMargin: row.s.gapItem
        implicitHeight: row.s.control
        radius: row.s.radiusControl
        color: row.enabled ? row.c.surfaceSunken : row.c.stateDisabledFill
        border.width: input.activeFocus ? row.s.strokeFocus : 1
        border.color: input.activeFocus ? row.c.lineFocus : row.enabled ? row.c.lineControlEdge : row.c.lineDivider
        TextInput {
            id: input
            objectName: "photoCraftSeed"
            anchors { left: parent.left; right: clear.left; leftMargin: row.s.padControl; top: parent.top; bottom: parent.bottom }
            verticalAlignment: TextInput.AlignVCenter
            clip: true
            text: row.panel.seedText
            color: row.enabled ? row.c.textNormal : row.c.textDisabled
            selectionColor: row.c.stateTextSelection
            selectedTextColor: row.c.textNormal
            font.family: "monospace" // the system's mono face, as the rest of Fugue's mono text
            font.pixelSize: Math.round(row.s.monoSize)
            inputMethodHints: Qt.ImhDigitsOnly
            validator: RegularExpressionValidator { regularExpression: /^[0-9]{0,16}$/ }
            selectByMouse: true
            activeFocusOnTab: true
            Accessible.role: Accessible.EditableText
            Accessible.name: qsTr("Seed")
            Accessible.description: text === "" ? qsTr("Random") : ""
            onTextEdited: row.panel.setSeedText(text)
            Keys.onUpPressed: row.panel.stepSeed(1)
            Keys.onDownPressed: row.panel.stepSeed(-1)
            // The panel's number wins whenever it changes (the dice, a step, a clear): the field never keeps a stale one.
            Connections {
                target: row.panel
                function onChanged() {
                    if (input.text !== row.panel.seedText)
                        input.text = row.panel.seedText
                }
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: input.text === ""
                text: qsTr("Random")
                font.family: row.craft.font
                font.pixelSize: Math.round(row.s.bodySize)
                color: row.c.textFaint
                textFormat: Text.PlainText
            }
        }
        PhotoCraftButton {
            id: clear
            objectName: "photoCraftSeedClear"
            craft: row.craft
            anchors { right: parent.right; verticalCenter: parent.verticalCenter }
            visible: input.text !== ""
            width: visible ? row.s.control : 0
            height: row.s.control
            kind: "icon"
            glyph: "x"
            tip: qsTr("Random: a new seed each run")
            onTapped: row.panel.setSeedText("")
        }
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
