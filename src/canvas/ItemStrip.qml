pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit/KitKeys.js" as KitKeys

// A strip of small thumbnails, one per item of a list (spec 12.7, #785): the node's face shows one under its picture, and Choose Images
// (#784) reuses it to pick items. It knows nothing of the canvas, a node or a run: give it `items` and the item that is `current`.
//
// items    [{state, thumbnail, text}] in item order. state is "pending" (not made yet), "running", "cached" or "done"; thumbnail is
//          a URL (empty for an item with no picture, which shows the start of its text); a caller may add `picked` (a ring of
//          its own, for #784) and any other keys it likes: the strip ignores them.
// current  the selected item, 0-based: its cell has a 2 px ring of `look.text`.
// Cells are as high as the strip and as wide, 6u (24 px at the default text size), the floor of a press target. As many as fit are
// shown, then "+N" in a cell of its own; a selected item that does not fit moves the window, so it is always seen. At the end the chip
// "2 / 4" says which, of how many.
// Signals: `selected(index)` for a click on a cell (the caller decides what it means: the node's face selects the item), and `pressed()`
// for any press on the strip, which the node's face uses to select the node.
Item {
    id: strip
    required property CanvasLook look
    property var items: []
    property int current: 0
    // The chip at the end; the caller may turn it off where the count is said elsewhere.
    property bool showChip: true
    // Whether the cells draw their pictures (the map and overview tiers of the canvas draw boxes only).
    property bool full: true
    // Choose Images waiting for you (#784): each cell gets a check in its corner, 6u square (24 px at the default size), which picks or
    // un-picks it; a click on the rest of the cell only shows it. Space picks the item shown. `picked` in an item is the check's state.
    property bool pickable: false
    signal selected(int index)
    signal pickToggled(int index)
    signal pressed
    activeFocusOnTab: pickable
    Keys.onPressed: event => {
        if (!pickable || count === 0)
            return
        if (event.key === Qt.Key_Space && !KitKeys.chord(event)) {
            pickToggled(Math.min(Math.max(current, 0), count - 1))
        } else if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) {
            selected(Math.min(Math.max(current + (event.key === Qt.Key_Left ? -1 : 1), 0), count - 1))
        } else {
            return
        }
        event.accepted = true
    }

    readonly property int count: items.length
    readonly property real cell: height
    readonly property real gap: Math.max(1, Math.round(look.unit / 2))
    // The chip's width, and the cells that fit before it.
    readonly property real chipWidth: showChip ? chip.width + look.unit : 0
    readonly property int fits: Math.max(1, Math.floor((width - chipWidth + gap) / (cell + gap)))
    // How many cells show items: all when they fit, else one fewer than fit (the last cell says "+N").
    readonly property int shown: count <= fits ? count : Math.max(1, fits - 1)
    readonly property int first: current < shown ? 0 : Math.min(current - shown + 1, count - shown)
    readonly property int hidden: count - shown
    readonly property string chipText: qsTr("%1 / %2").arg(Math.min(Math.max(current, 0), count - 1) + 1).arg(count)

    implicitHeight: 6 * look.unit
    Accessible.role: Accessible.List
    Accessible.name: qsTr("Items, %1 of %2").arg(Math.min(Math.max(current, 0), count - 1) + 1).arg(count)

    Row {
        id: cells
        spacing: strip.gap
        Repeater {
            model: strip.shown
            delegate: Rectangle {
                id: cellBox
                required property int index
                readonly property int at: strip.first + index
                readonly property var entry: strip.items[at] ?? ({})
                readonly property bool isCurrent: at === strip.current
                readonly property bool made: entry.state === "done" || entry.state === "cached"
                objectName: "stripItem" + at
                width: strip.cell
                height: strip.cell
                radius: strip.look.smallCorner
                color: strip.look.well
                clip: true
                Accessible.role: Accessible.ListItem
                Accessible.name: qsTr("Item %1 of %2").arg(at + 1).arg(strip.count)
                Accessible.selected: isCurrent
                Image {
                    anchors.fill: parent
                    visible: strip.full && cellBox.made && cellBox.entry.thumbnail !== ""
                    source: visible ? cellBox.entry.thumbnail : ""
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    cache: false
                    sourceSize.width: Math.round(2 * strip.cell)
                }
                Text {
                    anchors.fill: parent
                    anchors.margins: 1
                    visible: strip.full && cellBox.made && cellBox.entry.thumbnail === "" && (cellBox.entry.text ?? "") !== ""
                    text: cellBox.entry.text ?? ""
                    textFormat: Text.PlainText
                    wrapMode: Text.WrapAnywhere
                    elide: Text.ElideRight
                    color: strip.look.label
                    font.pixelSize: strip.look.captionSize
                }
                // An item still to run is an empty well; the one running turns the accent.
                Glyph {
                    id: busy
                    anchors.centerIn: parent
                    look: strip.look
                    visible: cellBox.entry.state === "running"
                    name: "loader-circle"
                    color: strip.look.accent
                    RotationAnimator on rotation {
                        running: busy.visible
                        loops: Animation.Infinite
                        from: 0
                        to: 360
                        duration: 900
                    }
                }
                // The edge: the ring of the current item, a hairline for the others, and the ring of a caller's pick (#784).
                Rectangle {
                    anchors.fill: parent
                    radius: parent.radius
                    color: "transparent"
                    border.width: cellBox.isCurrent ? 2 : 1
                    border.color: cellBox.isCurrent ? strip.look.text : strip.look.hairline
                }
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: 2
                    radius: Math.max(0, parent.radius - 2)
                    visible: cellBox.entry.picked === true
                    color: "transparent"
                    border.width: 2
                    border.color: strip.look.accent
                }
                // A made item that is not the current one is a little quieter, so the current one stands out.
                Rectangle {
                    anchors.fill: parent
                    radius: parent.radius
                    visible: cellBox.made && !cellBox.isCurrent && strip.full
                    color: strip.look.light ? Qt.rgba(1, 1, 1, 0.25) : Qt.rgba(0, 0, 0, 0.25)
                }
                MouseArea {
                    anchors.fill: parent
                    onPressed: { strip.pressed(); if (strip.pickable) strip.forceActiveFocus() }
                    onClicked: strip.selected(cellBox.at)
                }
                // The check: a corner of 6u, filled with the accent when picked, the well's hairline ring when not.
                Item {
                    objectName: "stripCheck" + cellBox.at
                    visible: strip.pickable && strip.full && cellBox.made
                    anchors.top: parent.top
                    anchors.right: parent.right
                    width: 6 * strip.look.unit
                    height: width
                    Accessible.role: Accessible.CheckBox
                    Accessible.name: qsTr("Pick item %1").arg(cellBox.at + 1)
                    Accessible.checked: cellBox.entry.picked === true
                    Accessible.onPressAction: strip.pickToggled(cellBox.at)
                    Rectangle {
                        anchors.centerIn: parent
                        width: parent.width * 0.7
                        height: width
                        radius: strip.look.smallCorner
                        color: cellBox.entry.picked === true ? strip.look.accent : Qt.alpha(strip.look.popup, 0.8)
                        border.width: 1
                        border.color: cellBox.entry.picked === true ? strip.look.accent : strip.look.label
                    }
                    Glyph {
                        anchors.centerIn: parent
                        look: strip.look
                        visible: cellBox.entry.picked === true
                        name: "check"
                        color: strip.look.light ? "white" : "black"
                        font.pixelSize: Math.round(parent.width * 0.5)
                    }
                    MouseArea {
                        anchors.fill: parent
                        onPressed: strip.pressed()
                        onClicked: strip.pickToggled(cellBox.at)
                    }
                }
            }
        }
        Item {
            objectName: "stripMore"
            visible: strip.hidden > 0
            width: strip.cell
            height: strip.cell
            // A press steps the window to the hidden items: the next one after the cells shown, or the one before them at the end.
            MouseArea {
                anchors.fill: parent
                onPressed: strip.pressed()
                onClicked: strip.selected(strip.first + strip.shown < strip.count ? strip.first + strip.shown : strip.first - 1)
            }
            Text {
                anchors.centerIn: parent
                text: qsTr("+%1").arg(strip.hidden)
                textFormat: Text.PlainText
                color: strip.look.label
                font.pixelSize: strip.look.captionSize
                font.features: { "tnum": 1 }
            }
        }
    }
    // "2 / 4" at the end, in the picture chip's look.
    Rectangle {
        id: chip
        objectName: "stripChip"
        visible: strip.showChip
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        width: chipLabel.implicitWidth + 3 * strip.look.unit
        height: chipLabel.implicitHeight + strip.look.unit
        radius: strip.look.smallCorner
        color: strip.look.well
        border.width: 1
        border.color: strip.look.hairline
        Text {
            id: chipLabel
            anchors.centerIn: parent
            text: strip.chipText
            textFormat: Text.PlainText
            color: strip.look.text
            font.pixelSize: strip.look.captionSize
            font.features: { "tnum": 1 }
        }
    }
}
