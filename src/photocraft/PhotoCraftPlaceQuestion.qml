pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"

// The question a run from the PhotoCraft panel waits on (#847 slice 6): the run would go past a paid service's monthly budget, send a job nobody can price
// to a service that has one, or send the picture to a service off this computer that the person has not allowed. It is the words of the window's own
// BudgetQuestion (src/run/BudgetQuestion.qml) for a run that comes from PhotoCraft. Cancel is the default and has the focus: Enter never spends or sends,
// Tab reaches the yes, Escape is Cancel. The yes lets this run alone go (the panel adds `--over-budget` or `--allow-remote` to it).
Question {
    id: ask
    objectName: "photoCraftPlaceAsk"
    property PhotoCraftPlaces places: null
    readonly property var asked: ask.places ? ask.places.question : ({})
    readonly property var lines: ask.asked.lines ?? []
    visible: ask.lines.length > 0
    closePolicy: Popup.NoAutoClose
    // Never taller than the panel (about 290 px by default): the words scroll, the answers stay in sight.
    height: Math.min(implicitHeight, Overlay.overlay ? Overlay.overlay.height - 2 * App.theme.look.unit : implicitHeight)
    onOpened: cancelButton.forceActiveFocus() // a stray Enter must never be a yes
    onLinesChanged: if (ask.lines.length > 0) cancelButton.forceActiveFocus()
    function answer(yes) {
        if (ask.places)
            ask.places.answer(yes)
    }
    ColumnLayout {
        anchors.fill: parent
        Keys.onEscapePressed: ask.answer(false)
        spacing: 3 * App.theme.look.unit
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        Flickable {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: words.implicitHeight
            contentHeight: words.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ColumnLayout {
                id: words
                width: parent.width
                spacing: 3 * App.theme.look.unit
                Label {
                    textFormat: Text.PlainText
                    objectName: "photoCraftPlaceAskTitle"
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignLeft
                    font.bold: true
                    text: ask.asked.title ?? ""
                }
                Repeater {
                    model: ask.lines
                    delegate: Label {
                        required property var modelData
                        objectName: "photoCraftPlaceAskLine"
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        horizontalAlignment: Text.AlignLeft
                        textFormat: Text.PlainText
                        text: modelData
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignLeft
                    text: ask.asked.advice ?? ""
                }
            }
        }
        KitDialogButtons {
            ThemedButton {
                id: cancelButton
                objectName: "photoCraftPlaceAskCancel"
                dialogRole: "cancel"
                text: qsTr("Cancel the run")
                highlighted: true
                onClicked: ask.answer(false)
            }
            ThemedButton {
                objectName: "photoCraftPlaceAskYes"
                text: ask.asked.yes ?? ""
                onClicked: ask.answer(true)
            }
        }
    }
}
