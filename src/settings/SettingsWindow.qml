pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import Fugue
import "../canvas"
import "../kit"

// Settings as a window of its own (#748): resizable, movable, closable, and kept open beside the canvas (watching a RunPod pod's
// cost while the graph is edited). Made by Main.qml the first time it is asked for and kept; asking again raises it and turns it to the
// page asked for. The pages are SettingsPanel.qml.
//
// Its title is a fixed English one, "Fugue Settings": every window of the program has the same app id, so a window rule goes by
// the title, and a translated one would break the rule in another language (docs/ui-ergonomics.md, Settings window). It is a transient
// child of the main window (`transientParent`), which a compositor reads as a dialog: Hyprland and sway float it with no rule.
//
// Its size is remembered (settings_window_size.h); its place is the window manager's, as a Wayland program cannot place itself.
// Keys (the main window's shortcuts are not active here, and there is no second command UI: it would take the one global
// text-field state): Escape, Ctrl+W and the key of app.settings (Ctrl+,) close it; Ctrl+Q is the quit command (a question of the main window closes this window first, Question.qml); Ctrl+F is the page's search;
// Tab and the page keys are the panel's. A popup of the window takes Escape for itself, so Escape in a picker closes the picker only.
// Closing the main window closes this one and ends the program (Main.qml).
ApplicationWindow {
    id: win
    objectName: "settingsWindow"
    required property SettingsModel model
    property alias page: panel.page

    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    // No shortcut of any window fires here: Qt gives a transient parent's shortcuts to its child, and Tab would open the node search of the
    // main window (modal_guard.h). The window takes its keys itself, below.
    property bool ownKeys: true

    readonly property int defaultWidth: 880
    readonly property int defaultHeight: 600
    SettingsWindowSize { id: remembered }
    // What a next start opens at: what was kept, and then what was left behind this run.
    property int keptWidth: remembered.width > 0 ? remembered.width : defaultWidth
    property int keptHeight: remembered.height > 0 ? remembered.height : defaultHeight
    // A size is fitted to the screen it opens on (a size kept on a bigger one, or the default on a small one), never under the minimum.
    readonly property int availableWidth: Screen.desktopAvailableWidth > 0 ? Screen.desktopAvailableWidth : keptWidth
    readonly property int availableHeight: Screen.desktopAvailableHeight > 0 ? Screen.desktopAvailableHeight : keptHeight
    width: Math.max(minimumWidth, Math.min(keptWidth, availableWidth))
    height: Math.max(minimumHeight, Math.min(keptHeight, availableHeight))
    // The page list (36u and its margins) and a page of settings still read at this size.
    minimumWidth: Math.round(100 * u)
    minimumHeight: Math.round(80 * u)

    title: "Fugue Settings"
    color: roundedCard ? "transparent" : App.theme.background
    font.pixelSize: App.theme.textSize

    Material.theme: App.theme.light ? Material.Light : Material.Dark
    Material.accent: App.theme.accent
    Material.background: App.theme.background
    Material.foreground: App.theme.foreground

    // The window's outline is the rounded card inside it, as the app's own window (apps/AppWindow.qml): the window is transparent and the
    // card takes the Corners parameter. Without an alpha surface (the software renderer) or in the Flat panes layout it is square.
    readonly property bool roundedCard: GraphicsInfo.api !== GraphicsInfo.Software && look.params.areaLayout !== "panes"
    readonly property real cardRadius: roundedCard ? Math.min(look.params.cornerCard * u, 0.25 * Math.min(width, height)) : 0

    KitOverlayMirror { window: win } // its popups (the pickers, the questions) mirror right to left (kit/KitOverlayMirror.qml)

    // Asked for: shown, or raised if it is shown, at the page named (none: the page it had).
    function present(pageId: string) {
        if (pageId !== "")
            panel.page = pageId
        if (visible) {
            if (Qt.platform.pluginName === "xcb") // Wayland and the test platform have no raise: activating is what brings it forward there
                raise()
            requestActivate()
            panel.begin()
        } else {
            show()
        }
    }
    onVisibleChanged: {
        settled = false
        settleTimer.stop()
        if (visible) {
            settleTimer.restart()
            panel.begin()
        } else {
            flushSize()
            // Closed in any way (its close, Escape, the window manager's), its sheet goes with it: it would be asked for in this window, which is gone.
            if (App.settings && App.settings.modelSetup.open && App.settings.modelSetup.where === "settings")
                App.settings.modelSetup.skip()
        }
    }

    // The size is kept a moment after the last resize the person made, and when the window closes or the program quits. A size the
    // compositor gave (a tiling layout, a window rule, the configure that comes with the first show) is not theirs and is never kept: only a
    // change after the window has settled (`settled`, a moment after it is shown) counts. The fitted size at open is not kept either.
    property bool settled: false
    property bool sizedByPerson: false
    Timer { id: settleTimer; interval: 600; onTriggered: win.settled = true }
    Timer { id: sizeTimer; interval: 500; onTriggered: win.flushSize() }
    function flushSize() {
        sizeTimer.stop()
        if (!sizedByPerson || (width === keptWidth && height === keptHeight))
            return
        sizedByPerson = false
        remembered.remember(width, height)
        keptWidth = width
        keptHeight = height
    }
    function sized() {
        if (!visible || !settled || visibility === Window.Maximized || visibility === Window.FullScreen)
            return // a maximized window's size is the screen's, not a size to open at
        sizedByPerson = true
        sizeTimer.restart()
    }
    onVisibilityChanged: state => {
        if (state === Window.Maximized || state === Window.FullScreen) {
            sizeTimer.stop()
            sizedByPerson = false
        }
    }
    onWidthChanged: sized()
    onHeightChanged: sized()
    Connections {
        target: App.commands
        function onQuitting() { win.flushSize() } // the program ends with this window shown: a resize a moment old is kept too
    }

    Rectangle {
        anchors.fill: parent
        radius: win.cardRadius
        color: App.theme.background
    }
    // The keys. Escape closes the window, from any page and when nothing in it has the focus; a popup of the window has the focus and takes its
    // own. Ctrl+W, the key of app.settings and the quit command's are taken here, as key presses (`ownKeys`). Ctrl+F is the page's.
    FocusScope {
        anchors.fill: parent
        focus: true
        Keys.onEscapePressed: win.close()
        Keys.onPressed: event => {
            if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_W) {
                win.close()
            } else if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_F) {
                panel.findRequested()
            } else if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) { // never a bare letter: a field owns it
                const id = App.commands.ownerOfPress(event.key, event.modifiers)
                if (id === "app.settings")
                    win.close()
                else if (id === "app.quit")
                    App.commands.trigger("app.quit") // its question, if it asks one, closes this window first (Question.qml)
                else
                    return
            } else {
                return
            }
            event.accepted = true
        }
        SettingsPanel {
            id: panel
            anchors.fill: parent
            model: win.model
            cardRadius: win.cardRadius
            onCloseRequested: win.close()
        }
    }

    // Model folder setup from Settings > Folders (#619): made the first time it opens and shown here, never behind this window.
    property var modelSetupSheet: null
    Component {
        id: modelSetupComponent
        ModelSetupSheet { place: "settings" }
    }
    Connections {
        target: App.settings ? App.settings.modelSetup : null
        function onChanged() {
            if (App.settings.modelSetup.open && App.settings.modelSetup.where === "settings" && !win.modelSetupSheet)
                win.modelSetupSheet = modelSetupComponent.createObject(win.contentItem)
        }
    }
}
