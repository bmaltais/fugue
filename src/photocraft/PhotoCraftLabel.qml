import QtQuick
import QtQuick.Layouts
import Fugue

// A form row's label in the PhotoCraft panel: PhotoCraft's label type in its muted ink, in the one fixed column every row shares
// (`column`), centred on its control's height so label and control line up.
Text {
    required property PhotoCraftTheme craft
    property real column: 88
    Layout.preferredWidth: column
    Layout.maximumWidth: column
    Layout.alignment: Qt.AlignVCenter
    rightPadding: craft.sizes.gapItem
    horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
    elide: Text.ElideRight
    font.family: craft.font
    font.pixelSize: Math.round(craft.sizes.labelSize)
    color: craft.colors.textMuted
    textFormat: Text.PlainText
}
