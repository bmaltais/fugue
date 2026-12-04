pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "KitTone.js" as KitTone
import "KitKeys.js" as KitKeys

// A chooser for a few exclusive options (docs/canvas-look.md 20.9): the seed's Fixed, Random and Increment.
// A recessed glass track with a raised translucent thumb in the window's tone sliding to the chosen option. `options` is a list of
// texts, `currentIndex` the chosen one; the control never sets it: a press or a key asks with `moved(index)` and the model decides.
// Keys, one tab stop: Left and Right (mirrored right to left) move to the next option and choose it, Home and End the ends; Space and
// Enter keep the choice (Enter goes up to the host when `keepsEnter` is false). Each option is at least 7u wide to press and the widest text sets every option's width; a wider `width` is
// shared out equally. A narrower one shares what there is, and once a word would be cut the options stand one under another (`stacked`,
// Up and Down then move too); a word longer than the whole width is cut and its tooltip has it. With Frost at 0 the track and thumb are opaque. Assistive tools hear a radio group named by `text`.
Item {
    id: seg
    property CanvasLook look: App.theme.look // App.theme.look unless a host gives another
    property var options: []
    property var optionNames: [] // an object name for each option, for a test or a tool that presses one
    property int currentIndex: 0
    property string text // the name assistive tools say
    property string tone: KitTone.nearest(seg) // the panel's tone; "" is the accent
    // A press takes the keyboard's place, so the arrows then move the choice; a chooser in a bar leaves it
    // where it was, as the bar's other buttons do.
    property bool focusOnPress: true
    // Enter keeps the choice and stops there. A sheet whose Enter runs its primary sets this false, so the key goes up to it.
    property bool keepsEnter: true
    property real room: Infinity // the widest it makes itself (KitRow sets it); a host that sets `width` or lays it out has its own say
    signal moved(int index)

    // With no tone to take (a Flat look, or no panel above) the thumb is the neutral raised white of the knob, never the accent: the
    // accent fill is the surface's one primary (docs/ui-ergonomics.md D7; owner, 2026-12-02).
    readonly property bool neutral: tone === "" || look.params.controlColour === "accent"
    readonly property color toneColor: neutral ? look.kitKnob : look.tone(tone).glass
    readonly property bool glass: look.frost > 0.001
    readonly property var pm: look.params
    readonly property real pad: 0.75 * look.unit
    readonly property real optionHeight: (stacked ? 6 : 5.5) * look.unit // 6u: the 24px floor, with an option right above and below
    readonly property int count: options.length
    // The widest option text sets every option's width; a wider item shares the rest out.
    readonly property real naturalOption: Math.max(7 * look.unit, widest.implicitWidth + 6 * look.unit)
    // At least 0.5u beside the widest word; less, and the options stand one under another.
    readonly property bool stacked: count > 1 && width > 0 && (width - 2 * pad) / count < Math.max(7 * look.unit, widest.implicitWidth + look.unit)
    readonly property real optionWidth: Math.max(0, (width - 2 * pad) / (stacked ? 1 : Math.max(1, count)))
    readonly property bool mirrored: LayoutMirroring.enabled
    // The focus ring is for the keyboard, as a browser's :focus-visible (owner, 2026-11-25: the old App | Graph switch kept an accent
    // outline after a click): FocusInput says whether the last input was a key.
    readonly property bool ring: activeFocus && FocusInput.keyboard

    implicitWidth: count * naturalOption + 2 * pad
    implicitHeight: stacked ? count * optionHeight + 2 * pad : 7 * look.unit
    width: Math.min(implicitWidth, room)
    height: implicitHeight
    activeFocusOnTab: enabled
    opacity: enabled ? 1 : 0.4
    Accessible.role: Accessible.RadioButton
    Accessible.name: text
    Accessible.description: currentIndex >= 0 && currentIndex < count ? String(options[currentIndex]) : ""

    function choose(index) {
        const next = Math.max(0, Math.min(count - 1, index))
        if (next !== currentIndex)
            moved(next)
    }

    Text { // measures the widest option; never seen
        id: widest
        visible: false
        text: seg.options.join("\n") // one line each, so the text is as wide as the widest
        textFormat: Text.PlainText
        font.pixelSize: seg.look.labelSize + 1
        font.weight: Font.Medium
    }
    Rectangle {
        id: track
        anchors.fill: parent
        radius: Math.min(seg.pm.cornerSegment * seg.look.unit, 0.5 * height)
        color: seg.glass ? Qt.rgba(0, 0, 0, seg.look.light ? seg.pm.glassTrackAlphaLight : seg.pm.glassTrackAlpha) : seg.look.kitTrack
        border.width: seg.ring ? 2 : seg.glass ? 1 : 0
        border.color: seg.ring ? seg.look.accent : Qt.rgba(0, 0, 0, seg.pm.trackEdge * (seg.look.light ? 0.64 : 1))
        Rectangle { // the inner shadow along the top edge
            visible: seg.glass && height > 0.01
            x: track.radius * 0.6
            y: 1
            width: parent.width - 2 * x
            height: seg.pm.wellShadowHeight
            color: Qt.rgba(0, 0, 0, seg.look.light ? seg.pm.wellShadowAlphaLight : seg.pm.glassTrackShadow * seg.pm.wellShadowAlpha / 0.22)
        }
        Rectangle {
            id: thumb
            objectName: "kitSegmentedThumb"
            readonly property int slot: seg.currentIndex
            // The slot it stands on, as a number that slides when the choice changes. Only the slot is animated, not its place and size:
            // those follow a resize (a dragged panel) at once instead of trailing it and stretching over the next option.
            property real place: slot
            Behavior on place { NumberAnimation { duration: seg.pm.durThumb; easing.type: Easing.InOutQuad } }
            x: seg.pad + (seg.stacked ? 0 : seg.mirrored ? seg.count - 1 - place : place) * seg.optionWidth
            y: seg.stacked ? seg.pad + place * height : (parent.height - height) / 2
            width: seg.optionWidth
            height: seg.optionHeight
            radius: Math.min(seg.pm.cornerSegment * seg.look.unit, 0.5 * height)
            visible: seg.currentIndex >= 0 && seg.currentIndex < seg.count
            gradient: Gradient {
                GradientStop { position: 0; color: seg.glass && !seg.neutral ? Qt.alpha(seg.toneColor, seg.pm.segThumbTop) : seg.toneColor }
                GradientStop { position: 1; color: seg.glass && !seg.neutral ? Qt.alpha(seg.toneColor, seg.pm.segThumbBottom) : seg.toneColor }
            }
            border.width: seg.glass ? 1 : 0
            border.color: Qt.rgba(1, 1, 1, 0.28)
            Rectangle { // the light along its top edge
                visible: seg.glass
                x: parent.radius * 0.5
                y: 1
                width: parent.width - 2 * x
                height: 1
                color: Qt.rgba(1, 1, 1, seg.pm.thumbShine)
            }
        }
        Grid { // a mirrored window mirrors it: a layoutDirection of its own would turn it back
            x: seg.pad
            y: (parent.height - (seg.stacked ? seg.count : 1) * seg.optionHeight) / 2
            columns: seg.stacked ? 1 : seg.count
            Repeater {
                model: seg.options
                delegate: Item {
                    id: option
                    required property int index
                    required property var modelData
                    readonly property bool chosen: index === seg.currentIndex
                    objectName: seg.optionNames[index] ?? ""
                    width: seg.optionWidth
                    height: seg.optionHeight
                    Accessible.role: Accessible.RadioButton
                    Accessible.name: String(modelData)
                    Accessible.checked: chosen
                    Text {
                        id: word
                        anchors.centerIn: parent
                        width: Math.min(implicitWidth, parent.width)
                        elide: Text.ElideRight
                        text: String(option.modelData)
                        textFormat: Text.PlainText
                        // Light theme: the labels sit on a mid-grey track and a pale tone, so they are a step darker than the theme's text (4.5:1, #467).
                        color: seg.neutral && option.chosen ? "#17171b" // dark ink on the white thumb, 15:1 or more
                             : !seg.glass ? (option.chosen ? (seg.toneColor.hslLightness > 0.6 ? "#17171b" : "white")
                                                           : seg.look.light ? Qt.darker(seg.look.label, 1.25) : seg.look.label)
                             : seg.look.light ? (option.chosen ? Qt.darker(seg.look.text, 1.4) : seg.look.label)
                                                             : (option.chosen ? "white" : Qt.rgba(1, 1, 1, 0.72))
                        font.pixelSize: seg.look.labelSize + 1
                        font.weight: Font.Medium
                    }
                    HoverHandler { id: hover }
                    ToolTip.visible: hover.hovered && word.truncated
                    ToolTip.delay: seg.look.tooltipDelay
                    ToolTip.text: word.text
                    TapHandler {
                        gesturePolicy: TapHandler.WithinBounds
                        onTapped: { if (seg.focusOnPress) seg.forceActiveFocus(Qt.MouseFocusReason); seg.choose(option.index) }
                    }
                }
            }
        }
    }
    HoverHandler { cursorShape: seg.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor }
    Keys.onPressed: function (event) {
        const dir = seg.mirrored ? -1 : 1
        switch (event.key) {
        case Qt.Key_Right: seg.choose(seg.currentIndex + dir); break
        case Qt.Key_Left: seg.choose(seg.currentIndex - dir); break
        case Qt.Key_Down: case Qt.Key_Up: // the next one down or up, where they stand so
            if (!seg.stacked)
                return
            seg.choose(seg.currentIndex + (event.key === Qt.Key_Down ? 1 : -1))
            break
        case Qt.Key_Home: seg.choose(0); break
        case Qt.Key_End: seg.choose(seg.count - 1); break
        case Qt.Key_Space: if (KitKeys.chord(event)) return; break // the choice stays
        case Qt.Key_Return: case Qt.Key_Enter: if (!seg.keepsEnter || KitKeys.chord(event)) return; break // the choice stays, or the key goes up
        default: return
        }
        event.accepted = true
    }
}
