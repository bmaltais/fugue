pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"
import "../kit/KitKeys.js" as KitKeys

// Where the workflow runs, as the run bar says it (docs/ui-ergonomics.md 2026-11-28 "Run on from the node's header"): a summary chip, not a rule
// for every node. It shows the default's kind glyph and name, and how many nodes are set to run elsewhere ("RunPod · 1 differs"); with Automatic
// and nothing elsewhere it is just "Automatic". A press opens a popover: the default for the AI nodes (a RunOnChoice), the nodes that are not
// on it (a row selects that node and frames it: `nodeChosen(id)`), what each paid service would charge for this workflow (`services`, #403: a
// line a service, "fal.ai  about $0.04", from the check, so it follows every edit), and, when RunPod is in use, that it bills while its pod is up
// (RunPod's own line: its price is by the hour, not by the job).
// The caller gives what to say and listens; it never sets the choice itself.
Item {
    id: summary
    objectName: "runOnSummary"
    required property CanvasLook look
    property var entries: []
    property string valueText
    property string targetState: "unknown"
    property string summaryText
    // "local", "host", "cloud", or "" for Automatic.
    property string kind
    // [{node, title, text, kind}]: the nodes not on the default.
    property var differing: []
    property bool billed: false
    // This computer's "Run AI nodes on" (#941): the workflow follows it, "Always use on this computer" would change something, the
    // workflow's choice already is the setting, and the name the setting holds that is not set up any more.
    property bool following: false
    property bool canSetDefault: false
    property bool isDefault: false
    property string missingDefault
    // [{name, text}]: each paid service the workflow's nodes go to and what it would charge (CanvasRuns::runCostView's `services`).
    property var services: []
    readonly property bool opened: popover.opened
    signal aboutToOpen
    signal picked(string value)
    signal nodeChosen(string node)
    signal alwaysUse

    implicitWidth: chip.implicitWidth
    implicitHeight: chip.implicitHeight

    function show() {
        summary.aboutToOpen()
        popover.open()
    }
    function glyphOf(k) { return k === "host" ? "server" : k === "cloud" ? "cloud" : k === "local" ? "monitor" : "" }

    KitDropdown {
        id: chip
        objectName: "runOnSummaryChip"
        look: summary.look
        glyph: summary.glyphOf(summary.kind)
        text: summary.summaryText
        ink: summary.targetState === "not_running" || summary.targetState === "not_answering" ? summary.look.error : summary.look.text
        elide: Text.ElideRight
        open: popover.opened
        Accessible.name: qsTr("Where the workflow runs: %1").arg(summary.summaryText)
        onTapped: summary.show()
        HoverHandler { id: tipHover }
        ToolTip.visible: tipHover.hovered && !popover.opened
        ToolTip.delay: summary.look.tooltipDelay
        ToolTip.text: qsTr("Where the workflow runs. The default applies to the nodes it can run; a node can be set to run elsewhere from its header.")
    }

    Popup {
        id: popover
        objectName: "runOnPopover"
        parent: Overlay.overlay
        modal: true
        dim: false
        focus: true
        padding: 3 * summary.look.unit
        enter: null
        exit: null
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        width: Math.min(Math.max(44 * summary.look.unit, content.implicitWidth + 2 * padding), parent ? parent.width - 2 * summary.look.unit : 1000)
        onAboutToShow: {
            const at = chip.mapToItem(Overlay.overlay, 0, chip.height + summary.look.unit)
            x = Math.max(summary.look.unit, Math.min(at.x, Overlay.overlay.width - width - summary.look.unit))
            y = at.y
        }
        background: PopupSurface { look: summary.look }
        contentItem: ColumnLayout {
            id: content
            spacing: 2 * summary.look.unit
            Text {
                textFormat: Text.PlainText
                text: qsTr("Where this workflow runs")
                color: summary.look.text
                font.pixelSize: summary.look.textSize
                font.weight: Font.DemiBold
                Accessible.role: Accessible.Heading
            }
            RowLayout {
                spacing: 2 * summary.look.unit
                Text {
                    textFormat: Text.PlainText
                    text: qsTr("Default for AI nodes")
                    color: summary.look.label
                    font.pixelSize: summary.look.labelSize
                    Layout.fillWidth: true
                }
                RunOnChoice {
                    id: choice
                    bare: true
                    look: summary.look
                    entries: summary.entries
                    valueText: summary.valueText
                    targetState: summary.targetState
                    following: summary.following
                    onAboutToOpen: summary.aboutToOpen()
                    onPicked: value => summary.picked(value)
                }
            }
            // The workflow's choice made this computer's setting (#941), and the workflow back on Automatic, which follows it (Undo takes that back).
            KitChip {
                objectName: "runOnAlways"
                visible: summary.canSetDefault
                look: summary.look
                pill: true
                outlined: true
                text: qsTr("Always use on this computer")
                tip: qsTr("Sets Settings > General > Run AI nodes on. This workflow goes back to Automatic and follows it; nodes set to run elsewhere stay.")
                Layout.alignment: Qt.AlignRight
                onTapped: {
                    choice.forceActiveFocus() // the chip goes with the press: focus stays in the panel
                    summary.alwaysUse()
                }
            }
            Text {
                objectName: "runOnDefaultNote"
                textFormat: Text.PlainText
                visible: text !== ""
                text: summary.missingDefault !== "" ? qsTr("Your default place, \u201c%1\u201d, is not set up here: Automatic is used.").arg(summary.missingDefault)
                      : summary.isDefault ? qsTr("This is this computer's default.") : ""
                color: summary.look.label
                font.pixelSize: summary.look.labelSize
                wrapMode: Text.Wrap
                Layout.fillWidth: true
                Layout.preferredWidth: 0 // it wraps in the panel's width and never widens it
            }
            Text {
                textFormat: Text.PlainText
                visible: summary.differing.length > 0
                text: qsTr("Not on the default:")
                color: summary.look.label
                font.pixelSize: summary.look.labelSize
            }
            Repeater {
                model: summary.differing
                delegate: Rectangle {
                    id: row
                    required property var modelData
                    objectName: "runOnDifferingRow"
                    Layout.fillWidth: true
                    implicitHeight: 7 * summary.look.unit
                    radius: summary.look.unit
                    color: rowHover.hovered ? summary.look.menuRow : "transparent"
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("%1 runs on %2").arg(modelData.title).arg(modelData.text)
                    Keys.onReturnPressed: event => KitKeys.press(event, () => row.choose())
                    Keys.onEnterPressed: event => KitKeys.press(event, () => row.choose())
                    Keys.onSpacePressed: event => KitKeys.press(event, () => row.choose())
                    function choose() {
                        popover.close()
                        summary.nodeChosen(modelData.node)
                    }
                    RowLayout {
                        anchors { fill: parent; leftMargin: summary.look.unit; rightMargin: summary.look.unit }
                        spacing: summary.look.unit
                        Text {
                            text: row.modelData.title
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            color: summary.look.text
                            font.pixelSize: summary.look.labelSize
                            Layout.fillWidth: true
                        }
                        Glyph {
                            look: summary.look
                            // Points from the node to where it runs: the other way right to left.
                            name: Application.layoutDirection === Qt.RightToLeft ? "chevron-left" : "chevron-right"
                            color: summary.look.label
                        }
                        Glyph {
                            look: summary.look
                            name: summary.glyphOf(row.modelData.kind)
                            color: summary.look.label
                        }
                        Text {
                            text: row.modelData.text
                            textFormat: Text.PlainText
                            color: summary.look.text
                            font.pixelSize: summary.look.labelSize
                        }
                    }
                    Rectangle {
                        anchors.fill: parent
                        visible: row.activeFocus && FocusInput.keyboard
                        color: "transparent"
                        radius: parent.radius
                        border.width: 2
                        border.color: summary.look.accent
                    }
                    HoverHandler { id: rowHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: row.choose() }
                }
            }
            Text {
                textFormat: Text.PlainText
                visible: summary.services.length > 0
                text: qsTr("What each paid service would charge:")
                color: summary.look.label
                font.pixelSize: summary.look.labelSize
            }
            Repeater {
                model: summary.services
                delegate: Item {
                    id: service
                    required property var modelData
                    objectName: "runOnServiceCost"
                    Layout.fillWidth: true
                    implicitHeight: line.implicitHeight
                    Accessible.role: Accessible.StaticText
                    Accessible.name: qsTr("%1 would charge %2").arg(modelData.name).arg(modelData.text)
                    RowLayout {
                        id: line
                        anchors { left: parent.left; right: parent.right; top: parent.top }
                        spacing: 2 * summary.look.unit
                        Text {
                            objectName: "runOnServiceName"
                            text: service.modelData.name
                            textFormat: Text.PlainText
                            horizontalAlignment: Text.AlignLeft // set, so it mirrors: an implicit one follows the text's own direction, not the window's
                            elide: Text.ElideRight
                            color: summary.look.text
                            font.pixelSize: summary.look.labelSize
                            Layout.fillWidth: true
                        }
                        Text {
                            objectName: "runOnServiceAmount"
                            text: service.modelData.text
                            textFormat: Text.PlainText
                            color: summary.look.text
                            font.pixelSize: summary.look.labelSize
                        }
                    }
                }
            }
            Text {
                textFormat: Text.PlainText
                visible: summary.billed
                text: qsTr("RunPod bills while its pod is up.")
                color: summary.look.label
                font.pixelSize: summary.look.labelSize
                wrapMode: Text.Wrap
                Layout.fillWidth: true
            }
        }
    }
}
