import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas/widgets"
import "../kit"

// "Run on" for the whole workflow (#405, spec 8.3) as a KitDropdown (raised: it is clicked): the chosen target and a chevron, opening the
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
    signal aboutToOpen
    signal picked(string value)

    text: stateWords !== "" ? qsTr("Run on: %1 (%2)").arg(valueText).arg(stateWords) : qsTr("Run on: %1").arg(valueText)
    ink: unwell ? look.error : look.text
    elide: Text.ElideRight
    open: menu.opened
    Accessible.name: qsTr("Run on")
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
    ToolTip.text: qsTr("Where the workflow runs. It applies to the nodes that target can run; the others follow Automatic.")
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
