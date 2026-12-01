pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas"
import "../kit"

// The Apps window (#388, #463, docs/ui-ergonomics.md 2026-12-01): the shelf (AppShelfView) as a dialog over whatever the body is, opened
// as Templates is (the left bar, Ctrl+Shift+A, File > All apps…, Fugue's mark, and at a start with nothing open when Settings > General says so).
// The same frame as the Templates window (1200 x 800 at most), so going from one to the other keeps it in place. A kit panel with a
// level 3 shadow; the focus opens on the search field, Escape clears it and then closes, and the header's close button does too. Made by
// Main.qml the first time app.show-all asks for it.
Popup {
    id: dialog
    objectName: "appsDialog"

    // An app's own window (AppPage): it has no Templates window to browse and no blank graph.
    property bool standalone: false
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit

    parent: Overlay.overlay
    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 0
    width: Math.min(1200, (parent ? parent.width : 960) - 12 * u)
    height: Math.min(800, (parent ? parent.height : 640) - 12 * u)
    Overlay.modal: Rectangle { color: dialog.look.scrim }
    background: Item {
        Shadow { target: box; level: 3; look: dialog.look }
        Item { id: box; anchors.fill: parent }
    }
    enter: Transition {
        NumberAnimation { property: "opacity"; from: 0; to: 1; duration: dialog.look.params.durColor * 1.4; easing.type: Easing.BezierSpline; easing.bezierCurve: [0.2, 0, 0, 1, 1, 1] }
        NumberAnimation { property: "scale"; from: 0.97; to: 1; duration: dialog.look.params.durColor * 1.4; easing.type: Easing.BezierSpline; easing.bezierCurve: [0.2, 0, 0, 1, 1, 1] }
    }
    exit: Transition {
        NumberAnimation { property: "opacity"; to: 0; duration: dialog.look.params.durColor * 0.9; easing.type: Easing.OutCubic }
    }
    KitFocusKeep { popup: dialog }
    // The cards as last read, at once; read again in the background once it is open: models and folders change outside Fugue.
    onAboutToShow: {
        App.appShelf.refresh()
        if (!App.workflows.templatesKnown)
            App.workflows.refreshTemplates()
        shelf.clearSearch()
    }
    onOpened: {
        shelf.focusSearch()
        App.workflows.loadHostModels()
        App.workflows.refreshTemplates()
    }
    Connections {
        target: App.workflows
        enabled: dialog.visible
        function onTemplateCardsChanged() { App.appShelf.refresh() }
    }
    // A copy made here opens too, and the dialog goes with it.
    Connections {
        target: App.appShelf
        enabled: dialog.visible
        function onChosen() { dialog.close() }
    }

    contentItem: AppShelfView {
        id: shelf
        look: dialog.look
        standalone: dialog.standalone
        onCloseRequested: dialog.close()
        onChosen: id => App.appShelf.choose(id)
    }
}
