pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// One control panel on the canvas (spec 4.5.2), in world coordinates: a header with the title and the panel's menu, then its
// sections as columns side by side. Its size follows from what it holds. It takes every press, hover and wheel over it
// (FugueCanvas keeps the canvas's own hit tests off it), so nothing under it is reached. Like a node's face it is never mirrored.
//
// The pointer drags it by its header. By the keys (F6 comes in), Tab and Shift+Tab walk its controls, the Menu key opens its menu,
// Delete takes the item off, Escape goes back to the canvas.
Item {
    id: root

    required property var panel      // an entry of CanvasModel.panels
    required property var canvasView // the FugueCanvas
    required property int values     // bumps when a node's data changes: the items read their value again
    readonly property CanvasLook look: canvasView.look
    readonly property var model: canvasView.model
    readonly property real u: look.unit
    // Below the readable zoom the controls give way to flat bars, and the title grows as a Frame's does.
    readonly property bool full: canvasView.tier === 0
    readonly property string panelId: panel.id
    // A move changes the panel's place alone: what it holds is read again only when this text changes, so no control is remade
    // under a drag or while it is typed into.
    readonly property string shapeText: JSON.stringify(panel.sections)
    readonly property var sections: JSON.parse(shapeText)
    readonly property real pad: 3 * u
    readonly property real columnWidth: 72 * u
    readonly property real headerHeight: 8 * u
    // A colored panel or section is drawn as a Frame of that color is: its fill, edge and title ink (look.role).
    readonly property var role: panel.color !== "" ? look.role(panel.color) : null
    readonly property color titleInk: role ? role.frameTitle : look.text

    objectName: "controlPanel-" + panelId
    x: panel.x
    y: panel.y
    width: Math.max(1, sections.length) * (columnWidth + 2 * pad)
    height: headerHeight + columns.height + pad

    readonly property bool renaming: canvasView.renamingPanel === panelId && canvasView.renamingSection < 0

    // The pointer or the keys take hold of the panel: what the canvas has open goes, a field typed into ends, and the panel
    // comes in front of the others.
    function take() {
        canvasView.closeWarnings()
        if (canvasView.dropChoice.node !== undefined)
            canvasView.chooseDrop(null)
        if (canvasView.Window.activeFocusItem)
            canvasView.Window.activeFocusItem.focus = false
        canvasView.forceActiveFocus()
        canvasView.frontPanel = panelId
    }
    // Opens the panel's menu (`section` -1) or a section's at a point of `from`.
    function openMenu(section, from, x, y, byKey) {
        const at = from.mapToItem(canvasView, x, y)
        canvasView.panelMenuRequested(panelId, section, at.x, at.y, byKey)
    }
    function renameSection(section) {
        canvasView.renamingSection = section
        canvasView.renamingPanel = panelId
    }
    function endRename() {
        canvasView.renamingPanel = ""
        canvasView.renamingSection = -1
    }

    // --- the keys ---

    function items() {
        const found = []
        for (let s = 0; s < sectionRepeater.count; ++s) {
            for (const child of sectionRepeater.itemAt(s)?.children ?? [])
                if (child instanceof ControlPanelItem)
                    found.push(child)
        }
        return found
    }
    // What Tab stops at, in reading order. The panel walks them itself, and none is in the window's own Tab chain
    // (activeFocusOnTab false): that chain would take Tab at the focused control, before the panel, and lead out of it.
    function stops() {
        let found = [menuButton]
        for (const entry of items())
            found = found.concat(entry.stops())
        return found.filter(s => s.visible && s.enabled)
    }
    function focusedStop() { return stops().indexOf(Window.activeFocusItem) }
    function focusStop(at) {
        const all = stops()
        if (all.length === 0)
            return
        const stop = all[((at % all.length) + all.length) % all.length]
        if (Window.activeFocusItem && Window.activeFocusItem !== stop)
            Window.activeFocusItem.focus = false
        stop.forceActiveFocus()
    }
    // Where F6 lands: the first control, else the panel's menu button.
    function focusFirst() {
        const first = items().find(entry => entry.control !== null)
        focusStop(first ? stops().indexOf(first.control) : 0)
    }
    function holdsFocus() {
        for (let item = Window.activeFocusItem; item; item = item.parent)
            if (item === root)
                return true
        return false
    }
    // Tab from a field typed into: on from the control that holds the field.
    function tabFrom(control, step) {
        focusStop(stops().indexOf(control) + step)
        return true
    }
    function leave() {
        if (Window.activeFocusItem)
            Window.activeFocusItem.focus = false
        canvasView.forceActiveFocus()
    }
    // Takes an item off; with the keys, they stay where it was.
    function removeItem(section, row) {
        const at = focusedStop()
        const view = canvasView, id = panelId
        model.removePanelItem(id, section, row)
        if (at >= 0)
            Qt.callLater(() => view.focusPanelStop(id, at))
    }
    function focusedEntry() {
        const focused = Window.activeFocusItem
        return items().find(entry => entry.stops().indexOf(focused) >= 0) ?? null
    }
    readonly property int chord: Qt.ShiftModifier | Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier
    function menuKey(event) {
        const held = event.modifiers & chord
        return (event.key === Qt.Key_Menu && held === 0) || (event.key === Qt.Key_F10 && held === Qt.ShiftModifier)
    }
    readonly property var ownKeys: [Qt.Key_Tab, Qt.Key_Backtab, Qt.Key_Escape, Qt.Key_Return, Qt.Key_Enter, Qt.Key_Space, Qt.Key_Delete,
                                    Qt.Key_Backspace, Qt.Key_Left, Qt.Key_Right, Qt.Key_Up, Qt.Key_Down]
    // Whether a key press is the panel's: one of ownKeys alone, Shift with Tab, Alt+Down, or a menu key. Any other chord stays the
    // window's (Ctrl+Return runs).
    function takes(event) {
        const held = event.modifiers & chord
        if (menuKey(event))
            return true
        if (held === Qt.ShiftModifier)
            return event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab
        if (held === Qt.AltModifier)
            return event.key === Qt.Key_Down
        return held === 0 && ownKeys.indexOf(event.key) >= 0
    }
    // Before the window's shortcuts: Tab is the node search's and Delete the selection's on the canvas, the panel's while it has the keys.
    Keys.onShortcutOverride: event => event.accepted = takes(event)
    Keys.onPressed: event => {
        if (!takes(event))
            return
        if (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab) {
            const back = event.key === Qt.Key_Backtab || (event.modifiers & Qt.ShiftModifier) !== 0
            focusStop(focusedStop() + (back ? -1 : 1))
        } else if (event.key === Qt.Key_Escape) {
            leave()
        } else if (menuKey(event)) {
            const from = Window.activeFocusItem ?? menuButton
            openMenu(-1, from, 0, from.height, true)
        } else if (event.key === Qt.Key_Delete || event.key === Qt.Key_Backspace) {
            const entry = focusedEntry()
            if (entry)
                removeItem(entry.section, entry.row)
        }
        event.accepted = true
    }

    // --- what is drawn ---

    Shadow {
        target: surface
        look: root.look
        level: 2
        visible: root.full
    }
    Rectangle {
        id: surface
        anchors.fill: parent
        radius: Math.round(root.look.params.cornerGroup * root.u)
        color: root.role ? root.role.frame : Qt.tint(root.look.body, root.look.kitGroup)
        // One screen pixel at least: zoomed out, a world pixel is too thin to show where the panel ends.
        border.width: root.full ? 1 : Math.ceil(1 / root.canvasView.zoom)
        border.color: root.role ? root.role.frameEdge : root.look.hairlineStrong
    }
    // Under everything of the panel: what no control takes is taken here.
    MouseArea {
        objectName: "controlPanelArea"
        anchors.fill: parent
        acceptedButtons: Qt.AllButtons
        hoverEnabled: true
        onPressed: mouse => {
            root.take()
            if (mouse.button === Qt.RightButton)
                root.openMenu(-1, this, mouse.x, mouse.y, false)
        }
        onWheel: wheel => wheel.accepted = true
    }
    MouseArea {
        id: header
        objectName: "controlPanelHeader"
        width: parent.width
        height: root.headerHeight
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        property point start
        property bool moving: false
        function drop() {
            if (moving)
                root.model.endMove()
            moving = false
        }
        onPressed: mouse => {
            root.take()
            start = mapToItem(root.parent, mouse.x, mouse.y)
            if (mouse.button === Qt.RightButton)
                root.openMenu(-1, this, mouse.x, mouse.y, false)
        }
        onPositionChanged: mouse => {
            if (!(pressedButtons & Qt.LeftButton))
                return
            const at = mapToItem(root.parent, mouse.x, mouse.y)
            const dx = at.x - start.x, dy = at.y - start.y
            if (!moving) {
                if (Math.hypot(dx, dy) * root.canvasView.zoom < Application.styleHints.startDragDistance)
                    return
                moving = true
                root.model.beginPanelMove(root.panelId)
            }
            root.model.moveBy(dx, dy)
        }
        onReleased: drop()
        onCanceled: drop()
        onDoubleClicked: mouse => {
            if (mouse.button === Qt.LeftButton)
                root.renameSection(-1)
        }
    }
    Text {
        objectName: "controlPanelTitle"
        visible: root.full && !root.renaming
        x: root.pad
        width: parent.width - root.pad - menuButton.width - 2 * root.u
        height: root.headerHeight
        verticalAlignment: Text.AlignVCenter
        horizontalAlignment: Text.AlignLeft
        text: root.panel.title !== "" ? root.panel.title : qsTr("Panel")
        elide: Text.ElideRight
        textFormat: Text.PlainText
        color: root.titleInk
        font.pixelSize: root.look.textSize + 1
        font.weight: Font.DemiBold
    }
    Loader {
        active: root.renaming
        x: root.pad
        y: Math.round((root.headerHeight - height) / 2)
        width: parent.width - root.pad - menuButton.width - 2 * root.u
        sourceComponent: TitleEditor {
            initial: root.panel.title
            color: root.titleInk
            selectionColor: root.look.accent
            font.pixelSize: root.look.textSize + 1
            font.weight: Font.DemiBold
            onDone: keep => {
                if (keep)
                    root.model.renamePanel(root.panelId, text)
                root.endRename()
            }
        }
    }
    ViewButton {
        id: menuButton
        objectName: "controlPanelMenu"
        activeFocusOnTab: false
        visible: root.full
        anchors.right: parent.right
        anchors.rightMargin: root.u
        y: Math.round((root.headerHeight - height) / 2)
        width: height
        look: root.look
        glyph: "ellipsis"
        tip: qsTr("Panel menu")
        compact: true
        flat: true
        onTapped: root.openMenu(-1, this, 0, height, activeFocus)
    }
    Rectangle {
        visible: root.full
        x: 1
        y: root.headerHeight - 1
        width: parent.width - 2
        height: 1
        color: root.role ? root.role.frameEdge : root.look.hairline
    }

    // A section's color fills its column, under what the column holds.
    Repeater {
        model: root.sections.length
        delegate: Rectangle {
            required property int index
            readonly property string name: root.sections[index]?.color ?? ""
            readonly property var role: name !== "" ? root.look.role(name) : null
            objectName: "controlPanelSectionFill"
            visible: role !== null
            x: index * (root.columnWidth + 2 * root.pad) + root.u
            y: root.headerHeight + root.u / 2
            width: root.columnWidth + 2 * root.pad - 2 * root.u
            height: root.height - y - root.u
            radius: root.look.smallCorner
            color: role ? role.frame : "transparent"
            border.width: 1
            border.color: role ? role.frameEdge : "transparent"
        }
    }

    Row {
        id: columns
        x: root.pad
        y: root.headerHeight
        spacing: 2 * root.pad
        Repeater {
            id: sectionRepeater
            model: root.sections.length
            delegate: Column {
                id: column
                required property int index
                readonly property var section: root.sections[index] ?? ({title: "", items: []})
                readonly property color ink: (section.color ?? "") !== "" ? root.look.role(section.color).frameTitle : root.titleInk
                readonly property bool titled: root.sections.length > 1 || section.title !== ""
                readonly property bool renaming: root.canvasView.renamingPanel === root.panelId && root.canvasView.renamingSection === index
                width: root.columnWidth
                topPadding: root.u
                spacing: 2 * root.u

                Item {
                    visible: column.titled
                    width: column.width
                    height: 6 * root.u
                    MouseArea {
                        objectName: "controlPanelSectionArea"
                        anchors.fill: parent
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        onPressed: mouse => {
                            root.take()
                            if (mouse.button === Qt.RightButton)
                                root.openMenu(column.index, this, mouse.x, mouse.y, false)
                        }
                        onDoubleClicked: mouse => {
                            if (mouse.button === Qt.LeftButton)
                                root.renameSection(column.index)
                        }
                    }
                    Text {
                        objectName: "controlPanelSectionTitle"
                        visible: root.full && !column.renaming
                        anchors.fill: parent
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignLeft
                        text: column.section.title !== "" ? column.section.title : qsTr("Section %1").arg(column.index + 1)
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                        color: column.section.title !== "" ? column.ink : root.look.label
                        font.pixelSize: root.look.labelSize
                        font.weight: Font.DemiBold
                    }
                    Loader {
                        active: column.renaming
                        width: parent.width
                        anchors.verticalCenter: parent.verticalCenter
                        sourceComponent: TitleEditor {
                            initial: column.section.title
                            color: column.ink
                            selectionColor: root.look.accent
                            font.pixelSize: root.look.labelSize
                            font.weight: Font.DemiBold
                            onDone: keep => {
                                if (keep)
                                    root.model.renamePanelSection(root.panelId, column.index, text)
                                root.endRename()
                            }
                        }
                    }
                }
                Repeater {
                    model: column.section.items.length
                    delegate: ControlPanelItem {
                        required property int index
                        panelRoot: root
                        canvasView: root.canvasView
                        values: root.values
                        section: column.index
                        row: index
                        item: column.section.items[index] ?? ({node: "", input: "", status: "node_missing"})
                        width: column.width
                    }
                }
                Text {
                    objectName: "controlPanelEmpty"
                    visible: root.full && column.section.items.length === 0
                    width: column.width
                    height: Math.max(12 * root.u, implicitHeight)
                    verticalAlignment: Text.AlignVCenter
                    horizontalAlignment: Text.AlignLeft
                    wrapMode: Text.Wrap
                    text: qsTr("Right-click an input or a result on a node and choose Add to panel.")
                    textFormat: Text.PlainText
                    color: root.look.label
                    font.pixelSize: root.look.captionSize
                }
            }
        }
    }
    Repeater {
        model: root.sections.length - 1
        delegate: Rectangle {
            required property int index
            x: (index + 1) * (root.columnWidth + 2 * root.pad)
            y: root.headerHeight + root.u
            width: 1
            height: root.height - y - root.pad
            color: root.look.hairline
        }
    }

    // Zoomed out, the title over the panel at least 10 px on screen, as a Frame's.
    Rectangle {
        visible: !root.full
        x: root.pad
        y: root.u
        width: Math.min(farTitle.implicitWidth, root.width - 2 * root.pad)
        height: farTitle.implicitHeight
        color: surface.color
        Text {
            id: farTitle
            width: parent.width
            text: root.panel.title !== "" ? root.panel.title : qsTr("Panel")
            elide: Text.ElideRight
            textFormat: Text.PlainText
            color: root.titleInk
            font.pixelSize: Math.min(root.canvasView.frameTitleWorld, root.height / 2)
            font.weight: Font.DemiBold
        }
    }
}
