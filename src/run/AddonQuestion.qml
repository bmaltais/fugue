pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"

// The question a running run asks when a node needs the ONNX CUDA add-on of a host and the add-on did not install (#997): the size and the time of
// the install. Yes installs it in the background and the node goes on when it is there; No fails that node plainly (no silent CPU fallback). The
// run keeps going meanwhile. Reads App.runs.addonQuestion; the answer is App.runs.answerAddon. Keys alone: it opens with "Not now" focused (a
// stray Enter never starts a 1.2 GB download), Tab reaches Install, Escape is Not now.
Question {
    id: ask
    objectName: "addonAsk"
    readonly property string text: App.runs ? (App.runs.addonQuestion.text || "") : ""
    visible: text.length > 0
    closePolicy: Popup.NoAutoClose
    onOpened: notNowButton.forceActiveFocus()
    onTextChanged: if (text.length > 0) notNowButton.forceActiveFocus()
    function answer(allow) {
        App.runs.answerAddon(allow)
    }
    ColumnLayout {
        anchors.fill: parent
        Keys.onEscapePressed: ask.answer(false)
        spacing: 3 * App.theme.look.unit
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        Label {
            textFormat: Text.PlainText
            objectName: "addonTitle"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft
            font.bold: true
            text: qsTr("Install the ONNX CUDA add-on?")
        }
        Label {
            textFormat: Text.PlainText
            objectName: "addonText"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft
            text: ask.text
        }
        KitDialogButtons {
            ThemedButton {
                id: notNowButton
                objectName: "addonNotNow"
                dialogRole: "cancel"
                text: qsTr("Not now")
                highlighted: true
                onClicked: ask.answer(false)
            }
            ThemedButton {
                objectName: "addonInstall"
                text: qsTr("Install")
                onClicked: ask.answer(true)
            }
        }
    }
}
