pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../kit"

// The gap Tidy and Distribute leave between nodes (#839): one number in the Distribute menu, kept with the whole workflow,
// its groups included (layout.gap, so a template keeps its spacing). Enter in the field applies it; Escape closes; a number out
// of range shows in the error colour and Apply waits. Clear, or applying an empty field, takes the setting away. Either is
// one undo step of App.canvasModel. A Question is a popup, so it adds no item to the window.
Question {
    id: ask
    objectName: "arrangeGapAsk"
    heading: qsTr("Gap between nodes")

    readonly property CanvasModel model: App.canvasModel
    readonly property int minimum: 8
    readonly property int maximum: 400
    readonly property bool ready: gapField.text === "" || (Number(gapField.text) >= minimum && Number(gapField.text) <= maximum)
    property bool wasSet: false

    function answer() {
        if (!ready)
            return
        close()
        model.setArrangeGap(gapField.text === "" ? 0 : Number(gapField.text))
    }

    onOpened: {
        gapField.forceActiveFocus()
        gapField.selectAll()
    }

    Connections {
        target: ask.model
        function onArrangeGapRequested() {
            ask.wasSet = ask.model.arrangeGapIsSet()
            gapField.text = ask.wasSet ? String(Math.round(ask.model.arrangeGap())) : ""
            ask.open()
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 3 * ask.look.unit
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        RowLayout {
            spacing: 2 * ask.look.unit
            Label { textFormat: Text.PlainText; text: qsTr("Gap") }
            ThemedTextField {
                id: gapField
                objectName: "arrangeGapField"
                Layout.preferredWidth: 16 * ask.look.unit
                placeholderText: qsTr("Not set")
                inputMethodHints: Qt.ImhDigitsOnly
                validator: RegularExpressionValidator { regularExpression: /\d{0,3}/ } // empty too, which is no gap
                selectByMouse: true
                color: ask.ready ? ask.look.text : ask.look.error
                ToolTip.text: qsTr("From %1 to %2").arg(ask.minimum).arg(ask.maximum)
                ToolTip.visible: hovered
                ToolTip.delay: ask.look.tooltipDelay
                Accessible.description: ToolTip.text
                onAccepted: ask.answer()
            }
            Label { textFormat: Text.PlainText; text: qsTr("units") }
        }
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            wrapMode: Text.Wrap
            opacity: 0.7
            text: qsTr("The room Tidy and Distribute leave between nodes, in all of this workflow, its groups included. Tidy leaves at least 96 between columns. With none set, Tidy leaves 24 between rows and Distribute spreads the nodes over the room they take.")
        }
        KitDialogButtons {
            ThemedButton {
                objectName: "arrangeGapClear"
                dialogRole: "extra"
                flat: true
                visible: ask.wasSet
                text: qsTr("Clear")
                onClicked: {
                    ask.close()
                    ask.model.setArrangeGap(0)
                }
            }
            ThemedButton { dialogRole: "cancel"; text: qsTr("Cancel"); onClicked: ask.close() }
            ThemedButton {
                objectName: "arrangeGapOk"
                text: qsTr("Apply")
                highlighted: true
                enabled: ask.ready
                onClicked: ask.answer()
            }
        }
    }
}
