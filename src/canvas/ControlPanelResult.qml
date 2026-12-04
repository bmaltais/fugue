pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// A node's result in a control panel (ControlPanelItem.qml, spec 4.5.2): what the node card's slot shows, live
// (CanvasModel::resultPreview). A picture is the card's own Thumbnail, its aspect kept and its height bounded; a text is the same
// Thumbnail's words, and what does not fit scrolls (over a panel the wheel reaches nothing else, so nothing need be selected); a
// video or a sound is a bar for its player; a list has its strip under it. Anything else is words in a bordered box. A double
// click opens what one on the card opens.
Item {
    id: root

    required property var canvasView // the FugueCanvas
    required property string nodeId
    required property var preview    // CanvasModel::resultPreview
    required property bool full      // the readable zoom: below it a picture alone is drawn, with no words or chips
    readonly property CanvasLook look: canvasView.look
    readonly property real u: look.unit
    readonly property string kind: preview.kind
    readonly property bool shown: kind === "picture" || kind === "text" || kind === "media"
    readonly property bool listed: preview.items.length >= 2
    readonly property bool running: preview.state === "running"
    readonly property bool failed: preview.state === "error"
    // The card's slot is as wide as its node and `aspect` times as high; here between 12u and 60u.
    readonly property real slotHeight: preview.aspect > 0 ? Math.max(12 * u, Math.min(60 * u, Math.round(width * preview.aspect))) : 0
    readonly property string message: kind === "hidden" ? qsTr("The node hides its picture.")
                                    : kind === "viewport" ? qsTr("The 3D view is on the node.")
                                    : running ? qsTr("Running…")
                                    : failed ? qsTr("The node failed.")
                                    : preview.text !== "" ? preview.text : qsTr("No result yet")

    signal pressed(Item from, real x, real y, int button)
    signal activated

    // The strip's room is kept at every zoom, so the panel keeps its size.
    implicitHeight: box.height + (listed ? 7 * u : 0)

    Item {
        id: box
        objectName: "controlPanelResultBox"
        // The corner of the Thumbnail beside it (Compact), for every state alike.
        readonly property real corner: Math.min(root.look.params.cornerWell * root.u, 0.2 * Math.min(width, height))
        width: root.width
        height: root.shown ? Math.max(12 * root.u, root.slotHeight)
                           : Math.max(8 * root.u, root.slotHeight, words.implicitHeight + 4 * root.u)
        // Under what is drawn: a text's scroll bar takes its own presses and wheel.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onPressed: mouse => root.pressed(this, mouse.x, mouse.y, mouse.button)
            onDoubleClicked: mouse => {
                if (mouse.button === Qt.LeftButton)
                    root.activated()
            }
        }
        Loader {
            anchors.fill: parent
            active: root.kind === "picture" || root.kind === "text"
            sourceComponent: root.preview.framed ? cropped : plain
        }
        Component {
            id: plain
            Thumbnail {
                objectName: "controlPanelThumbnail"
                textOwnWheel: true
                source: root.preview.thumbnail
                info: root.preview.info
                file: root.preview.file
                text: root.preview.text
                look: root.look
                full: root.full
                compact: true
                opacity: root.preview.dim ? 0.5 : 1
            }
        }
        Component {
            id: cropped
            CropThumbnail {
                objectName: "controlPanelThumbnail"
                canvasModel: root.canvasView.model
                nodeId: root.nodeId
                kept: root.preview.crop.width > 0 ? root.preview.crop : null
                source: root.preview.thumbnail
                info: root.preview.info
                look: root.look
                full: root.full
                compact: true
                opacity: root.preview.dim ? 0.5 : 1
            }
        }
        // A video or a sound: its words, as on the card before its player is made; the large view plays it.
        Rectangle {
            visible: root.full && root.kind === "media"
            anchors.fill: parent
            radius: box.corner
            color: root.look.well
            border.width: 1
            border.color: root.look.hairlineStrong
            Column {
                anchors.centerIn: parent
                width: parent.width - 4 * root.u
                spacing: root.u
                Glyph {
                    anchors.horizontalCenter: parent.horizontalCenter
                    look: root.look
                    name: "play"
                    color: root.look.text
                    font.pixelSize: 20
                }
                Text {
                    objectName: "controlPanelMedia"
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideMiddle
                    text: root.preview.file || root.preview.text
                    textFormat: Text.PlainText
                    color: root.look.label
                    font.pixelSize: root.look.captionSize
                }
            }
        }
        // Nothing to show: said in words, in a box with an edge that reads on a light theme too.
        Rectangle {
            visible: root.full && !root.shown
            anchors.fill: parent
            radius: box.corner
            color: root.look.well
            border.width: 1
            border.color: root.failed ? root.look.error : root.look.hairlineStrong
            Column {
                anchors.centerIn: parent
                width: parent.width - 4 * root.u
                spacing: root.u
                Glyph {
                    visible: root.failed && !root.running
                    anchors.horizontalCenter: parent.horizontalCenter
                    look: root.look
                    name: "triangle-alert"
                    color: root.look.error
                }
                Text {
                    id: words
                    objectName: "controlPanelResultNote"
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    maximumLineCount: 6
                    elide: Text.ElideRight
                    text: root.message
                    textFormat: Text.PlainText
                    color: root.look.label
                    font.pixelSize: root.look.captionSize
                }
            }
        }
        // The last result stays when a run fails: the edge says it did.
        Rectangle {
            visible: root.failed && root.shown
            anchors.fill: parent
            radius: box.corner
            color: "transparent"
            border.width: 2
            border.color: root.look.error
        }
        // While the node runs: its progress along the foot, the whole width when it tells none.
        Rectangle {
            objectName: "controlPanelProgress"
            visible: root.running
            x: box.corner // clear of the rounded corners
            y: parent.height - height
            width: Math.round((parent.width - 2 * box.corner) * (root.preview.progress >= 0 ? Math.min(1, root.preview.progress) : 1))
            height: 2
            color: root.look.accent
        }
    }
    Loader {
        id: strip
        active: root.listed && root.full
        y: box.height + root.u
        width: root.width
        height: 6 * root.u
        sourceComponent: ItemStrip {
            objectName: "controlPanelStrip"
            look: root.look
            items: root.preview.items
            current: root.preview.item
            onPressed: root.pressed(strip, 0, 0, Qt.LeftButton)
            onSelected: index => root.canvasView.model.setItem(root.nodeId, index)
        }
    }
}
