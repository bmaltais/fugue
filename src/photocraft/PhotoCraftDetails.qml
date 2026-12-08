pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Fugue
import "../kit/KitKeys.js" as KitKeys

// A Details disclosure (spec 4.4), the one place the PhotoCraft panel shows what a machine said (a traceback, a URL, an environment variable, a
// file's name): closed at first, a caption with a chevron; open, the words in mono caption type with a copy button beside them. Space or Enter on
// its header opens and closes it.
ColumnLayout {
    id: details
    required property PhotoCraftTheme craft
    property string text
    property color ink: craft.colors.textMuted
    property bool open: false
    readonly property var s: craft.sizes
    spacing: s.gapInline
    visible: text !== ""
    onTextChanged: open = false

    Item {
        id: header
        objectName: details.objectName + "Toggle"
        implicitWidth: headerRow.implicitWidth
        implicitHeight: Math.round(details.s.captionLine)
        activeFocusOnTab: true
        Accessible.role: Accessible.Button
        Accessible.name: qsTr("Details")
        Accessible.checkable: true
        Accessible.checked: details.open
        Accessible.onPressAction: details.open = !details.open
        Keys.onReturnPressed: event => KitKeys.press(event, () => { details.open = !details.open })
        Keys.onEnterPressed: event => KitKeys.press(event, () => { details.open = !details.open })
        Keys.onSpacePressed: event => KitKeys.press(event, () => { details.open = !details.open })
        Row {
            id: headerRow
            anchors.verticalCenter: parent.verticalCenter
            spacing: details.s.gapInline
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: details.craft.look.glyph(details.open ? "chevron-down" : (LayoutMirroring.enabled ? "chevron-left" : "chevron-right"))
                font.family: details.craft.look.iconFont
                font.pixelSize: Math.round(details.s.iconSm)
                color: details.ink
                textFormat: Text.PlainText
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Details")
                font.family: details.craft.font
                font.pixelSize: Math.round(details.s.captionSize)
                color: details.ink
                textFormat: Text.PlainText
            }
        }
        PhotoCraftFocusRing { craft: details.craft; target: header; radius: details.s.radiusControl; anchors.margins: -2 }
        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: details.open = !details.open
        }
    }
    RowLayout {
        Layout.fillWidth: true
        visible: details.open
        spacing: details.s.gapInline
        TextEdit {
            objectName: details.objectName + "Text"
            Layout.fillWidth: true
            text: details.text
            readOnly: true
            selectByMouse: true
            wrapMode: TextEdit.WrapAtWordBoundaryOrAnywhere
            horizontalAlignment: TextEdit.AlignLeft // mirrored right to left with the window
            font.family: "monospace" // the system's mono face, as the rest of Fugue's mono text
            font.pixelSize: Math.round(details.s.captionSize)
            color: details.ink
            selectionColor: details.craft.colors.stateTextSelection
            textFormat: TextEdit.PlainText
        }
        PhotoCraftButton {
            objectName: details.objectName + "Copy"
            craft: details.craft
            Layout.alignment: Qt.AlignTop
            kind: "icon"
            glyph: "copy"
            tip: qsTr("Copy these words")
            onTapped: App.copyText(details.text)
        }
    }
}
