pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas"
import "../canvas/widgets"
import "../kit"

// Where the workflow runs, as the run bar says it (docs/ui-ergonomics.md 2026-11-28 "Run on from the node's header", 2026-12-07 "Run on
// is one menu"): a summary chip, not a rule for every node. It shows the default's kind glyph and name, and how many nodes are set to run
// elsewhere ("RunPod · 1 differs"); with Automatic and nothing elsewhere it is just "Automatic". A press opens one menu (a WidgetMenu): the
// places to pick the default from, and under them, only when they apply, "Always use on this computer" and what the setting says, the nodes
// that are not on the default (a row selects that node and frames it: `nodeChosen(id)`), what each paid service would charge for this
// workflow (`services`, #403: a line a service, "fal.ai  about $0.04", from the check, so it follows every edit), and, when RunPod is in use,
// that it bills while its pod is up (RunPod's own line: its price is by the hour, not by the job).
// The caller gives what to say and listens; it never sets the choice itself.
Item {
    id: summary
    objectName: "runOnSummary"
    required property CanvasLook look
    // The places (WidgetMenu's entries; RunOnModel::workflowEntries).
    property var entries: []
    property string targetState: "unknown"
    property string summaryText
    // "local", "host", "cloud", or "" for Automatic.
    property string kind
    // [{node, title, text, kind}]: the nodes not on the default.
    property var differing: []
    property bool billed: false
    // This computer's "Run AI nodes on" (#941): "Always use on this computer" would change something, the workflow's choice already is the
    // setting, and the name the setting holds that is not set up any more.
    property bool canSetDefault: false
    property bool isDefault: false
    property string missingDefault
    // [{name, text}]: each paid service the workflow's nodes go to and what it would charge (CanvasRuns::runCostView's `services`).
    property var services: []
    readonly property bool opened: menu.opened
    signal aboutToOpen
    signal picked(string value)
    signal nodeChosen(string node)
    signal alwaysUse

    implicitWidth: chip.implicitWidth
    implicitHeight: chip.implicitHeight

    function show() {
        summary.aboutToOpen()
        menu.openUnder(chip)
    }

    // The places, then each section that applies, a hairline between them. A place's value is its string; an action's is an object.
    readonly property var menuEntries: {
        const sections = []
        const setting = []
        if (canSetDefault)
            setting.push({ text: qsTr("Always use on this computer"), value: { always: true },
                           tip: qsTr("Sets Settings > General > Run AI nodes on. This workflow goes back to Automatic and follows it; nodes set to run elsewhere stay.") })
        const note = missingDefault !== "" ? qsTr("Your default place, “%1”, is not set up here: Automatic is used.").arg(missingDefault)
                   : isDefault ? qsTr("This is this computer's default.") : ""
        if (note !== "")
            setting.push({ text: note, enabled: false })
        sections.push(setting)
        if (differing.length > 0)
            sections.push([{ text: qsTr("Not on the default"), heading: true, enabled: false }].concat(differing.map(d => {
                const row = { text: d.title, detail: d.text, value: { node: d.node }, tip: qsTr("%1 runs on %2").arg(d.title).arg(d.text) }
                if (d.kind !== "")
                    Object.assign(row, { place: d.kind, placeHost: d.text })
                return row
            })))
        const costs = services.length > 0 ? [{ text: qsTr("What each paid service would charge"), heading: true, enabled: false }]
                                              .concat(services.map(s => ({ text: s.name, detail: s.text, enabled: false }))) : []
        if (billed)
            costs.push({ text: qsTr("RunPod bills while its pod is up."), enabled: false })
        sections.push(costs)
        let all = entries
        for (const section of sections)
            if (section.length > 0)
                all = all.concat([{ separator: true, enabled: false }], section)
        return all
    }

    KitDropdown {
        id: chip
        objectName: "runOnSummaryChip"
        look: summary.look
        glyph: summary.kind === "host" ? "server" : summary.kind === "cloud" ? "cloud" : summary.kind === "local" ? "monitor" : ""
        text: summary.summaryText
        ink: summary.targetState === "not_running" || summary.targetState === "not_answering" ? summary.look.error : summary.look.text
        elide: Text.ElideRight
        open: menu.opened
        Accessible.name: qsTr("Where the workflow runs: %1").arg(summary.summaryText)
        onTapped: summary.show()
        HoverHandler { id: tipHover }
        ToolTip.visible: tipHover.hovered && !menu.opened
        ToolTip.delay: summary.look.tooltipDelay
        ToolTip.text: qsTr("Where the workflow runs. The default applies to the nodes it can run; a node can be set to run elsewhere from its header.")
    }

    WidgetMenu {
        id: menu
        objectName: "runOnSummaryMenu"
        look: summary.look
        parent: Overlay.overlay
        anchorWidth: Math.max(chip.width, 24 * summary.look.unit)
        maxRows: 24 // the places and every section at once, without a scroll in the common case
        entries: summary.menuEntries
        // Focus goes back to the chip before a pick is said, so a caller that frames a node can take it from there.
        onClosed: chip.forceActiveFocus()
        onPicked: value => {
            if (typeof value === "string")
                summary.picked(value)
            else if (value.node !== undefined)
                summary.nodeChosen(value.node)
            else if (value.always === true)
                summary.alwaysUse()
        }
    }
}
