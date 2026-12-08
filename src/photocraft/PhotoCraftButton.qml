import QtQuick
import QtQuick.Controls
import Fugue
import "../kit/KitKeys.js" as KitKeys

// A button in PhotoCraft's look (craft's pill buttons, docs/photocraft-panel.md "Look"), for the PhotoCraft panel only. `kind`:
// "primary" (accent fill, white label: the window's one next step), "secondary" (an outline), "ghost" (no edge, a fill on hover) or
// "icon" (a square ghost with a glyph alone; `tip` is its name). A pill 24 high (at text size 12); primary and secondary at least 84
// wide. Focus is a 2 px ring in the focus colour, for the keyboard only. Return, Enter and Space press it.
Item {
    id: button
    required property PhotoCraftTheme craft
    property string kind: "secondary"
    property string text
    property string glyph
    property string tip
    readonly property bool primary: kind === "primary"
    signal tapped()

    readonly property var c: craft.colors
    readonly property var s: craft.sizes
    readonly property bool down: area.pressed
    readonly property bool over: hover.hovered && enabled

    implicitHeight: s.button
    implicitWidth: kind === "icon" ? s.button
                                   : Math.max(kind === "ghost" ? 0 : s.dialogButton, face.implicitWidth + s.button + 2 * s.gapInline)
    activeFocusOnTab: enabled
    Accessible.role: Accessible.Button
    Accessible.name: text !== "" ? text : tip
    Accessible.onPressAction: if (enabled) button.tapped()
    // False: Return and Enter do nothing here (a question's answers: a stray Enter never answers it). Space still presses it.
    property bool enterPresses: true
    Keys.onReturnPressed: event => { if (button.enterPresses) KitKeys.press(event, () => button.tapped()); else event.accepted = true }
    Keys.onEnterPressed: event => { if (button.enterPresses) KitKeys.press(event, () => button.tapped()); else event.accepted = true }
    Keys.onSpacePressed: event => KitKeys.press(event, () => button.tapped())

    Rectangle {
        anchors.fill: parent
        radius: height / 2
        color: {
            if (button.primary)
                return !button.enabled ? button.c.stateDisabledFill : button.down ? button.c.accentStrongPressed
                                       : button.over ? button.c.accentStrongHover : button.c.accentStrong
            return button.down ? button.c.statePressed : button.over ? button.c.stateHover : "transparent"
        }
        border.width: button.kind === "secondary" ? 1 : 0
        border.color: !button.enabled ? button.c.lineDivider : button.over || button.down ? button.c.textNormal : button.c.lineOutline
    }
    PhotoCraftFocusRing { craft: button.craft; target: button; radius: height / 2 }
    Row {
        id: face
        anchors.centerIn: parent
        spacing: button.s.gapInline
        readonly property color ink: !button.enabled ? button.c.textDisabled : button.primary ? button.c.textOnStrong : button.c.textNormal
        Text {
            visible: button.glyph !== ""
            anchors.verticalCenter: parent.verticalCenter
            text: button.craft.look.glyph(button.glyph)
            font.family: button.craft.look.iconFont
            textFormat: Text.PlainText
            font.pixelSize: Math.round(button.kind === "icon" ? button.s.iconMd : button.s.iconSm)
            color: face.ink
        }
        Text {
            objectName: button.objectName + "Label"
            visible: button.text !== "" && button.kind !== "icon"
            anchors.verticalCenter: parent.verticalCenter
            text: button.text
            font.family: button.craft.font
            font.pixelSize: Math.round(button.s.labelSize)
            color: face.ink
            textFormat: Text.PlainText
        }
    }
    MouseArea {
        id: area
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: button.tapped()
    }
    HoverHandler { id: hover }
    PhotoCraftTipRule { id: tipRule; text: button.tip; hovered: hover.hovered && button.visible; pressed: area.pressed }
    ToolTip.visible: tipRule.shown
    ToolTip.delay: craft.look.tooltipDelay
    ToolTip.text: button.tip
}
