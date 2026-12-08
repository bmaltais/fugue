import QtQuick
import QtQuick.Layouts
import Fugue

// The PhotoCraft panel's one message (docs/photocraft-panel.md "Messages"), in PhotoCraft's look (craft's bar notice): a full-width bar in
// its tone's colours (`tone`: info, warn, bad or good), radius 4, a glyph, the words with the one thing to do about it under them (a ghost
// button, `actionText`), what a machine said under a Details disclosure (`details`: a reason, a URL, a line it could not read; the copy button is
// inside it), and at its end a dismiss button (`dismissible`). The window decides
// which message shows; this only draws it. Its words are also `text`, and its title item is objectName + "Title" (as KitNotice's).
Rectangle {
    id: bar
    required property PhotoCraftTheme craft
    property string tone: "info"
    property string text
    property string actionText
    property string actionGlyph
    property string actionName // the action button's objectName
    property string actionTip
    property string details
    property bool dismissible: false
    signal action()
    signal dismissed()

    readonly property var c: craft.colors
    readonly property var s: craft.sizes
    readonly property string key: tone === "bad" ? "Bad" : tone === "warn" ? "Warn" : tone === "good" ? "Good" : "Info"
    implicitHeight: row.implicitHeight + 2 * s.padControl
    radius: s.radiusSurface
    color: c["status" + key + "Bg"]
    border.width: 1
    border.color: c["status" + key + "Border"]
    Accessible.role: Accessible.AlertMessage
    Accessible.name: text

    RowLayout {
        id: row
        anchors { fill: parent; margins: bar.s.padControl }
        spacing: bar.s.gapStack
        Text {
            Layout.alignment: Qt.AlignTop
            Layout.topMargin: Math.round((bar.s.bodyLine - bar.s.iconMd) / 2)
            text: bar.craft.look.glyph(bar.tone === "bad" ? "circle-x" : bar.tone === "warn" ? "triangle-alert" : bar.tone === "good" ? "check" : "info")
            font.family: bar.craft.look.iconFont
            textFormat: Text.PlainText
            font.pixelSize: Math.round(bar.s.iconMd)
            color: bar.c["status" + bar.key + "Solid"]
        }
        ColumnLayout { // the words, and under them the one thing to do (a 290 px panel has no room for both on one line)
            Layout.fillWidth: true
            spacing: bar.s.gapInline
            Text {
                objectName: bar.objectName + "Title"
                Layout.fillWidth: true
                text: bar.text
                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                wrapMode: Text.Wrap
                lineHeight: bar.s.bodyLine
                lineHeightMode: Text.FixedHeight
                font.family: bar.craft.font
                font.pixelSize: Math.round(bar.s.bodySize)
                color: bar.c["status" + bar.key + "Fg"]
                textFormat: Text.PlainText
            }
            PhotoCraftDetails {
                objectName: bar.objectName + "Details"
                Layout.fillWidth: true
                craft: bar.craft
                text: bar.details
                ink: bar.c["status" + bar.key + "Fg"]
            }
            PhotoCraftButton {
                objectName: bar.actionName
                craft: bar.craft
                Layout.leftMargin: -(bar.s.button / 2 + bar.s.gapInline) // the ghost's glyph lines up with the words
                visible: bar.actionText !== ""
                kind: "ghost"
                glyph: bar.actionGlyph
                text: bar.actionText
                tip: bar.actionTip
                onTapped: bar.action()
            }
        }
        PhotoCraftButton {
            objectName: bar.objectName + "Dismiss"
            craft: bar.craft
            Layout.alignment: Qt.AlignTop
            visible: bar.dismissible
            kind: "icon"
            glyph: "x"
            tip: qsTr("Dismiss")
            onTapped: bar.dismissed()
        }
    }
}
