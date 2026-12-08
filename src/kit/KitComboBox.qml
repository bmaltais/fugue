pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas"
import "KitKeys.js" as KitKeys

// An editable combobox of the Drift kit: a recessed text field (KitWell, as every field) with a list under it to pick from. What is
// typed is the value, used as typed; the list only fills it. Typing opens the list and filters it (a row stays while its text holds
// what is typed after any "user@"); Down opens it too and walks its rows, Up walks back to the text, Enter takes the row walked to or
// else the text as typed (`accepted`), Escape closes the list (a second Escape is the dialog's). A press in the field opens it as well.
// The list does not take the keyboard: the focus stays in the text.
//
// `opening` is sent each time the list opens, so the owner reads its rows then (once, never in the background); `offered` false is a
// plain text box: no chevron, no list. Rows are {text, detail, dot: "on" | "off" | "", dim, enabled, mark, name}: a dot before the
// text (filled when "on"), a dim second line, a `dim` row greyed, a row not `enabled` cannot be chosen, a `mark` badge at the end;
// `name` is what a screen reader hears ("studio, Linux, online"). `message` replaces the rows (an empty or error state, one dim line;
// `detail` behind a Details chip, `retry` a Try again chip), `note` is a dim line under the rows, `footer` the list's last line.
FocusScope {
    id: box
    property CanvasLook look: App.theme.look // App.theme.look unless a host gives another
    property alias text: input.text
    property string placeholder
    property string label // the screen reader's name of the field
    property bool offered: true
    property var rows: []
    property string message
    property string detail
    property string retry // the Try again chip's text; none when empty
    property string note
    property string footer
    readonly property bool open: list.visible
    readonly property var shown: {
        const typed = input.text.trim().toLowerCase().split("@").pop()
        return rows.filter(r => typed === "" || (r.text ?? "").toLowerCase().includes(typed))
    }
    property int current: -1 // the row walked to with Down, in `shown`; -1 is the text
    signal opening
    signal chosen(var row)
    signal accepted
    signal retried

    function openList() {
        if (offered && !list.visible)
            list.open()
    }
    function step(delta) {
        for (let at = current + delta; at >= -1 && at < shown.length; at += delta)
            if (at === -1 || shown[at].enabled !== false) {
                current = at
                return
            }
    }
    function choose(row) {
        list.close()
        box.chosen(row)
    }
    // Enter: the row walked to, else the text as typed.
    function take() {
        if (current >= 0)
            return choose(shown[current])
        list.close()
        box.accepted()
    }

    implicitWidth: 40 * look.unit
    implicitHeight: 8 * look.unit
    onShownChanged: current = -1
    onActiveFocusChanged: if (!activeFocus && Window.active) list.close() // Tab went on (not the window losing the keyboard)

    KitWell { look: box.look; focused: input.activeFocus }
    TextInput {
        id: input
        objectName: box.objectName !== "" ? box.objectName + "Input" : ""
        anchors { left: parent.left; right: box.offered ? chevron.left : parent.right; leftMargin: 2.5 * box.look.unit
                  rightMargin: box.offered ? box.look.unit : 2.5 * box.look.unit; verticalCenter: parent.verticalCenter }
        focus: true
        clip: true
        selectByMouse: true
        activeFocusOnTab: true
        color: box.look.text
        selectionColor: box.look.accent
        selectedTextColor: box.look.accentForeground
        font.pixelSize: box.look.textSize
        Accessible.role: box.offered ? Accessible.ComboBox : Accessible.EditableText
        Accessible.name: box.label !== "" ? box.label : box.placeholder
        Accessible.editable: true
        onTextEdited: box.openList()
        Keys.onDownPressed: list.visible ? box.step(1) : box.openList()
        Keys.onUpPressed: if (list.visible) box.step(-1)
        Keys.onEscapePressed: event => {
            event.accepted = list.visible
            list.close()
        }
        Keys.onReturnPressed: event => KitKeys.press(event, box.take)
        Keys.onEnterPressed: event => KitKeys.press(event, box.take)
        Text {
            textFormat: Text.PlainText
            visible: input.text === "" && !input.inputMethodComposing
            anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter }
            horizontalAlignment: Text.AlignLeft
            elide: Text.ElideRight
            text: box.placeholder
            color: box.look.label
            font: input.font
        }
        TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: box.openList() } // shared on purpose: the text places its caret
    }
    Glyph {
        id: chevron
        visible: box.offered
        anchors { right: parent.right; rightMargin: 2.5 * box.look.unit; verticalCenter: parent.verticalCenter }
        look: box.look
        name: "chevron-down"
        color: box.look.label
        TapHandler {
            gesturePolicy: TapHandler.WithinBounds
            onTapped: {
                input.forceActiveFocus(Qt.MouseFocusReason)
                list.visible ? list.close() : box.openList()
            }
        }
    }

    Popup {
        id: list
        objectName: box.objectName !== "" ? box.objectName + "List" : ""
        // Under the field, or over it when there is more room there; its end on the field's end (the field sits at the end of its
        // row), wide enough for a name and its line. Taller than the room, it scrolls.
        readonly property real gap: box.look.unit
        property real below: 0 // the room under and over the field in the window, measured as it opens
        property real above: 0
        readonly property real wanted: rowsColumn.implicitHeight + 2 * padding
        readonly property bool upward: wanted > below && above > below
        width: Math.max(box.width, 80 * box.look.unit)
        height: Math.min(wanted, upward ? above : below)
        x: box.width - width
        y: upward ? -height - gap : box.height + gap
        padding: box.look.unit
        focus: false // the keys stay in the text
        closePolicy: Popup.CloseOnPressOutsideParent
        enter: null
        exit: null
        onAboutToShow: {
            const overlay = box.Overlay.overlay
            const top = overlay ? box.mapToItem(overlay, 0, 0).y : 0
            below = overlay ? overlay.height - top - box.height - 2 * gap : wanted
            above = top - 2 * gap
            box.current = -1
            box.opening()
        }
        background: PopupCard { look: box.look }
        contentItem: Flickable {
            clip: true
            contentHeight: rowsColumn.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: FugueScrollBar { look: box.look }
            Column {
                id: rowsColumn
                width: list.availableWidth
                spacing: 0
                Repeater {
                    model: box.message === "" ? box.shown : []
                    delegate: Rectangle {
                        id: rowItem
                        required property var modelData
                        required property int index
                        readonly property bool can: modelData.enabled !== false
                        objectName: box.objectName !== "" ? box.objectName + "Row-" + (modelData.text ?? "") : ""
                        width: list.availableWidth
                        height: 10 * box.look.unit
                        radius: Math.min(box.look.popupCorner, 6)
                        color: box.current === index || (can && rowHover.hovered) ? box.look.menuRow : "transparent"
                        Accessible.role: Accessible.ListItem
                        Accessible.name: modelData.name ?? modelData.text
                        Accessible.selected: box.current === index
                        Rectangle { // the dot: filled when online, a ring when not
                            id: dot
                            visible: (rowItem.modelData.dot ?? "") !== ""
                            width: 2 * box.look.unit
                            height: width
                            radius: width / 2
                            anchors { left: parent.left; leftMargin: 2 * box.look.unit; verticalCenter: parent.verticalCenter }
                            color: rowItem.modelData.dot === "on" ? (box.look.tabColors.length > 2 ? box.look.tabColors[2] : box.look.text) : "transparent"
                            border.width: rowItem.modelData.dot === "on" ? 0 : 1
                            border.color: box.look.label
                        }
                        Column {
                            opacity: rowItem.modelData.dim === true ? 0.55 : 1
                            anchors { left: dot.right; leftMargin: 2 * box.look.unit; right: mark.left; rightMargin: box.look.unit; verticalCenter: parent.verticalCenter }
                            Text {
                                width: parent.width
                                text: rowItem.modelData.text ?? ""
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: box.look.text
                                font.pixelSize: box.look.textSize
                            }
                            Text {
                                width: parent.width
                                visible: text !== ""
                                text: rowItem.modelData.detail ?? ""
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: box.look.label
                                font.pixelSize: box.look.labelSize
                            }
                        }
                        KitBadge {
                            id: mark
                            look: box.look
                            visible: text !== ""
                            text: rowItem.modelData.mark ?? ""
                            anchors { right: parent.right; rightMargin: 2 * box.look.unit; verticalCenter: parent.verticalCenter }
                        }
                        HoverHandler { id: rowHover; cursorShape: rowItem.can ? Qt.PointingHandCursor : Qt.ArrowCursor }
                        TapHandler { enabled: rowItem.can; gesturePolicy: TapHandler.WithinBounds; onTapped: box.choose(rowItem.modelData) }
                    }
                }
                Text { // an empty or error state, in place of the rows
                    objectName: box.objectName !== "" ? box.objectName + "Message" : ""
                    visible: box.message !== ""
                    width: list.availableWidth
                    padding: 2 * box.look.unit
                    text: box.message
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: box.look.label
                    font.pixelSize: box.look.labelSize
                }
                Row {
                    visible: box.message !== "" && (box.retry !== "" || box.detail !== "")
                    leftPadding: 2 * box.look.unit
                    bottomPadding: box.look.unit
                    spacing: box.look.unit
                    KitChip {
                        look: box.look
                        visible: box.retry !== ""
                        text: box.retry
                        onTapped: box.retried()
                    }
                    KitChip {
                        look: box.look
                        visible: box.detail !== ""
                        text: qsTr("Details")
                        tip: box.detail
                    }
                }
                Repeater { // the note, then the footer: dim lines under the rows
                    model: [box.message === "" ? box.note : "", box.footer].filter(t => t !== "")
                    delegate: Text {
                        required property string modelData
                        width: list.availableWidth
                        padding: 2 * box.look.unit
                        topPadding: box.look.unit
                        bottomPadding: box.look.unit
                        text: modelData
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: box.look.label
                        font.pixelSize: box.look.labelSize
                    }
                }
            }
        }
    }
}
