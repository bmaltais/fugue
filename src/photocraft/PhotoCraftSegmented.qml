pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Fugue

// A choice of a few short options side by side in PhotoCraft's look (craft's Segmented), for the PhotoCraft panel only: equal segments
// 24 high, 4 apart; the chosen one raised (`state.selected` with a 1 px edge), the others bare in the muted ink. One tab stop: Left and
// Right (mirrored right to left) choose the next one, Home and End the ends. `moved(index)` says a choice; `currentIndex` is the host's.
Item {
    id: seg
    required property PhotoCraftTheme craft
    property var options: []
    property var optionNames: [] // an object name for each option, for a test or a tool that presses one
    property int currentIndex: 0
    property string text // the name assistive tools say
    signal moved(int index)

    readonly property var c: craft.colors
    readonly property var s: craft.sizes
    implicitHeight: s.control
    // Equal segments, each as wide as the widest text needs.
    implicitWidth: options.length * (measure.implicitWidth + 2 * s.padControl) + Math.max(0, options.length - 1) * s.gapInline
    Text {
        id: measure
        visible: false
        text: seg.options.join("\n")
        font.family: seg.craft.font
        font.pixelSize: Math.round(seg.s.labelSize)
        textFormat: Text.PlainText
    }
    activeFocusOnTab: enabled
    opacity: enabled ? 1 : 0.6
    Accessible.role: Accessible.RadioButton
    Accessible.name: text
    Accessible.description: currentIndex >= 0 && currentIndex < options.length ? String(options[currentIndex]) : ""

    function step(by) {
        const next = Math.max(0, Math.min(options.length - 1, currentIndex + by))
        if (next !== currentIndex)
            seg.moved(next)
    }
    Keys.onLeftPressed: step(LayoutMirroring.enabled ? 1 : -1)
    Keys.onRightPressed: step(LayoutMirroring.enabled ? -1 : 1)
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Home && event.modifiers === Qt.NoModifier) {
            seg.step(-seg.options.length)
            event.accepted = true
        } else if (event.key === Qt.Key_End && event.modifiers === Qt.NoModifier) {
            seg.step(seg.options.length)
            event.accepted = true
        }
    }

    RowLayout {
        id: row
        anchors.fill: parent
        spacing: seg.s.gapInline
        Repeater {
            model: seg.options
            delegate: Item {
                id: option
                required property var modelData
                required property int index
                objectName: seg.optionNames[index] ?? ""
                readonly property bool chosen: index === seg.currentIndex
                Layout.fillWidth: true
                Layout.preferredWidth: Math.max(0, (seg.width - Math.max(0, seg.options.length - 1) * seg.s.gapInline) / Math.max(1, seg.options.length))
                Layout.fillHeight: true
                Rectangle {
                    anchors.fill: parent
                    radius: seg.s.radiusControl
                    color: option.chosen ? (over.hovered ? seg.c.stateSelectedHover : seg.c.stateSelected) : over.hovered && seg.enabled ? seg.c.stateHover : "transparent"
                    border.width: option.chosen ? 1 : 0
                    border.color: seg.c.lineControlEdge
                }
                Text {
                    id: label
                    anchors.centerIn: parent
                    width: Math.min(implicitWidth, parent.width - 4)
                    elide: Text.ElideRight
                    text: String(option.modelData)
                    font.family: seg.craft.font
                    font.pixelSize: Math.round(seg.s.labelSize)
                    color: option.chosen ? seg.c.textOnSelected : seg.c.textMuted
                    textFormat: Text.PlainText
                }
                HoverHandler { id: over }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        if (seg.activeFocusOnTab)
                            seg.forceActiveFocus(Qt.MouseFocusReason)
                        if (!option.chosen)
                            seg.moved(option.index)
                    }
                }
            }
        }
    }
    Rectangle { // keyboard focus
        anchors { fill: parent; margins: -1 }
        radius: seg.s.radiusControl + 1
        color: "transparent"
        border.width: seg.s.strokeFocus
        border.color: seg.c.lineFocus
        visible: seg.activeFocus && FocusInput.keyboard
    }
}
