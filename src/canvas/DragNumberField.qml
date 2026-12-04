import QtQuick
import QtQuick.Controls
import Fugue

// A number as Blender's property fields have it (#226): a well with the label at the left, the value at the right and
// a fill for its share of the range. Drag left or right to scrub it (Shift: ten times finer, Ctrl: snap to `snap`),
// click or F2 to type it (Enter takes it, Escape puts it back), double-click to put back `defaultValue`. Left and Right step
// it when it has the focus; `wheelSteps` lets the wheel step it (five steps a notch, Shift ten), for a value that is no revision.
// `curved` scrubs on a square law, finer at the small end (a brush's size); `tip` is its tooltip. The value shown follows the pointer while it is dragged; `committed(v)` says once, on
// release or Enter, what the person chose, so a caller that makes a revision per change makes one per gesture. It knows
// nothing of what it sets: the caller sets `value` from its model. The InputWidget of a node's face does the same for a
// node's inputs but is tied to WidgetEdit; this one takes plain numbers. 28px tall, above the 24px floor.
Rectangle {
    id: field
    required property CanvasLook look
    property string label
    property string tip
    property real value: 0
    property real from: 0
    property real to: 1
    property real step: 0.01
    property real snap: 0.1
    property real defaultValue: 1
    property bool curved: false
    property bool wheelSteps: false
    // How a value is written ("40%"), and read back from what is typed (NaN when it is not a number).
    property var format: v => String(Math.round(v * 100) / 100)
    property var parse: text => Number(text)
    signal committed(real v)
    // A typed value taken, a scrub let go or the default put back: the caller may give the focus back to its work (the arrows
    // and the wheel keep it).
    signal finished

    readonly property bool scrubbing: mouse.dragging
    readonly property real shownValue: mouse.dragging ? mouse.liveValue : value
    readonly property real fraction: to > from ? Math.max(0, Math.min(1, (shownValue - from) / (to - from))) : 0

    readonly property real position: curved ? Math.sqrt(fraction) : fraction // where the fill ends, 0 to 1

    width: 40 * look.unit
    height: 7 * look.unit
    radius: look.smallCorner
    color: look.well
    border.width: editor.visible || activeFocus && FocusInput.keyboard ? (editor.visible ? 1 : 2) : 0
    border.color: editor.visible ? Qt.rgba(look.label.r, look.label.g, look.label.b, 0.45) : look.accent // typing: the soft lift of a field; the ring only for keys
    opacity: enabled ? 1 : 0.5
    activeFocusOnTab: true
    Accessible.role: Accessible.Slider
    Accessible.name: label
    Accessible.description: tip

    function clamp(v) { return Math.max(from, Math.min(to, v)) }
    function commit(v) {
        const c = clamp(v)
        if (Math.abs(c - value) > 1e-9)
            committed(c)
    }
    function openEditor() {
        editor.text = format(value)
        editor.visible = true
        editor.forceActiveFocus()
        editor.selectAll()
    }

    // F2 types, before a window's own F2 (rename). Enter with no editor open is not the field's: it is the dialog's OK.
    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_F2 && !editor.visible
    Keys.onPressed: event => {
        if (editor.visible)
            return
        const k = event.modifiers & Qt.ShiftModifier ? 10 : 1
        if (event.key === Qt.Key_Left) field.commit(field.value - field.step * k)
        else if (event.key === Qt.Key_Right) field.commit(field.value + field.step * k)
        else if (event.key === Qt.Key_F2) field.openEditor()
        else return
        event.accepted = true
    }

    Rectangle {
        height: parent.height
        width: parent.width * field.position
        radius: field.radius
        color: Qt.alpha(field.look.accent, 0.22)
        visible: !editor.visible
    }
    Text {
        textFormat: Text.PlainText
        anchors.left: parent.left
        anchors.leftMargin: 2 * field.look.unit
        anchors.verticalCenter: parent.verticalCenter
        visible: !editor.visible
        text: field.label
        color: field.look.label
        font.pixelSize: field.look.labelSize
    }
    Text {
        textFormat: Text.PlainText
        objectName: "dragNumberValue"
        anchors.right: parent.right
        anchors.rightMargin: 2 * field.look.unit
        anchors.verticalCenter: parent.verticalCenter
        visible: !editor.visible
        text: field.format(field.shownValue)
        color: field.look.text
        font.pixelSize: field.look.labelSize
        font.weight: Font.Medium
        font.features: { "tnum": 1 }
    }
    TextInput {
        id: editor
        objectName: "dragNumberEditor"
        visible: false
        anchors.fill: parent
        anchors.leftMargin: 2 * field.look.unit
        anchors.rightMargin: 2 * field.look.unit
        verticalAlignment: TextInput.AlignVCenter
        horizontalAlignment: TextInput.AlignRight
        selectByMouse: true
        clip: true
        color: field.look.text
        selectionColor: field.look.accent
        selectedTextColor: field.look.accentForeground
        font.pixelSize: field.look.labelSize
        // Enter takes the value and goes no further (TextInput itself lets it pass on to the field and the dialog).
        function take() {
            const v = field.parse(text)
            visible = false
            field.forceActiveFocus()
            if (!isNaN(v))
                field.commit(v)
            field.finished()
        }
        Keys.onReturnPressed: take() // lint:chord commits a typed number
        Keys.onEnterPressed: take() // lint:chord commits a typed number
        Keys.onEscapePressed: event => {
            visible = false
            field.forceActiveFocus()
            event.accepted = true
        }
        onActiveFocusChanged: if (!activeFocus) visible = false
    }

    // A click waits for a second one: one opens the editor, two put the default back.
    Timer {
        id: clickWait
        interval: Application.styleHints.mouseDoubleClickInterval
        onTriggered: field.openEditor()
    }

    MouseArea {
        id: mouse
        objectName: "dragNumberMouse"
        anchors.fill: parent
        enabled: field.enabled && !editor.visible
        preventStealing: true
        cursorShape: Qt.SizeHorCursor
        property real pressX: 0
        property real startValue: 0
        property real liveValue: 0
        property bool dragging: false
        onPressed: event => {
            field.forceActiveFocus()
            pressX = event.x
            startValue = field.value
            liveValue = field.value
            dragging = false
        }
        onPositionChanged: event => {
            if (!pressed)
                return
            if (!dragging && Math.abs(event.x - pressX) < Application.styleHints.startDragDistance)
                return
            dragging = true
            // The whole range over 200 px; Shift ten times finer, Ctrl on steps of `snap`.
            const fine = event.modifiers & Qt.ShiftModifier ? 0.1 : 1
            const moved = (event.x - pressX) / (50 * field.look.unit) * fine
            const range = field.to - field.from
            let v = startValue + moved * range
            if (field.curved && range > 0) {
                const p = Math.max(0, Math.min(1, Math.sqrt(Math.max(0, startValue - field.from) / range) + moved))
                v = field.from + p * p * range
            }
            if (event.modifiers & Qt.ControlModifier)
                v = Math.round(v / field.snap) * field.snap
            liveValue = field.clamp(Math.round(v / field.step) * field.step)
        }
        onReleased: {
            if (dragging) {
                dragging = false
                field.commit(liveValue)
                field.finished()
                return
            }
            if (clickWait.running) {
                clickWait.stop()
                field.commit(field.defaultValue)
                field.finished()
            } else {
                clickWait.start()
            }
        }
        onCanceled: dragging = false
        // Whole notches (120) of the vertical wheel: a touchpad's small events add up, a sideways scroll does nothing.
        property int scrolled: 0
        onWheel: wheel => {
            if (!field.wheelSteps) {
                wheel.accepted = false
                return
            }
            scrolled += wheel.angleDelta.y
            const notches = Math.trunc(scrolled / 120)
            if (notches === 0)
                return
            scrolled -= notches * 120
            field.commit(field.value + notches * field.step * (wheel.modifiers & Qt.ShiftModifier ? 10 : 5))
        }
    }
    HoverHandler { id: hover }
    ToolTip.visible: hover.hovered && field.tip !== "" && !mouse.pressed && !editor.visible
    ToolTip.delay: field.look.tooltipDelay
    ToolTip.text: field.tip
}
