pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"

// The question a run waits on before it would take a paid service past its monthly budget, or send a job nobody can price to a service that has
// one (#403 part 4, spec 8.10): which service, what the run costs, what the month has spent. "Run anyway" lets this run go, or every run of the
// one click of Run the question is about ("These 3 runs would go past..."), for those alone (the budget stays as it is); No, Escape or closing it
// cancels them. Reads App.runs.budgetQuestion; the answer is App.runs.answerBudget. Keys alone: it opens with Cancel focused (a stray Enter
// cancels, never spends), Tab reaches Run anyway, Escape is Cancel.
Question {
    id: ask
    objectName: "budgetAsk"
    readonly property var services: App.runs ? (App.runs.budgetQuestion.services || []) : []
    readonly property string title: App.runs ? (App.runs.budgetQuestion.title || "") : ""
    readonly property string advice: App.runs ? (App.runs.budgetQuestion.advice || "") : ""
    // Open while a run waits; the answer ends the wait, which closes it (the next question, if one is queued, takes its place).
    visible: services.length > 0
    closePolicy: Popup.NoAutoClose
    onOpened: cancelButton.forceActiveFocus() // a stray Enter must never be a yes: it lands on Cancel, and Run anyway takes Enter after Tab
    onServicesChanged: if (services.length > 0) cancelButton.forceActiveFocus()
    function answer(allow) {
        App.runs.answerBudget(allow)
    }
    ColumnLayout {
        anchors.fill: parent
        Keys.onEscapePressed: ask.answer(false) // Escape is Cancel: the run is cancelled
        spacing: 3 * App.theme.look.unit
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        Label {
            textFormat: Text.PlainText
            objectName: "budgetTitle"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft // the start edge: an implicit alignment follows the words' own direction, not the window's
            font.bold: true
            text: ask.title
        }
        Repeater {
            model: ask.services
            delegate: Label {
                required property var modelData
                objectName: "budgetService"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
                textFormat: Text.PlainText
                text: modelData.text
            }
        }
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft
            text: ask.advice
        }
        // Cancel is the default, highlighted and focused: Enter never spends; Run anyway takes a deliberate press.
        KitDialogButtons {
            ThemedButton {
                id: cancelButton
                objectName: "budgetCancel"
                dialogRole: "cancel"
                text: qsTr("Cancel the run")
                highlighted: true
                onClicked: ask.answer(false)
            }
            ThemedButton {
                id: runAnywayButton
                objectName: "budgetRunAnyway"
                text: qsTr("Run anyway")
                onClicked: ask.answer(true)
            }
        }
    }
}
