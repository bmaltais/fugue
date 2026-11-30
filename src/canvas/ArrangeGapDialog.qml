pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../kit"

// The gap Tidy and Distribute leave between nodes (#839): one number in the Distribute menu, kept with the workflow
// (layout.gap, so a template keeps its spacing). Enter in the field applies it; Escape closes; a number out of range
// shows in the error colour and Apply waits. Applying is one undo step of App.canvasModel. A Question is a popup, so
// it adds no item to the window.
Question {
    id: ask
    objectName: "arrangeGapAsk"
    heading: qsTr("Gap between nodes")

    readonly property CanvasModel model: App.canvasModel
    readonly property int minimum: 8
    readonly property int maximum: 400
    readonly property bool ready: gapField.acceptableInput && Number(gapField.text) >= minimum

    function answer() {
        if (!ready)
            return
        close()
        model.setArrangeGap(Number(gapField.text))
    }

    onOpened: {
        gapField.forceActiveFocus()
        gapField.selectAll()
    }

    Connections {
        target: ask.model
        function onArrangeGapRequested() {
            gapField.text = String(Math.round(ask.model.arrangeGap()))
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
            Label { text: qsTr("Gap") }
            ThemedTextField {
                id: gapField
                objectName: "arrangeGapField"
                Layout.preferredWidth: 16 * ask.look.unit
                inputMethodHints: Qt.ImhDigitsOnly
                validator: IntValidator { bottom: 0; top: ask.maximum }
                selectByMouse: true
                color: ask.ready ? ask.look.text : ask.look.error
                ToolTip.text: qsTr("From %1 to %2").arg(ask.minimum).arg(ask.maximum)
                ToolTip.visible: hovered
                ToolTip.delay: ask.look.tooltipDelay
                Accessible.description: ToolTip.text
                onAccepted: ask.answer()
            }
            Label { text: qsTr("units") }
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            opacity: 0.7
            text: qsTr("The room Tidy and Distribute leave between nodes. It is kept with this workflow.")
        }
        KitDialogButtons {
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
