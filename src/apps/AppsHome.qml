pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// The apps shelf where a person lands with nothing open (#388, #463, docs/ui-ergonomics.md "Apps shelf"): in the canvas's place, a
// kit panel (AppShelfView) with the installed apps as cards, the search, Start blank for the person who came to build a graph, and
// Browse templates… for the rest of the catalog. It sits in the window as the App view's cards do: a gap of the window's background
// round it. Made by Main.qml only while AppShelf.atHome, so a window started on a file never builds it. Choosing a card opens the
// app; the window then has something open and this goes away by itself.
Item {
    id: home
    objectName: "appsHome"

    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    readonly property real gap: look.params.areaLayout === "panes" ? 0 : look.params.areaGap * u

    // The cards as last read when it is made, read again in the background; again when the catalog's cards change (a download
    // ended, a host answered).
    Component.onCompleted: {
        App.workflows.loadHostModels()
        App.appShelf.refresh()
        App.workflows.refreshTemplates()
        view.focusSearch()
    }
    Connections {
        target: App.workflows
        function onTemplateCardsChanged() { App.appShelf.refresh() }
    }

    // Escape goes back to the tab the library covers; the shelf a window starts with has nothing to go back to (Start blank is its button).
    Keys.onEscapePressed: event => {
        if (App.appShelf.atHome)
            event.accepted = false
        else
            App.commands.trigger("view.toggle-app")
    }
    AppShelfView {
        id: view
        anchors { fill: parent; margins: home.gap }
        look: home.look
        onChosen: id => App.appShelf.choose(id)
    }
}
