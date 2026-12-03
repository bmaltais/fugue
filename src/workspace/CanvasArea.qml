pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../canvas"

// The Canvas view in an area (#217 slice 1, spec 12.16): CanvasView.qml with the context the File > Canvas… dialog
// gives it (CanvasViewDialog.qml): the session's store, the document and the Graph's selection (the view follows the
// selected Canvas Region node, which also moves it to that node's canvas, or finds one itself). The canvas it shows is
// the area's state ({"canvasId"}), kept with the layout, so a window opens on the canvas each area last showed.
AreaView {
    id: root
    objectName: "canvasArea"
    readonly property alias view: content
    property var edits: App.canvasModel.widgets
    property var selection: App.canvasModel.selection
    // It follows a Region node (the one selected, or the one of its canvas): the document's steps show here (Main.qml regionShown).
    readonly property bool followsRegion: content.followNode !== "" || content.followTarget !== ""

    // The area's own ground, the File > Canvas… dialog's surface color (nothing else draws behind an area), and the
    // dialog's 2u inset, so the view reads the same in both hosts.
    Rectangle {
        anchors.fill: parent
        color: App.theme.look.popup
    }
    CanvasView {
        id: content
        anchors.fill: parent
        anchors.margins: 2 * App.theme.look.unit
        look: App.theme.look
        canvasId: root.areaState?.canvasId ?? ""
        edits: root.edits
        selection: root.selection
        focus: true
        // Its menus are in the area's header (AreaHeader.qml), as the Graph's are, not in the view.
        ownMenus: false
    }
    Component.onCompleted: {
        // A kept canvas that is gone: the newest, as a new view opens on.
        const rows = content.backend.canvases
        if (content.canvasId !== "" && !rows.some(row => row.id === content.canvasId))
            content.canvasId = rows.length > 0 ? rows[0].id : ""
        // What it opened on (the newest, with none kept) is kept once its area listens.
        Qt.callLater(root.keep)
        // The window's Edit rows over this area ask the view each time they are shown.
        App.workspace.setCanvasEditProbe(areaId, command => root.editEnabled(command))
    }
    function keep() {
        if (content.canvasId !== "")
            areaStateEdited({canvasId: content.canvasId})
    }
    // The window's Edit > Undo, Redo, Cut, Copy and Paste while this is the active area (Workspace::canvasEditRequested): the view's own
    // command, as its area header's Edit menu runs it, and the row is on when the view's row is. Paste is the picture's only: with just
    // nodes on the clipboard it is off and does nothing (the view's own Ctrl+V and Edit row hand nodes to the Graph, which may be hidden).
    function editEnabled(command) {
        const state = content.menuState(command)
        if (state !== undefined && !state.enabled)
            return false
        return command !== "canvas-view.paste-layer" || content.backend.clipboardHasPicture()
    }
    Connections {
        target: App.workspace
        function onCanvasEditRequested(area, command) {
            if (area !== root.areaId || !root.editEnabled(command))
                return
            if (command === "canvas-view.paste-layer")
                content.pasteLayer()
            else
                content.runTool(command)
        }
    }
    Component.onDestruction: App.workspace.setCanvasEditProbe(areaId, undefined)
    Connections {
        target: content.backend
        // The workspace keeps it only when it differs from what it has.
        function onCanvasChanged() { root.keep() }
    }
}
