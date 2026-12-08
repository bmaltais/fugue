import QtQuick

// When a control of the PhotoCraft panel shows its tooltip (spec 4.2): after the pointer rests on it (the attached ToolTip.delay, the panel
// look's 600 ms), gone at a press and not back until the pointer has left, so a tip never covers what the press opened. A menu of the panel
// being open hides every tooltip (PhotoCraftWindow.qml). The control binds ToolTip.visible to `shown`.
QtObject {
    property bool hovered
    property bool pressed
    property string text
    property bool spent: false // pressed since the pointer came
    onPressedChanged: if (pressed) spent = true
    onHoveredChanged: if (!hovered) spent = false
    readonly property bool shown: text !== "" && hovered && !pressed && !spent
}
