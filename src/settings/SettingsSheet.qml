pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas"
import "../kit"

// Settings inside the main window (#942): a large sheet over the canvas, in the frame of the Templates and Apps windows (1200 x 800 at
// most, the scrim, the level 3 shadow, the same fade). The pages and their keys are SettingsPanel.qml; its "Open in its own window"
// moves Settings to SettingsWindow.qml (Main.qml). Made by Main.qml the first time and kept, so it opens on the page it was left on.
// Opening focuses the page's tab; Escape closes (a popup inside first) and the focus goes back to what had it, the canvas. A press on
// the scrim does not close it: a field saves when the keyboard leaves it, and a stray click must not save a half-typed key. A question or
// the model setup that opens while it is shown is a later popup of the same window, so it stacks over it.
Popup {
    id: sheet
    objectName: "settingsSheet"
    required property SettingsModel model
    property alias page: panel.page
    readonly property string openService: panel.openService
    function openServiceRow(name: string) { panel.openServiceRow(name) }
    function startPod(name: string) { panel.startPod(name) }
    signal popOutRequested()

    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit

    parent: Overlay.overlay
    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 0
    // The panel takes Escape (SettingsPanel.qml), after whatever inside it has had it; nothing else closes it from outside.
    closePolicy: Popup.NoAutoClose
    width: Math.min(1200, (parent ? parent.width : 960) - 12 * u)
    height: Math.min(800, (parent ? parent.height : 640) - 12 * u)
    Overlay.modal: Rectangle { color: sheet.look.scrim }
    background: Item {
        Shadow { target: box; level: 3; look: sheet.look }
        Item { id: box; anchors.fill: parent }
    }
    enter: Transition {
        NumberAnimation { property: "opacity"; from: 0; to: 1; duration: sheet.look.params.durColor * 1.4; easing.type: Easing.BezierSpline; easing.bezierCurve: [0.2, 0, 0, 1, 1, 1] }
        NumberAnimation { property: "scale"; from: 0.97; to: 1; duration: sheet.look.params.durColor * 1.4; easing.type: Easing.BezierSpline; easing.bezierCurve: [0.2, 0, 0, 1, 1, 1] }
    }
    exit: Transition {
        NumberAnimation { property: "opacity"; to: 0; duration: sheet.look.params.durColor * 0.9; easing.type: Easing.OutCubic }
    }
    KitFocusKeep { popup: sheet }

    // Asked for, at the page named (none: the page it had); asked while open, it turns to it.
    function present(pageId: string) {
        if (pageId !== "")
            panel.page = pageId
        if (opened)
            panel.begin()
        else
            open()
    }
    onOpened: panel.begin()

    contentItem: SettingsPanel {
        id: panel
        model: sheet.model
        inSheet: true
        focus: true
        cardRadius: sheet.look.params.areaLayout === "panes" ? 0 : sheet.look.params.cornerCard * sheet.u
        onCloseRequested: sheet.close()
        onPopOutRequested: sheet.popOutRequested()
    }
}
