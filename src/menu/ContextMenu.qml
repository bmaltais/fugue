pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../canvas"

// The canvas's context menus (#50, spec 12.3: right-click opens it): on a node the "node"
// menu, on a Frame the "frame" one, elsewhere the "canvas" one, from the command registry's trees (menus.h). On a wire or a tag the
// canvas or Frame menu is the same, with the "link" rows (Tag, the jump along the link) above it, and the selection is kept.
// A right-click on a node outside the selection selects it first, as in ComfyUI, so every command acts on the
// selection; inside the selection it is kept. The
// menu's commands see what it was opened on (CommandRegistry::target): {frame: id} on a
// Frame, so its colors apply there, and the world point, where Add node opens search.
// Shift+F10 or the Menu key (app.context-menu) opens it from the keys: on the selection
// when there is one, else at the pointer.
Item {
    id: root
    objectName: "contextMenu"

    required property FugueCanvas canvas
    property string kind: ""     // canvas, node or frame, the last one opened
    // Made from the file the first time it opens, so opening the window does not compile Menu's QML.
    property var menu: null

    // The topmost Frame under a world point, or "".
    function frameAt(x, y) {
        const frames = App.canvasModel.frames
        for (let i = frames.length - 1; i >= 0; --i) {
            const f = frames[i]
            if (x >= f.x && x <= f.x + f.width && y >= f.y && y <= f.y + f.height)
                return f.id
        }
        return ""
    }

    // Opens the menu `kind` (menus.h) at the canvas point (px, py) for the selection, as the
    // selection toolbar's "…" and color buttons do (#74).
    function openMenu(kind, px, py) {
        if (!root.menu)
            root.menu = Qt.createComponent("CommandMenu.qml").createObject(root, {objectName: "contextMenuPopup"})
        const menu = root.menu
        const selection = App.canvasModel.selection
        const target = selection.length > 0 ? {node: selection[0]} : {}
        root.kind = kind === "colors" ? "node" : kind
        menu.close()
        menu.target = target
        menu.items = App.commands.menu(kind, target)
        const p = canvas.mapToItem(root, px, py)
        menu.byKey = false
        menu.popupFit(root, p.x, p.y, 0, 0)
    }

    // A control panel's menu (4.5.2), `section` -1 for the panel's own: then Rename section, Delete section and Section colors
    // ask which, with a row per section, when it has more than one.
    function openPanel(panel, section, px, py, byKey) {
        const entry = App.canvasModel.panels.find(p => p.id === panel)
        if (!entry)
            return
        if (!root.menu)
            root.menu = Qt.createComponent("CommandMenu.qml").createObject(root, {objectName: "contextMenuPopup"})
        const menu = root.menu
        const target = {panel: panel}
        if (section >= 0)
            target.section = section
        const ask = section < 0 && entry.sections.length > 1
        let items = App.commands.menu("control-panel", target)
        items = items.map(row => {
            // The swatches of Section colors say which section they are for in `value`, as the section rows below do.
            if (row.perSection) {
                const swatches = s => row.items.map(c => c.command === undefined ? c : Object.assign({}, c, {value: s}))
                return {title: row.title, items: !ask ? swatches(Math.max(0, section))
                    : entry.sections.map((s, i) => ({title: sectionName(s, i), items: swatches(i)}))}
            }
            if (!ask || (row.command !== "control-panel.rename-section" && row.command !== "control-panel.delete-section"))
                return row
            // The row opens a submenu now, so it carries no ellipsis.
            return {title: row.label.replace("…", ""), items: entry.sections.map((s, i) => {
                const at = {panel: panel, section: i}
                const rows = App.commands.menu("control-panel", at)
                const found = rows.find(r => r.command === row.command)
                return Object.assign({}, found, {label: sectionName(s, i), value: i})
            })}
        })
        root.kind = "control-panel"
        menu.close()
        menu.target = target
        menu.items = items
        const p = canvas.mapToItem(root, px, py)
        menu.byKey = byKey
        menu.popupFit(root, p.x, p.y, 0, 0)
    }
    // A title in a menu row: a typed "&" is not an access key mark.
    function plain(title) { return title.replace(/&/g, "&&") }
    function sectionName(section, i) { return section.title !== "" ? plain(section.title) : qsTr("Section %1").arg(i + 1) }
    // The "Add to panel" rows of one input of a node, of its result (`input` empty), or of a Frame's switch (`frame`): each
    // panel (each of its sections, when it has more than one), then a new one. A panel that already shows it has its rows off.
    function panelRows(node, input, frame = "") {
        const base = App.commands.menu("control-panel-input", frame !== "" ? {frame: frame} : {node: node})[0]
        const row = (label, panel, section, enabled) =>
            Object.assign({}, base, {label: label, value: {input: input, frame: frame, panel: panel, section: section}, enabled: enabled})
        const rows = []
        for (const p of App.canvasModel.panels) {
            const there = p.sections.some(s => s.items.some(i => frame !== "" ? i.frame === frame
                                                                              : i.frame === "" && i.node === node && i.input === input))
            const title = p.title !== "" ? plain(p.title) : qsTr("Panel")
            if (p.sections.length === 1)
                rows.push(row(title, p.id, 0, !there))
            else
                rows.push({title: title, items: p.sections.map((s, i) => row(sectionName(s, i), p.id, i, !there))})
        }
        if (rows.length > 0)
            rows.push({separator: true})
        rows.push(row(qsTr("New panel"), "", 0, true))
        return rows
    }
    // A node's menu with "Add to panel" in it: for the input row pointed at, or the result (`onResult`), on top, with the other
    // rows that act on what is under the pointer; by the keys a row for the result and one per input of the one node, beside Frame
    // selection, so the menu's first rows stay where they are.
    function withAddToPanel(items, node, input, onResult, byKey) {
        if (input !== "" || onResult)
            return [{title: qsTr("Add to panel"), items: panelRows(node, input)}, {separator: true}].concat(items)
        const one = byKey && App.canvasModel.selection.length === 1
        const rows = one ? App.canvasModel.panelInputs(node).map(i => ({title: plain(i.label), items: panelRows(node, i.input)})) : []
        if (one && App.canvasModel.canShowResult(node)) {
            if (rows.length > 0)
                rows.unshift({separator: true})
            rows.unshift({title: qsTr("Result"), items: panelRows(node, "")})
        }
        // By the keys, the switch of the Frame the selection is in: a Frame takes no keys of its own.
        const frame = byKey ? App.canvasModel.frameOfSelection() : ""
        if (frame !== "") {
            if (rows.length > 0)
                rows.push({separator: true})
            rows.push({title: qsTr("Frame switch"), items: panelRows("", "", frame)})
        }
        const at = items.findIndex(row => row.command === "frame.make")
        if (rows.length === 0 || at < 0)
            return items
        return items.slice(0, at).concat([{title: qsTr("Add to panel"), items: rows}], items.slice(at))
    }

    // Opens the menu for what is at the canvas point (px, py).
    function openAt(px, py, byKey) {
        if (!root.menu)
            root.menu = Qt.createComponent("CommandMenu.qml").createObject(root, {objectName: "contextMenuPopup"})
        const menu = root.menu
        const w = canvas.toWorld(px, py)
        const node = App.canvasModel.nodeAt(w.x, w.y)
        const target = {x: w.x, y: w.y}
        let name = "" // the menu's tree: the kind, or the kind with the link rows (menus.h)
        // On a port: the commands that act on one (expose it on the group, 5.4) see which.
        const port = byKey ? ({}) : canvas.portUnder(px, py)
        if (port.node !== undefined) {
            target.port = port.port
            target.output = port.output
        }
        // On a list item's row (12.6): Move up, Move down and Disconnect act on that item.
        const item = byKey || node === "" ? ({}) : App.canvasModel.listItemAt(w.x, w.y)
        if (item.item !== undefined && item.item >= 0 && item.item < item.count) {
            target.port = item.port
            target.output = false
            target.item = item.item
            App.canvasModel.setItemFocus(item.node, item.port, item.item)
        } else if (!byKey) {
            App.canvasModel.clearItemFocus()
        }
        if (node !== "" || port.node !== undefined) {
            const hit = node !== "" ? node : port.node
            if (App.canvasModel.selection.indexOf(hit) < 0)
                App.canvasModel.select([hit], "replace")
            kind = "node"
            target.node = hit
        } else {
            const frame = frameAt(w.x, w.y)
            if (frame !== "")
                target.frame = frame
            kind = frame !== "" ? "frame" : "canvas"
            // On a wire or a tag (not by key): the link rows go on top and the menu is the one it was, the node selection kept. Tag acts
            // on that link (target.links) and the jump rows on the end the click was at (the input's for a wire, whose one source it goes to).
            const link = byKey || canvas.tier !== 0 ? ({}) : App.canvasModel.linkAt(w.x, w.y, 6 / canvas.zoom)
            if (link.row !== undefined) {
                const end = link.stub !== undefined ? link.stub : ({node: link.toNode, port: link.toPort, output: false, item: link.item})
                target.links = link.rows
                target.node = end.node
                target.port = end.port
                target.output = end.output
                target.item = end.item
                name = kind + "+link"
            }
        }
        menu.close()
        menu.target = target
        let items = App.commands.menu(name !== "" ? name : kind, target)
        if (kind === "node") {
            const under = byKey ? ({}) : App.canvasModel.inputRowAt(w.x, w.y)
            const onResult = !byKey && App.canvasModel.resultSlotAt(target.node, w.x, w.y) && App.canvasModel.canShowResult(target.node)
            items = withAddToPanel(items, target.node, under.input ?? "", onResult, byKey)
        }
        if (kind === "frame") {
            const at = items.findIndex(row => row.command === "frame.delete")
            if (at >= 0)
                items = items.slice(0, at).concat([{title: qsTr("Add to panel"), items: panelRows("", "", target.frame)}], items.slice(at))
        }
        menu.items = items
        const p = canvas.mapToItem(root, px, py)
        menu.byKey = byKey
        menu.popupFit(root, p.x, p.y, 0, 0)
    }

    Connections {
        target: App.commands
        function onWindowRequested(id) {
            if (id !== "app.context-menu")
                return
            const selection = App.canvasModel.selection
            let p
            if (selection.length > 0) {
                // Just inside the first selected node's header.
                const n = App.canvasModel.position(selection[0])
                p = Qt.point(root.canvas.panX + (n.x + 8) * root.canvas.zoom,
                             root.canvas.panY + (n.y + 8) * root.canvas.zoom)
            } else {
                const w = root.canvas.pointerWorld()
                p = Qt.point(root.canvas.panX + w.x * root.canvas.zoom, root.canvas.panY + w.y * root.canvas.zoom)
            }
            root.openAt(p.x, p.y, true)
        }
    }
}
