import QtQuick
import Fugue

// Where the link under the pointer or under the keys goes, in a small pill (docs/canvas-look.md 10): a web address in full as it opens (the host in
// ASCII), a node or a Frame by its name. `info` is NoteText's. It shows only while there is a link to describe; a link to nothing is in the error colour.
Rectangle {
    id: tip
    required property CanvasLook look // App.theme.look
    property var info: ({})
    property string textName: "noteLinkTipText"
    property real maxWidth: 80 * look.unit

    visible: info.tip !== undefined && info.tip !== ""
    width: Math.min(words.implicitWidth + 4 * look.unit, maxWidth)
    height: words.implicitHeight + 2 * look.unit
    radius: look.smallCorner
    color: look.popup
    border.width: 1
    border.color: look.hairline
    Text {
        id: words
        objectName: tip.textName
        anchors.centerIn: parent
        width: parent.width - 4 * tip.look.unit
        text: tip.info.tip ?? ""
        elide: Text.ElideMiddle
        textFormat: Text.PlainText
        color: tip.info.exists === false ? tip.look.error : tip.look.text
        font.pixelSize: tip.look.captionSize
    }
}
