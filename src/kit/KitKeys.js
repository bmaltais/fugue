.pragma library

// The one check for Return, Enter and Space on a control (docs/ui-ergonomics.md, "A chord is no press"): with Ctrl, Alt or Meta it is a
// chord, not a press. A key handler calls press(), or asks chord() where it does more than one thing. bin/check-quick stops a
// Keys.onReturnPressed, onEnterPressed or onSpacePressed that uses neither.
function chord(event) {
    return (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) !== 0
}

// Runs `action` for a press. A chord no shortcut took goes on to what is around the control.
function press(event, action) {
    if (chord(event))
        event.accepted = false
    else
        action()
}
