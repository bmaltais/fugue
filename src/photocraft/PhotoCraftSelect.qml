import QtQuick
import QtQuick.Controls
import Fugue
import "../kit/KitKeys.js" as KitKeys

// A pick-one that opens a list, in PhotoCraft's look (craft's Select), for the PhotoCraft panel only: a field 24 high with the chosen
// text, elided, and a chevron at its end. It says `tapped()`; the host opens the list below it (the window's WidgetMenu), so one menu
// look serves every list of the panel. Return, Enter and Space open it too.
Item {
    id: select
    required property PhotoCraftTheme craft
    property string text
    property string tip
    signal tapped()

    readonly property var c: craft.colors
    readonly property var s: craft.sizes
    implicitHeight: s.control
    implicitWidth: 120
    activeFocusOnTab: enabled
    Accessible.role: Accessible.ComboBox
    Accessible.name: tip
    Accessible.description: text
    Accessible.onPressAction: if (enabled) select.tapped()
    Keys.onReturnPressed: event => KitKeys.press(event, () => select.tapped())
    Keys.onEnterPressed: event => KitKeys.press(event, () => select.tapped())
    Keys.onSpacePressed: event => KitKeys.press(event, () => select.tapped())

    Rectangle {
        anchors.fill: parent
        radius: select.s.radiusControl
        color: !select.enabled ? select.c.stateDisabledFill : over.hovered ? select.c.stateHover : select.c.surfaceSunken
        border.width: 1
        border.color: select.activeFocus && FocusInput.keyboard ? select.c.lineFocus : !select.enabled ? select.c.lineDivider : select.c.lineControlEdge
    }
    Rectangle { // keyboard focus: the edge turns the focus colour and thickens to the ring's width
        anchors.fill: parent
        radius: select.s.radiusControl
        color: "transparent"
        border.width: select.s.strokeFocus
        border.color: select.c.lineFocus
        visible: select.activeFocus && FocusInput.keyboard
    }
    Text {
        anchors { left: parent.left; right: chevron.left; leftMargin: select.s.padControl; rightMargin: select.s.gapInline; verticalCenter: parent.verticalCenter }
        text: select.text
        elide: Text.ElideRight
        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
        font.family: select.craft.font
        font.pixelSize: Math.round(select.s.bodySize)
        color: select.enabled ? select.c.textNormal : select.c.textDisabled
        textFormat: Text.PlainText
    }
    Text {
        id: chevron
        anchors { right: parent.right; rightMargin: select.s.padControl; verticalCenter: parent.verticalCenter }
        text: select.craft.look.glyph("chevron-down")
        font.family: select.craft.look.iconFont
        textFormat: Text.PlainText
        font.pixelSize: Math.round(select.s.iconSm)
        color: select.enabled ? select.c.textMuted : select.c.textDisabled
    }
    HoverHandler { id: over; enabled: select.enabled }
    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: select.tapped()
    }
    ToolTip.visible: select.tip !== "" && over.hovered && select.visible
    ToolTip.delay: craft.look.tooltipDelay
    ToolTip.text: select.tip
}
