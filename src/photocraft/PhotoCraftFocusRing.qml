import QtQuick
import Fugue

// The PhotoCraft panel's keyboard focus (spec 4.2), one place for every control of it: a 2 px ring in the focus colour over the control's own
// shape (`radius`), shown while `target` has the focus from the keyboard (never for a click).
Rectangle {
    required property PhotoCraftTheme craft
    required property Item target
    anchors.fill: parent
    color: "transparent"
    border.width: craft.sizes.strokeFocus
    border.color: craft.colors.lineFocus
    visible: target.activeFocus && FocusInput.keyboard
}
