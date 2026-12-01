import QtQuick

// The pointer of the two view tools, over a CompareView (#230, #511): Zoom (a click zooms in or out about the pointer, Alt does
// the other one) and Hand (its cursor only: the drag is the viewer's own pan). With any other tool, or while Space is held, it
// takes nothing. The Canvas view's and the mask windows'.
Item {
    id: pointer
    required property var viewer
    property string tool
    property bool zoomOut: false
    property bool spaceHeld: false
    property string prefix: "mask"
    MouseArea {
        objectName: pointer.prefix + "ZoomTool"
        anchors.fill: parent
        visible: pointer.tool === "zoom" && !pointer.spaceHeld
        acceptedButtons: Qt.LeftButton
        cursorShape: Qt.CrossCursor
        onClicked: mouse => {
            pointer.viewer.forceActiveFocus()
            const out = ((mouse.modifiers & Qt.AltModifier) !== 0) !== pointer.zoomOut
            pointer.viewer.zoomAt(mouse.x, mouse.y, out ? 0.8 : 1.25)
        }
    }
    Item {
        anchors.fill: parent
        visible: pointer.tool === "hand"
        HoverHandler { cursorShape: Qt.OpenHandCursor }
    }
}
