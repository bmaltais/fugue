pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Shapes
import Fugue
import "../menu"

// The left bar (docs/ui-ergonomics.md, 2026-12-01; #159 for its first form; ComfyUI's sidebar rail, VS Code's Activity Bar, Blender's
// workspace tabs): one icon over a short word per row of the side panels table (App.sidePanels.panels), in groups with a line between
// them, so the way into every view and panel is something to see and press, not a key to know: Apps and Templates, This app and
// This graph, the tools (Nodes, Models, Workflows; Results while the App is on screen), Settings at the foot. It is the same bar
// in the graph and the App view.
//
// A row is a `panel` (a click opens it, a second closes it), an `action` (launches a command: Apps and Templates open their windows and
// are never lit; Results, Settings) or a `view` (This app, This graph: exactly one is lit, the rows say which). A lit or open row has a bar at the edge it opens from, a wash and
// its accent: three signs, so colour is not the only one; the word is bold too. A dimmed row still works (This app on a plain graph
// opens "No app yet"), and its tooltip says why it is dimmed; a row that is `enabled: false` (This app on an empty tab) is disabled, and its
// tooltip still says why.
// The row for This app has a corner arrow and a right-click that open its list (App.sidePanels.corner: Make an app or Edit app, Export
// for sharing, Open in its own window); the keys do the same (Menu, Shift+F10, Alt+Down on the row).
//
// Keys: Tab reaches each row in reading order, Up and Down (Home and End) move along the bar, Enter and Space press (each with no Ctrl, Shift or Alt), the ring is for
// keys only (FocusInput). In a window too short for the words the rows are icons alone, never under 26px, and Settings stays under them. It mirrors at the end edge in right-to-left, draws no animation (so reduced motion is unchanged), and its
// divider is the theme's `text` colour, the colour of the icons.
//
//   look; panels: the rows of App.sidePanels.panels (see SidePanels::panels)
//   tabRequested(tab): a panel row was pressed; the caller opens or closes it (the strip changes nothing)
//   actionRequested(command): an action or view row was pressed; the caller runs the command
//
// It is `stripWidth` wide (16.5u = 66px at the default size), as tall as it is given, and draws nothing of a panel.
Rectangle {
    id: strip
    objectName: "sideTabStrip"
    required property CanvasLook look
    property var panels: []
    signal tabRequested(string tab)
    signal actionRequested(string command)

    readonly property real u: look.unit
    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    readonly property real stripWidth: 16.5 * u
    width: stripWidth
    color: look.popup
    Accessible.role: Accessible.ToolBar
    Accessible.name: qsTr("Views and panels")
    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    // The edge toward the body.
    Rectangle {
        anchors { right: parent.right; top: parent.top; bottom: parent.bottom }
        width: 1
        color: strip.look.hairline
    }

    // The rows of one end, in table order. The tabs are made from the counts, not the list: the list is replaced whenever the lit view or the
    // open panel changes, and the tabs keep their focus.
    readonly property var topRows: panels.filter(p => p.edge === "top")
    readonly property var bottomRows: panels.filter(p => p.edge === "bottom")
    readonly property int topCount: topRows.length
    readonly property int bottomCount: bottomRows.length
    function rowsOf(edge: string): var { return edge === "top" ? topRows : bottomRows }
    readonly property int groupChanges: topRows.filter((p, i) => i > 0 && topRows[i - 1].group !== p.group).length
    // A row is 14u (56px) tall, down to 11u (44px) when the window is too short for them all; shorter than that (a tiled window, large
    // text) the words go and the rows take what there is.
    readonly property real roomy: (height - 2 * u - groupChanges * (4 * u + 1)) / Math.max(1, panels.length)
    readonly property bool words: roomy >= 11 * u
    readonly property real dividerGap: words ? 2 * u : u / 2 // each side of a line
    readonly property real dividerHeight: 2 * dividerGap + 1
    readonly property real tabSize: words ? Math.floor(Math.min(14 * u, roomy))
                                          : Math.max(26, Math.floor(Math.min(11 * u, (height - 2 * u - groupChanges * dividerHeight) / Math.max(1, panels.length))))
    // Where each top row starts and where each line sits: one place that knows, so the rows, the lines, the lit bar and the corner agree
    // (a Column with a line in every row made forty more items than the window has to carry).
    readonly property var topLayout: {
        const ys = [], lines = []
        let y = u
        for (let i = 0; i < topRows.length; ++i) {
            if (i > 0 && topRows[i - 1].group !== topRows[i].group) {
                lines.push(y + dividerGap)
                y += dividerHeight
            }
            ys.push(y)
            y += tabSize
        }
        return {ys, lines}
    }
    // The tab buttons, for the arrow keys.
    property var items: []
    function reachable(): var {
        return strip.items.filter(item => item && item.visible && item.enabled).sort((a, b) => a.y - b.y)
    }
    function step(from: Item, delta: int) {
        const list = strip.reachable()
        const at = Math.max(0, Math.min(list.length - 1, list.indexOf(from) + delta))
        if (list[at])
            list[at].forceActiveFocus(Qt.TabFocusReason)
    }
    function stepTo(last: bool) {
        const list = strip.reachable()
        if (list.length > 0)
            list[last ? list.length - 1 : 0].forceActiveFocus(Qt.TabFocusReason)
    }

    // The corner list, made from the file the first time it opens, as the tabs' menu is. It opens beside the bar, at the top of This app's
    // row, on the side away from the bar's edge (the right; the left in right-to-left), never over the rows.
    property var cornerMenu: null
    function openCorner(byKey: bool) {
        if (!strip.cornerMenu)
            strip.cornerMenu = Qt.createComponent("../menu/CommandMenu.qml").createObject(strip, {objectName: "sideCornerMenu"})
        const menu = strip.cornerMenu
        menu.close()
        menu.items = App.sidePanels.corner()
        menu.byKey = byKey
        ;(menu.contentItem as ListView).forceLayout()
        const y = strip.cornerIndex >= 0 ? (strip.topLayout.ys[strip.cornerIndex] ?? 0) : 0
        menu.popupFit(strip, strip.rightToLeft ? -menu.implicitWidth : strip.stripWidth, y, 0, 0)
    }

    // Qt gives a disabled item no hover (#281), so the bar itself watches for one and shows its tip.
    readonly property Item offRow: {
        const at = offHover.point.position
        return offHover.hovered ? strip.items.find(item => item && !item.enabled && item.contains(item.mapFromItem(strip, at))) ?? null : null
    }
    HoverHandler { id: offHover; blocking: false }

    // One row: the same look and keys for a panel, an action and a view; only what a press asks for differs.
    component Tab: Rectangle {
        id: tab
        required property int index
        // Which end's group this tab is in; `index` counts within it.
        property string edge: "top"
        readonly property var info: strip.rowsOf(edge)[index]
        readonly property bool open: info.open === true
        readonly property bool dim: info.dim === true
        readonly property bool hasCorner: info.corner === true
        readonly property string keyText: info.keys && info.keys.length > 0 ? info.keys[0] : ""
        // What the tooltip says: the name (or why it is dimmed), and the key that does the same.
        readonly property string tip: keyText !== "" ? qsTr("%1 (%2)").arg(info.tip).arg(keyText) : info.tip
        readonly property color ink: open ? strip.look.accent : hover.hovered || activeFocus ? strip.look.text : strip.look.label
        function press() {
            if (info.kind === "panel")
                strip.tabRequested(info.tab)
            else
                strip.actionRequested(info.command)
        }
        objectName: "sideTab-" + info.tab
        enabled: info.enabled === true
        x: strip.rightToLeft ? 1 : 0
        y: edge === "top" ? (strip.topLayout.ys[index] ?? 0) : strip.height - strip.u - strip.tabSize
        width: strip.stripWidth - 1
        height: strip.tabSize
        color: open ? strip.look.selectedRow : hover.hovered ? strip.look.menuRow : "transparent"
        // The ring is for the keyboard (FocusInput), inside the row.
        border.width: activeFocus && FocusInput.keyboard ? 2 : 0
        border.color: strip.look.accent
        activeFocusOnTab: true
        Accessible.role: Accessible.Button
        Accessible.name: info.word
        Accessible.description: tip
        Accessible.checkable: info.kind !== "action"
        Accessible.checked: open
        Accessible.onPressAction: tab.press()
        Component.onCompleted: strip.items = strip.items.concat([tab])
        Component.onDestruction: strip.items = strip.items.filter(item => item !== tab)
        Text {
            textFormat: Text.PlainText
            id: glyph
            anchors.horizontalCenter: parent.horizontalCenter
            // The glyph sits above the middle and the word below it, half a unit apart; alone, in the middle.
            y: strip.words ? parent.height / 2 + strip.u * 0.5 - 2 - height : (parent.height - height) / 2
            text: strip.look.glyph(tab.info.glyph)
            font.family: strip.look.iconFont
            font.pixelSize: 24
            color: tab.ink
            opacity: tab.dim ? 0.65 : 1
        }
        Text {
            visible: strip.words
            anchors { horizontalCenter: parent.horizontalCenter; top: glyph.bottom; topMargin: strip.u / 2 }
            width: Math.min(implicitWidth, strip.stripWidth - 2 * strip.u)
            text: tab.info.word
            textFormat: Text.PlainText
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignHCenter
            font.pixelSize: strip.look.labelSize
            font.weight: tab.open ? Font.DemiBold : Font.Normal
            color: tab.ink
            opacity: tab.dim ? 0.65 : 1
        }
        HoverHandler {
            id: hover
            cursorShape: Qt.PointingHandCursor
        }
        ToolTip.visible: hover.hovered || strip.offRow === tab
        ToolTip.text: tab.tip
        ToolTip.delay: App.theme.look.tooltipDelay
        TapHandler {
            gesturePolicy: TapHandler.WithinBounds
            onTapped: tab.press()
        }
        // Right click: the corner list, on the row that has one.
        TapHandler {
            enabled: tab.hasCorner
            acceptedButtons: Qt.RightButton
            gesturePolicy: TapHandler.WithinBounds
            onTapped: strip.openCorner(false)
        }
        Keys.onShortcutOverride: event => {
            // The keys that open the corner list are the row's while it has the focus, not the window's.
            if (tab.hasCorner && (event.key === Qt.Key_Menu || (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier))
                                  || (event.key === Qt.Key_Down && (event.modifiers & Qt.AltModifier))))
                event.accepted = true
            // Home and End are the bar's here, not the window's Fit and the like; with Ctrl, Shift or Alt they are the window's.
            if (tab.bare(event) && (event.key === Qt.Key_Home || event.key === Qt.Key_End))
                event.accepted = true
        }
        function bare(event: var): bool { return (event.modifiers & ~Qt.KeypadModifier) === 0 }
        Keys.onPressed: event => {
            const alt = (event.modifiers & Qt.AltModifier) !== 0
            if (tab.hasCorner && (event.key === Qt.Key_Menu || (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier))
                                  || (event.key === Qt.Key_Down && alt))) {
                strip.openCorner(true)
            } else if (!tab.bare(event)) {
                return
            } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
                tab.press()
            } else if (event.key === Qt.Key_Down) {
                strip.step(tab, 1)
            } else if (event.key === Qt.Key_Up) {
                strip.step(tab, -1)
            } else if (event.key === Qt.Key_Home) {
                strip.stepTo(false)
            } else if (event.key === Qt.Key_End) {
                strip.stepTo(true)
            } else {
                return
            }
            event.accepted = true
        }
    }
    Repeater {
        model: strip.topCount
        delegate: Tab { edge: "top" }
    }
    // The foot, at the lower end (Settings alone).
    Repeater {
        model: strip.bottomCount
        delegate: Tab { edge: "bottom" }
    }
    // The lines between groups: the theme's `text` colour, the icons', 60% of the bar's width.
    Repeater {
        model: strip.groupChanges
        delegate: Rectangle {
            required property int index
            objectName: "sideTabDivider"
            x: strip.stripWidth * 0.2
            y: strip.topLayout.lines[index] ?? 0
            width: strip.stripWidth * 0.6
            height: 1
            color: strip.look.text
        }
    }
    // The mark of each lit or open row (a lit view and an open panel can both be): a bar on the edge it opens from, over its wash.
    readonly property var openRows: topRows.map((p, i) => p.open === true ? i : -1).filter(i => i >= 0)
    Repeater {
        model: strip.openRows
        delegate: Rectangle {
            required property int modelData
            objectName: "sideTabBar"
            x: strip.rightToLeft ? strip.stripWidth - width : 0
            y: strip.topLayout.ys[modelData] ?? 0
            width: 3
            height: strip.tabSize
            color: strip.look.accent
        }
    }
    // The corner arrow of the row that has a list (This app): a small triangle inside its end corner, as Photoshop and PhotoCraft mark a
    // tool that has a flyout, in the row's ink. Its target is larger than the mark, so a press there opens the list and does not switch.
    readonly property int cornerIndex: topRows.findIndex(p => p.corner === true)
    Item {
        id: corner
        objectName: "sideTabCorner"
        visible: strip.cornerIndex >= 0
        readonly property real size: Math.min(strip.tabSize, Math.max(24, 6 * strip.u))
        width: size
        height: size
        x: strip.rightToLeft ? 1 : strip.stripWidth - 1 - width
        y: strip.cornerIndex >= 0 ? (strip.topLayout.ys[strip.cornerIndex] ?? 0) + strip.tabSize - height : 0
        Accessible.role: Accessible.ButtonMenu
        Accessible.onPressAction: strip.openCorner(true)
        Accessible.name: qsTr("List for %1").arg(strip.cornerIndex >= 0 ? strip.topRows[strip.cornerIndex].word : "")
        // One shape, not a clipped square: the window's item budget (tests/workspace/data/default-window.txt) is unchanged.
        Shape {
            id: mark
            readonly property real inset: strip.u
            width: 1.5 * strip.u
            height: width
            x: strip.rightToLeft ? inset : corner.width - inset - width
            y: corner.height - inset - height
            preferredRendererType: Shape.CurveRenderer
            opacity: strip.topRows[strip.cornerIndex]?.dim === true ? 0.65 : 1 // as the row's glyph
            // The right angle sits in the mark's end bottom corner.
            ShapePath {
                strokeColor: "transparent"
                fillColor: cornerHover.hovered ? strip.look.text
                    : strip.topRows[strip.cornerIndex]?.open === true ? strip.look.accent : strip.look.label
                startX: strip.rightToLeft ? 0 : mark.width
                startY: 0
                PathLine { x: strip.rightToLeft ? 0 : mark.width; y: mark.height }
                PathLine { x: strip.rightToLeft ? mark.width : 0; y: mark.height }
            }
        }
        HoverHandler { id: cornerHover; cursorShape: Qt.PointingHandCursor }
        TapHandler {
            gesturePolicy: TapHandler.WithinBounds
            onTapped: strip.openCorner(false)
        }
    }
}
