pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// The one control of a line that has something to start or stop (docs/ui-ergonomics.md, the Providers redesign): a round Start/Stop button
// that swaps with `phase`, and a round trash, at the end of the line, in place of a switch. It knows nothing of what starting is: it says what
// was asked (`startRequested`, `stopRequested`, `trashRequested`) and the host does it.
//
// `phase` is "stopped" (Start), "running" (Stop), "starting" (Stop, waiting until it can be stopped) or "stopping" (waiting). Every label is
// the button's hover text and its accessible name ("Start RunPod A40 EU", "Stop using fal.ai for AI nodes", "Remove fal.ai from the list").
// A button that cannot act is dimmed and still hovers; `startLocked` and `trashLocked` are the reasons it says. Only the last-used line's
// buttons are Tab stops (`tabStop`, as a list's header is); Space or Enter on a focused button presses it. `activate()` and `askTrash()` are
// what the line's own keys (Space, Delete) call.
Row {
    id: life
    property CanvasLook look: App.theme.look // App.theme.look unless a host gives another
    property bool control: true // false: the line has no Start/Stop (only the trash shows)
    property string phase: "stopped"
    property string startLabel
    property string stopLabel
    property string startLocked // why Start cannot act now; empty when it can
    property string trashLabel
    property string trashLocked // why the trash cannot act now; empty when it can
    property bool locked: false // the whole control waits (providers.json is broken)
    property string lockedReason
    property bool tabStop: true
    property string toggleName // objectName of the Start/Stop button
    property string trashName // objectName of the trash
    readonly property bool running: phase === "running" || phase === "starting"
    readonly property bool waiting: phase === "starting" || phase === "stopping"
    readonly property Item toggleChip: toggle
    readonly property Item trashChip: trash
    signal startRequested
    signal stopRequested
    signal trashRequested

    function activate() {
        if (!control || toggle.dimmed)
            return
        if (running)
            stopRequested()
        else
            startRequested()
    }
    function askTrash() {
        if (!trash.dimmed)
            trashRequested()
    }

    spacing: 2 * look.unit
    KitChip {
        id: toggle
        objectName: life.toggleName
        visible: life.control
        look: life.look
        round: true
        glyph: life.running ? "square" : "play"
        activeFocusOnTab: (enabled && interactive && life.tabStop) || activeFocus
        dimmed: life.locked || life.waiting || (!life.running && life.startLocked !== "")
        tip: life.locked ? life.lockedReason
             : life.phase === "starting" ? qsTr("Starting…")
             : life.phase === "stopping" ? qsTr("Stopping…")
             : life.running ? life.stopLabel
             : life.startLocked !== "" ? life.startLocked : life.startLabel
        Accessible.name: life.running ? life.stopLabel : life.startLabel
        Accessible.description: dimmed ? tip : ""
        onTapped: life.activate()
    }
    KitChip {
        id: trash
        objectName: life.trashName
        look: life.look
        round: true
        glyph: "trash-2"
        danger: hovered // red on hover only
        activeFocusOnTab: (enabled && interactive && life.tabStop) || activeFocus
        dimmed: life.locked || life.waiting || life.trashLocked !== ""
        tip: life.locked ? life.lockedReason : life.waiting ? qsTr("Wait until it has finished") : life.trashLocked !== "" ? life.trashLocked : life.trashLabel
        Accessible.name: life.trashLabel
        Accessible.description: dimmed ? tip : ""
        onTapped: life.askTrash()
    }
}
