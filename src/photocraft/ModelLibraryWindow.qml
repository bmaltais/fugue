pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import Fugue
import "../canvas"
import "../kit"
import "../panels"

// Fugue's Model library (the M panel of the full window: ModelLibraryPanel, the model files by family with the Recommended mark, the size and
// folder of each, a search) in a window of its own, for the PhotoCraft panel's "Model library…" (#847): `fugue photocraft` has no full window to
// open the panel in, and beside PhotoCraft a panel of the main window would hide behind it. The same panel over the same ModelBrowser, so what a
// person finds here is what the full window shows; the library only reads, so it removes nothing: a model is taken away by deleting its file
// (Open folder, in the row's menu, shows where). Adding a file to a graph is the full window's, so a double click here does nothing.
//
// Made by PhotoCraftWindow.qml the first time it is asked for and kept; asking again raises it. Its title is a fixed English one, "Fugue Model
// library", for a window rule. A transient child of the panel (which a compositor reads as a dialog). Escape (in the search, once it is empty) and
// Ctrl+W close it; closing the panel closes it. No shortcut of another window fires here (`ownKeys`, modal_guard.h).
ApplicationWindow {
    id: win
    objectName: "photoCraftModelLibraryWindow"

    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    property bool ownKeys: true

    readonly property real availableHeight: Screen.desktopAvailableHeight > 0 ? Screen.desktopAvailableHeight : 900
    width: Math.round(90 * u)
    minimumWidth: Math.round(60 * u)
    height: Math.min(availableHeight, Math.round(110 * u))
    minimumHeight: Math.round(50 * u)

    title: "Fugue Model library"
    color: App.theme.background
    font.pixelSize: App.theme.textSize

    Material.theme: App.theme.light ? Material.Light : Material.Dark
    Material.accent: App.theme.accent
    Material.background: App.theme.background
    Material.foreground: App.theme.foreground

    KitOverlayMirror { window: win }
    ToolTipStyle { look: win.look; windowWidth: win.width }

    Shortcut {
        sequence: "Ctrl+W"
        onActivated: win.close()
    }

    // Made while the window shows: the panel holds the browser open (a read now, another when the folders change) only while somebody can see
    // it, and the full window's panel keeps its own hold (ModelBrowser::setActive).
    Loader {
        anchors.fill: parent
        active: win.visible
        sourceComponent: ModelLibraryPanel {
            look: win.look
            browser: App.modelBrowser
            addsFiles: false
            // Not a graph's: nothing is added or dropped here.
            onFolderRequested: path => App.mediaLibrary.openFolder(path)
            onCloseRequested: win.close()
        }
    }
}
