pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Fugue

// A choice of a few short options side by side in PhotoCraft's look (craft's Segmented), for the PhotoCraft panel only: equal segments
// (PhotoCraftSegment) 4 apart, the chosen one raised. A group of radio buttons to assistive tools, and one tab stop: Left and Right (mirrored right
// to left) choose the next one, Home and End the ends. `moved(index)` says a choice; `currentIndex` is the host's (-1: none of them, as the
// action bar's while an action of its More menu is chosen). An option with a glyph (`glyphs`) shows it alone, its text as its tooltip.
Item {
    id: seg
    required property PhotoCraftTheme craft
    property var options: []
    property var glyphs: [] // a Lucide name for an option shown as an icon (Expand's sides), "" or nothing for one shown as its text
    property var optionNames: [] // an object name for each option, for a test or a tool that presses one
    property int currentIndex: 0
    property string text // the name assistive tools say for the group
    signal moved(int index)

    readonly property var s: craft.sizes
    implicitHeight: s.control
    // Equal segments, each as wide as the widest text needs (a segment shown as its glyph needs the glyph's room, not its text's). A host that
    // has less room than this lists the choices instead, rather than cut their words.
    implicitWidth: options.length * (Math.max(measure.implicitWidth, glyphs.some(g => g) ? s.iconSm : 0) + 2 * s.padControl)
                   + Math.max(0, options.length - 1) * s.gapInline
    Text {
        id: measure
        visible: false
        text: seg.options.filter((o, i) => !seg.glyphs[i]).join("\n")
        font.family: seg.craft.font
        font.pixelSize: Math.round(seg.s.labelSize)
        textFormat: Text.PlainText
    }
    activeFocusOnTab: enabled
    opacity: enabled ? 1 : 0.6
    Accessible.role: Accessible.Grouping
    Accessible.name: text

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
        anchors.fill: parent
        spacing: seg.s.gapInline
        Repeater {
            model: seg.options
            delegate: PhotoCraftSegment {
                id: option
                required property var modelData
                required property int index
                craft: seg.craft
                objectName: seg.optionNames[index] ?? ""
                Layout.fillWidth: true
                Layout.preferredWidth: Math.max(0, (seg.width - Math.max(0, seg.options.length - 1) * seg.s.gapInline) / Math.max(1, seg.options.length))
                Layout.fillHeight: true
                text: String(modelData)
                glyph: seg.glyphs[index] ?? ""
                chosen: index === seg.currentIndex
                Accessible.role: Accessible.RadioButton
                Accessible.name: text
                Accessible.checkable: true
                Accessible.checked: chosen
                Accessible.onPressAction: if (!chosen) seg.moved(index)
                onClicked: {
                    if (seg.activeFocusOnTab)
                        seg.forceActiveFocus(Qt.MouseFocusReason)
                    if (!option.chosen)
                        seg.moved(option.index)
                }
            }
        }
    }
    PhotoCraftFocusRing { craft: seg.craft; target: seg; radius: seg.s.radiusControl + 1; anchors.margins: -1 }
}
