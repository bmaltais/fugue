import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import ".."
import "../../kit"

// The question before a catalog model is fetched (#134): what it is, its license, its size, where it comes from and where it
// will go. Nothing is fetched until Download, which says `confirmed(id)`. `info` is a model catalog row as
// WidgetEdit::catalogInfo and AppModels::catalogInfo give it. Made on each use; it destroys itself when it closes.
Question {
    id: ask
    objectName: "downloadAsk"
    required property var info
    signal confirmed(string id)
    onClosed: ask.destroy()
    ColumnLayout {
        anchors.fill: parent
        spacing: 3 * ask.look.unit
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            objectName: "downloadAskTitle"
            text: qsTr("Download %1?").arg(ask.info.title)
            font.bold: true
            wrapMode: Text.Wrap
        }
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            visible: ask.info.description !== ""
            text: ask.info.description
            color: ask.look.label
            wrapMode: Text.Wrap
        }
        GridLayout {
            Layout.fillWidth: true
            columns: 2
            columnSpacing: 3 * ask.look.unit
            rowSpacing: ask.look.unit
            Label { textFormat: Text.PlainText; text: qsTr("License"); color: ask.look.label }
            Label {
                textFormat: Text.PlainText
                objectName: "downloadAskLicense"
                horizontalAlignment: Text.AlignLeft
                Layout.fillWidth: true
                text: ask.info.licenseLine
                // Not for commercial use is the one thing to notice: the error color, and the words stay.
                color: ask.info.commercial ? ask.look.text : ask.look.error
                wrapMode: Text.Wrap
            }
            Label { textFormat: Text.PlainText; text: qsTr("Made by"); color: ask.look.label; visible: ask.info.author !== "" }
            Label { textFormat: Text.PlainText; text: ask.info.author; Layout.fillWidth: true; wrapMode: Text.Wrap; visible: ask.info.author !== "" ; horizontalAlignment: Text.AlignLeft }
            Label { textFormat: Text.PlainText; text: qsTr("Size"); color: ask.look.label }
            Label { textFormat: Text.PlainText; objectName: "downloadAskSize"; text: ask.info.sizeText }
            Label { textFormat: Text.PlainText; text: qsTr("From"); color: ask.look.label }
            Label { textFormat: Text.PlainText; objectName: "downloadAskHost"; text: ask.info.host; Layout.fillWidth: true; elide: Text.ElideMiddle ; horizontalAlignment: Text.AlignLeft }
            Label { textFormat: Text.PlainText; text: qsTr("Saved in"); color: ask.look.label }
            Label { textFormat: Text.PlainText; objectName: "downloadAskFolder"; text: ask.info.folder; Layout.fillWidth: true; wrapMode: Text.WrapAnywhere ; horizontalAlignment: Text.AlignLeft }
        }
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            text: qsTr("The file is kept only if its SHA-256 is the one Fugue lists for it.")
            color: ask.look.label
            font.pixelSize: ask.look.captionSize
            wrapMode: Text.Wrap
        }
        KitDialogButtons {
            ThemedButton {
                objectName: "downloadAskLicenseLink"
                dialogRole: "extra"
                flat: true
                // The catalog is community-contributed: only a plain web address is offered, and the tip shows what opens.
                visible: WebLink.isWeb(ask.info.licenseUrl)
                text: qsTr("Read the license")
                ToolTip.visible: hovered
                ToolTip.delay: ask.look.tooltipDelay
                ToolTip.text: qsTr("Open %1 in the browser").arg(WebLink.address(ask.info.licenseUrl))
                onClicked: WebLink.open(ask.info.licenseUrl)
            }
            ThemedButton { objectName: "downloadAskCancel"; dialogRole: "cancel"; text: qsTr("Cancel"); onClicked: ask.close() }
            ThemedButton {
                objectName: "downloadAskOk"
                text: qsTr("Download")
                highlighted: true
                onClicked: {
                    ask.confirmed(ask.info.id)
                    ask.close()
                }
            }
        }
    }
}
