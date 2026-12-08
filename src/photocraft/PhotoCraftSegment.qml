import QtQuick
import QtQuick.Controls
import Fugue

// One segment of a segmented control in PhotoCraft's look (craft's Segmented), for the PhotoCraft panel only: 24 high; chosen, raised in
// `state.selected` with a 1 px edge and the white ink; otherwise bare in the muted ink, a fill on hover. Its face is its text, or a glyph alone
// (`glyph`; the text is then its tooltip and its name), and a chevron after the text when it opens a menu (`opensMenu`). It says `clicked()`;
// the control it is part of decides what that does and holds the keyboard.
Item {
    id: segment
    required property PhotoCraftTheme craft
    property string text
    property string glyph
    property bool chosen: false
    property bool opensMenu: false
    property var texts: [] // every other text it may show (a menu button that names the choice made from it): `fullWidth` fits the widest
    signal clicked()

    readonly property var c: craft.colors
    readonly property var s: craft.sizes
    readonly property color ink: !enabled ? c.textDisabled : chosen ? c.textOnSelected : c.textMuted
    implicitHeight: s.control
    implicitWidth: face.implicitWidth + 2 * s.padControl
    // The width that shows the widest of `text` and `texts` whole, with the chevron.
    readonly property real fullWidth: widest.implicitWidth + (opensMenu ? chevron.implicitWidth + face.spacing : 0) + 2 * s.padControl
    Text {
        id: widest
        visible: false
        text: segment.texts.concat(segment.glyph === "" ? [segment.text] : []).join("\n") // a glyph's text is its tooltip, not on its face
        font: label.font
        textFormat: Text.PlainText
    }

    Rectangle {
        anchors.fill: parent
        radius: segment.s.radiusControl
        color: segment.chosen ? (over.hovered ? segment.c.stateSelectedHover : segment.c.stateSelected)
                              : over.hovered && segment.enabled ? segment.c.stateHover : "transparent"
        border.width: segment.chosen ? 1 : 0
        border.color: segment.c.lineControlEdge
    }
    Row {
        id: face
        anchors.centerIn: parent
        width: Math.min(implicitWidth, segment.width - 4)
        spacing: segment.s.gapInline
        Text {
            visible: segment.glyph !== ""
            anchors.verticalCenter: parent.verticalCenter
            text: segment.craft.look.glyph(segment.glyph)
            font.family: segment.craft.look.iconFont
            font.pixelSize: Math.round(segment.s.iconSm)
            color: segment.ink
            textFormat: Text.PlainText
        }
        Text {
            id: label
            objectName: "photoCraftSegmentLabel" // a test asks that no segment's word is cut
            visible: segment.glyph === ""
            anchors.verticalCenter: parent.verticalCenter
            width: Math.min(implicitWidth, segment.width - 4 - (chevron.visible ? chevron.implicitWidth + face.spacing : 0))
            elide: Text.ElideRight
            text: segment.text
            font.family: segment.craft.font
            font.pixelSize: Math.round(segment.s.labelSize)
            color: segment.ink
            textFormat: Text.PlainText
        }
        Text {
            id: chevron
            visible: segment.opensMenu
            anchors.verticalCenter: parent.verticalCenter
            text: segment.craft.look.glyph("chevron-down")
            font.family: segment.craft.look.iconFont
            font.pixelSize: Math.round(segment.s.iconSm)
            color: segment.ink
            textFormat: Text.PlainText
        }
    }
    HoverHandler { id: over }
    MouseArea {
        id: area
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: segment.clicked()
    }
    // A glyph alone says what it is in its tooltip.
    PhotoCraftTipRule { id: tipRule; text: segment.glyph !== "" ? segment.text : ""; hovered: over.hovered; pressed: area.pressed }
    ToolTip.visible: tipRule.shown
    ToolTip.delay: craft.look.tooltipDelay
    ToolTip.text: text
}
