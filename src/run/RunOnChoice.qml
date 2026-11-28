import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas/widgets"
import "../kit"

// The workflow's default target (#405, spec 8.3; "Default", 2026-11-28: the nodes' own pins override it) as a KitDropdown (raised: it is clicked): the chosen target and a chevron, opening the
// window's menu of Automatic, This computer, each paired helper host and each RunPod instance with its short state (ready, not running, not
// answering; arrows move, Enter picks, Escape closes). The caller gives the rows (`entries`, WidgetMenu's) and the chosen target's words and
// state, and listens to `picked(value)` ("auto", "local" or an instance's name); it never sets the choice itself. The tooltip says what the
// choice means: it applies to the nodes that target can run, and the others follow Automatic.
KitDropdown {
    id: chip
    objectName: "runOnChoice"
    property var entries: []
    property string valueText
    // "ready", "not_running", "not_answering" or "unknown": a target that is not well reads in the error ink.
    property string targetState: "unknown"
    readonly property bool unwell: targetState === "not_running" || targetState === "not_answering"
    readonly property string stateWords: targetState === "not_running" ? qsTr("not running") : targetState === "not_answering" ? qsTr("not answering") : ""
    // True where a label beside it already says what it is (the run bar's popover): the chip shows the target alone.
    property bool bare: false
    signal aboutToOpen
    signal picked(string value)

    text: bare ? (stateWords !== "" ? qsTr("%1 (%2)").arg(valueText).arg(stateWords) : valueText)
               : stateWords !== "" ? qsTr("Default: %1 (%2)").arg(valueText).arg(stateWords) : qsTr("Default: %1").arg(valueText)
    ink: unwell ? look.error : look.text
    elide: Text.ElideRight
    open: menu.opened
    Accessible.name: qsTr("Default for AI nodes")
    onTapped: chip.show()
    function show() {
        chip.aboutToOpen()
        const at = chip.mapToItem(Overlay.overlay, 0, chip.height)
        menu.wantX = at.x
        menu.wantY = at.y
        menu.anchorHeight = chip.height
        menu.open()
    }
    HoverHandler { id: tipHover }
    ToolTip.visible: tipHover.hovered && !chip.open
    ToolTip.delay: chip.look.tooltipDelay
    ToolTip.text: qsTr("Where the workflow runs by default. It applies to the nodes that target can run, unless a node is set to run elsewhere; the others follow Automatic.")
    WidgetMenu {
        id: menu
        objectName: "runOnMenu"
        look: chip.look
        parent: Overlay.overlay
        anchorWidth: Math.max(chip.width, 24 * chip.look.unit)
        entries: chip.entries
        onPicked: v => { chip.picked(v); chip.forceActiveFocus() }
    }
}
