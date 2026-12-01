import QtQuick
import Fugue

// The words a text model writes, as they come (#837): from the top until the place is full, then their end stays in sight. Plain text
// only (they are a model's), not interactive; it is drawn again when `text` changes, which is at most ten times a second.
Item {
    id: live
    required property CanvasLook look
    property string text
    property real pixelSize: look.labelSize
    property color color: look.text
    clip: true
    Accessible.role: Accessible.StaticText
    Accessible.name: text
    Text {
        objectName: "liveWords"
        width: live.width
        y: Math.min(0, live.height - implicitHeight)
        text: live.text
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: live.color
        font.pixelSize: live.pixelSize
    }
}
