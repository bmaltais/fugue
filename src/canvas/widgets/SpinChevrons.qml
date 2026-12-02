import QtQuick
import ".."

// A spin widget's ‹ › at the ends of its well while the pointer is over it (canvas-look 4.4):
// a click there steps the value. Made on the first hover.
Item {
    id: chevrons
    required property InputWidget host
    required property MouseArea mouse
    anchors.fill: parent
    visible: mouse.containsMouse && !host.editingText
    z: 1

    // The step down at the start edge, the step up at the end; right to left the arrows turn to point outward too.
    Glyph {
        anchors.left: parent.left
        anchors.leftMargin: 2
        anchors.verticalCenter: parent.verticalCenter
        name: chevrons.host.mirrored ? "chevron-right" : "chevron-left"
        look: chevrons.host.look
        color: chevrons.host.look.label
        font.pixelSize: 12
    }
    Glyph {
        anchors.right: parent.right
        anchors.rightMargin: 2
        anchors.verticalCenter: parent.verticalCenter
        name: chevrons.host.mirrored ? "chevron-left" : "chevron-right"
        look: chevrons.host.look
        color: chevrons.host.look.label
        font.pixelSize: 12
    }
}
