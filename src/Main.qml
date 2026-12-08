pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Fugue
import "apps"
import "canvas"
import "kit"
import "menu"
import "panels"
import "photocraft"
import "run"
import "search"
import "settings"
import "workflow"
import "workspace"

ApplicationWindow {
    id: win
    width: 960
    // 680 for the canvas and the menu bar's 7u at the default text size.
    height: 708
    minimumWidth: 640
    minimumHeight: 460
    visible: true
    title: App.workflows.windowTitle
    color: App.theme.background
    font.pixelSize: App.theme.textSize

    Material.theme: App.theme.light ? Material.Light : Material.Dark
    Material.accent: App.theme.accent
    Material.background: App.theme.background
    Material.foreground: App.theme.foreground
    // The window manager's close (Super+W, the title bar's x) asks about unsaved work as Quit does (spec 11.3).
    // Settings in its own window (#748) goes with this one, and the program ends. A close that was refused (the
    // quit question) leaves both.
    onClosing: close => {
        close.accepted = App.commands.mayCloseWindow()
        if (close.accepted && win.settingsWindow)
            win.settingsWindow.visible = false
        if (close.accepted && win.photoCraftWindow)
            win.photoCraftWindow.visible = false
    }

    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    // Rounded spaces with gaps (docs/canvas-look.md 20.1, 20.21): the canvas or the areas, and a side panel, are cards a gap of window
    // background apart, half of it on each side of a border and half between a card and the window's edge; the Panes layout has none.
    readonly property real cardGap: App.theme.look.params.areaLayout === "panes" ? 0 : App.theme.look.params.areaGap * App.theme.look.unit
    readonly property real cardHalf: cardGap / 2
    // The cards' top and bottom in the main column: the Graph's header above the canvas is part of its card.
    // The cards' span (the bar and panels use it): the App page's or No app yet's own while one shows. The canvas under it is not laid
    // out then, so measuring the canvas left the strip short of the window's foot (owner, 2026-11-25).
    readonly property Item cardItem: appPageItem ?? noAppItem ?? body
    readonly property real cardTop: graphHeader.active ? graphHeader.y : cardItem.y
    readonly property real cardBottom: cardItem.y + cardItem.height
    // The settings (settings/settings_model.h); a test window may run without them.
    readonly property SettingsModel appSettingsModel: App.settings
    // The shown workflow has an app block (#385), and the window shows it as the App view.
    readonly property bool appIsApp: App.appView ? App.appView.isApp : false
    // Read here so that it is made with the window: made by the first focused control, it would not have seen the press that gave the focus.
    readonly property bool keyboardFocus: FocusInput.keyboard
    // What the body is (apps/window_view.h): the graph, the App page, "No app yet", or the areas of a split, where an area whose view
    // type is App shows it (apps/AppArea.qml, #450).
    readonly property int bodyShown: App.windowView.body
    readonly property bool appShown: bodyShown === WindowView.App
    readonly property bool noAppShown: bodyShown === WindowView.NoApp

    HelperNotice { id: helperNotice }
    // The width, place and delay of every tooltip in the window (canvas/ToolTipStyle.qml).
    ToolTipStyle { look: App.theme.look; windowWidth: win.width }
    KitOverlayMirror { window: win } // popups, menus and tooltips mirror right to left (kit/KitOverlayMirror.qml)

    // Which bars and panels are shown (#129, panels/chrome_visibility.h). A window without the
    // registry (a test window) shows them all.
    readonly property bool focusMode: App.chrome !== null && App.chrome.focusMode
    function chromeIsShown(id) {
        return App.chrome === null || App.chrome.shown[id] !== false
    }

    // One line that says how to get chrome back, for a few seconds: made when needed, dropped after.
    property Item chromeHintItem: null
    function showChromeHint(text) {
        if (chromeHintItem)
            chromeHintItem.destroy()
        chromeHintItem = chromeHintComponent.createObject(windowRoot, {text: text}) as Item
    }
    Connections {
        target: App.chrome
        function onFocusModeChanged() {
            if (App.chrome.focusMode)
                win.showChromeHint(qsTr("Focus mode. H brings everything back."))
        }
    }
    Component {
        id: chromeHintComponent
        Rectangle {
            id: hint
            objectName: "chromeHint"
            property string text
            z: 20
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 4 * App.theme.look.unit
            width: hintLabel.implicitWidth + 6 * App.theme.look.unit
            height: 7 * App.theme.look.unit
            radius: Math.min(App.theme.look.params.cornerCard * App.theme.look.unit, height / 2)
            color: App.theme.look.popup
            border.color: App.theme.look.hairline
            Accessible.role: Accessible.AlertMessage
            Accessible.name: text
            Label {
                textFormat: Text.PlainText
                id: hintLabel
                anchors.centerIn: parent
                color: App.theme.look.text
                text: hint.text
            }
            Timer {
                running: true
                interval: 4000
                onTriggered: hint.destroy()
            }
        }
    }

    // Right-to-left languages mirror the window; the Translator sets the
    // application's layout direction.
    Item {
        id: windowRoot
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        // Escape slides an auto-hidden menu bar out when nothing else wants the key (the canvas
        // and the fields take it first).
        Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape && menuBarHost.escapeWanted
        Keys.onEscapePressed: event => {
            if (menuBarHost.escapeWanted) {
                menuBarHost.conceal()
                event.accepted = true
            }
        }

        // The window bar (its menus and, in its row, the workflow tabs) hides from View > Bars and panels (#129; items are kept, not dropped:
        // the window's item count is a budget and a Loader each would add to it). Not shown, the
        // menu bar auto-hides (#160): a slim edge and a handle stay, and it slides in over the canvas
        // for the pointer at the edge, F10 and the Alt keys (panels/AutoHide.qml). It sits above the
        // layout, which starts under it, so it also slides over the side strip.
        AutoHide {
            id: menuBarHost
            anchors { top: parent.top; left: parent.left; right: parent.right }
            z: 5 // over the side strip and panel, which the bar slides across
            pinned: win.chromeIsShown("menu-bar")
            edgeShown: !win.focusMode
            handleInset: win.rightToLeft ? 0 : win.body.x
            holdOpen: menuBar.anyShown
            handleName: qsTr("Show the menu bar")
            MenuBar {
                id: menuBar
                width: parent.width
                tabsAllowed: win.chromeIsShown("workflow-tabs")
                onNeeded: menuBarHost.reveal()
            }
        }
        ColumnLayout {
            id: mainLayout
            anchors { fill: parent; topMargin: menuBarHost.implicitHeight }
            spacing: 0

            // Faster generation on an NVIDIA card with only the Vulkan helper (#97, spec 8.10).
            // Made only while shown: the window keeps few items (#5).
            Loader {
                Layout.fillWidth: true
                Layout.preferredHeight: item ? (item as Item).implicitHeight : 0
                Layout.margins: active ? 2 * App.theme.look.unit : 0
                active: helperNotice.shown
                sourceComponent: KitNotice {
                    objectName: "helperNotice"
                    look: App.theme.look
                    tone: "info" // an offer, not a problem: nothing is wrong without it
                    title: helperNotice.pacman ? qsTr("Faster generation on your NVIDIA card: install fugue-helper-cuda")
                                               : qsTr("Faster generation on your NVIDIA card: download the CUDA helper")
                    onDismissed: helperNotice.dismiss()
                    actions: Component {
                        ThemedButton {
                            objectName: "helperNoticeCopy"
                            highlighted: true
                            text: helperNotice.pacman ? qsTr("Copy %1").arg(helperNotice.command) : qsTr("Copy the install command")
                            onClicked: helperNotice.copy()
                        }
                    }
                }
            }
            // The Graph's area header while the window has one area (#262): the same bar every area has, with the Graph's own
            // menus (View, Select, Add, Node). With more areas the host's headers do this and this one goes.
            Loader {
                id: graphHeader
                objectName: "graphHeaderHost"
                Layout.fillWidth: true
                Layout.preferredHeight: item ? 7 * App.theme.look.unit : 0
                Layout.leftMargin: win.bodyMargin("left") + win.cardHalf
                Layout.rightMargin: win.bodyMargin("right") + win.cardHalf
                Layout.topMargin: active ? win.cardHalf : 0
                active: !win.areaHost && !win.focusMode && win.bodyShown === WindowView.Graph && App.workspace !== null
                sourceComponent: AreaHeader {
                    areaId: App.workspace.graphArea
                    viewType: "graph"
                    leadingClear: Math.max(0, menuBarHost.handleEnd - win.body.x)
                }
            }
            FugueCanvas {
                id: fugueCanvas
                objectName: "canvas"
                visible: (win.areaHost !== null || win.bodyShown === WindowView.Graph) && !win.graphHidden
                Layout.fillWidth: true
                Layout.fillHeight: true
                // The side panel (#56) takes its width from the canvas, on the side it docks.
                Layout.leftMargin: win.bodyMargin("left") + win.cardHalf
                Layout.rightMargin: win.bodyMargin("right") + win.cardHalf
                Layout.topMargin: graphHeader.active ? 0 : win.cardHalf
                Layout.bottomMargin: win.cardHalf
                model: App.canvasModel
                floatingBar: (win.runToolbarItem as RunToolbar)?.surface ?? null
                navigation: win.appSettingsModel ? win.appSettingsModel.navigation : "legacy"
                hoverMagnifier: win.appSettingsModel ? win.appSettingsModel.hoverMagnifier : false
                // The auto-hide menu bar's handle hangs over the canvas's top left (#160); over the top start
                // area's header while the window has areas.
                leadingClear: win.areaHost || graphHeader.active ? 0 : Math.max(0, menuBarHost.handleEnd - x)
                selectionToolbarShown: win.chromeIsShown("selection-toolbar")
                breadcrumbShown: win.chromeIsShown("breadcrumb")
                runPillShown: win.chromeIsShown("run-status")
                zoomPillShown: win.chromeIsShown("zoom-readout")
                onSearchRequested: (x, y) => App.canvasModel.search.openAt(x, y)
                onLinkReleased: (from, x, y) => App.canvasModel.search.openFromLink(from, x, y)
                onContextMenuRequested: (x, y) => contextMenu.openAt(x, y, false)
                onMenuRequested: (kind, x, y) => contextMenu.openMenu(kind, x, y)
                onPanelMenuRequested: (panel, section, x, y, byKey) => contextMenu.openPanel(panel, section, x, y, byKey)

                // Tab and Shift+A (`node.search`) open search where the pointer is; Add node
                // in the context menu, where it was opened.
                Connections {
                    target: App.canvasModel.search
                    function onPointerSearchRequested() {
                        const t = App.commands.target()
                        const p = t.x !== undefined ? Qt.point(t.x, t.y) : fugueCanvas.pointerWorld()
                        App.canvasModel.search.openAt(p.x, p.y)
                    }
                }
                ContextMenu {
                    id: contextMenu
                    anchors.fill: parent
                    canvas: fugueCanvas
                }

            }
        }

        // The Graph's card while the window has one area: the corners and the hairline round the header and the canvas.
        AreaFrame {
            objectName: "graphFrame"
            x: fugueCanvas.x
            y: mainLayout.y + win.cardTop
            width: fugueCanvas.width
            height: win.cardBottom - win.cardTop
            shown: !win.areaHost && win.bodyShown === WindowView.Graph
        }

        // The file pickers, the save and trust and recovery questions, the drop area.
        WorkflowDialogs { anchors.fill: parent; canvasView: fugueCanvas; bringGraph: then => win.bringGraph(then); noticeInset: win.stripWidth }
        GroupDialogs { anchors.fill: parent; noticeInset: win.stripWidth }
        ArrangeGapDialog {}
        RemoteConsentQuestion {}
        BudgetQuestion {}
        HostDownloadQuestion {}
        AppBuilderDialog { anchors.fill: parent }
        LayoutColorPicker {}
        ImageSaveDialog {}
    }

    // The command registry's shortcuts, the `?` overlay and the quit question.
    CommandUi { anchors.fill: parent }

    // The window's body is an area tree (#217, spec 12.16; App.workspace, workspace/workspace.h). With one area
    // it shows the Graph: the canvas above, declared in the column as before and adopted as the area's view; an
    // AreaNode is not an item and, with no host, makes and moves nothing, so the window has exactly the items it
    // had (test_area_window). With more than one, the column gets a host for the body in the canvas's place (same
    // margins), the canvas moves into it as its area's view, and the host has the other views, the headers and
    // the border handles; back to one area, the canvas returns to the column and the host goes.
    AreaNode {
        id: areas
        objectName: "areas"
        node: AreaLayout.defaultTree().root
        views: ({"1": fugueCanvas})
        area: win.areaHost ? Qt.rect(0, 0, win.areaHost.width, win.areaHost.height) : Qt.rect(0, 0, 0, 0)
        registry: App.workspace ? App.workspace.views : null
        controller: App.workspace
        rightToLeft: win.rightToLeft
        header: areaHeaderComponent
        handle: areaHandleComponent
        frame: areaFrameComponent
        gap: win.cardGap
        // Focus mode hides the headers with the other bars (12.14); the borders stay.
        headerHeight: win.focusMode ? 0 : 7 * App.theme.look.unit
        leadingClear: Math.max(0, menuBarHost.handleEnd - win.body.x)
    }
    // The App view (#385): a workflow with an app block as one simple screen, in the canvas's place. Made only while needed, as
    // the areas' host is, so any other window has none of these items (test_area_window). The way back to it from the graph is
    // This app in the left bar (panels/SideTabStrip.qml).
    property Item appPageItem: null
    Component {
        id: appPageComponent
        AppPage {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: win.bodyMargin("left")
            Layout.rightMargin: win.bodyMargin("right")
        }
    }
    // "No app yet" in the same place (apps/NoAppView.qml), for the same reason.
    property Item noAppItem: null
    Component {
        id: noAppComponent
        NoAppView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: win.bodyMargin("left")
            Layout.rightMargin: win.bodyMargin("right")
        }
    }
    function syncNoApp() {
        if (noAppShown && !noAppItem) {
            noAppItem = noAppComponent.createObject(mainLayout) as Item
            ;(noAppItem as NoAppView).focusButton()
        } else if (!noAppShown && noAppItem) {
            noAppItem.destroy()
            noAppItem = null
        }
    }
    onNoAppShownChanged: syncNoApp()
    function syncApp() {
        const page = appShown
        if (page && !appPageItem) {
            appPageItem = appPageComponent.createObject(mainLayout) as Item
        } else if (!page && appPageItem) {
            appPageItem.destroy()
            appPageItem = null
        }
    }
    // A Canvas area follows a Region node, so the document's steps show there with the Graph hidden (apps/window_view.h, stepsOnScreen);
    // read again as the views change and as each starts or stops following.
    readonly property bool regionShown: {
        const shown = []
        areas.shownViews(shown)
        return shown.some(view => view.followsRegion === true)
    }
    onRegionShownChanged: syncAppAreas()
    // What the body needs of the areas (#450): whether the window is split, whether its active area shows the App, whether none shows the
    // Graph, and whether a Canvas area follows a Region node.
    function syncAppAreas() {
        App.windowView.setAreas(areaHost !== null, App.workspace ? App.workspace.viewOf(App.workspace.active) === "app" : false,
                                App.workspace !== null && App.workspace.graphArea === 0, win.regionShown)
    }
    Connections {
        target: App.workspace
        function onChanged() { win.syncAppAreas() }
        function onActiveChanged() {
            win.syncAppAreas()
            win.focusActiveArea()
        }
    }
    // An area made active by a command (a split, a view switched) takes the keys from the area that had them, as a press does: the
    // keys left in the Graph would make its area the active one again when they come back to it (a menu closing), and the window's
    // Edit > Undo, which follows the active area, would then act on the Graph. Keys in a panel or a dialog stay where they are.
    function focusActiveArea() {
        if (!areaHost || !App.workspace)
            return
        const view = areas.viewOf(App.workspace.active)
        if (!view)
            return
        let inHost = false
        for (let at = win.activeFocusItem; at; at = at.parent) {
            if (at === view)
                return
            inHost = inHost || at === areaHost
        }
        if (inHost)
            view.forceActiveFocus()
    }
    // The key, the left bar and the builder ask the App view for one view or the other; in a split the areas do it.
    Connections {
        target: App.appView
        function onAreaToggleRequested() { App.workspace?.toggleApp() }
        function onAreaViewRequested(app) { App.workspace?.requestApp(app) }
    }
    onAppShownChanged: syncApp()
    onAppIsAppChanged: syncApp()
    onFocusModeChanged: syncApp()
    onAreaHostChanged: syncApp()
    // What the areas sit in: the canvas alone, or the host while there are several.
    property Item areaHost: null
    readonly property Item body: areaHost ?? fugueCanvas
    // No area shows the Graph (Blender's editors: any area can switch its view): it stays alive, hidden, with its run toolbar and
    // context menu, and the commands that act on it are off (the `canvas` context). It re-places itself when an area shows it again.
    readonly property bool graphHidden: areaHost !== null && App.workspace !== null && App.workspace.graphArea === 0
    // A search or a context menu open on the Graph closes with it (they would hang over nothing).
    readonly property bool graphOnScreen: App.windowView.graphOnScreen
    onGraphOnScreenChanged: {
        if (!graphOnScreen) {
            App.canvasModel.search.close()
            const menu = contextMenu.menu as Popup
            if (menu)
                menu.close()
        }
    }
    // An opened workflow needs an area that shows the Graph, the active one when none does (as Ctrl+Alt+G); it has its own view otherwise.
    function showGraph() {
        if (graphHidden)
            App.commands.trigger("area.view-graph")
    }
    Connections {
        target: App.windowView
        function onGraphAreaWanted() { win.showGraph() }
    }
    // What edits the Graph from outside it (a panel's row, a dropped picture, the builder's pick) needs it on screen first: No app yet
    // goes, an area shows it. `then(brought)` runs once the canvas has its size and its view.
    function bringGraph(then) {
        if (graphOnScreen) {
            then(false)
            return
        }
        App.windowView.bringGraph()
        const shownTab = () => App.workflows.tabs[App.workflows.current]?.id
        const tab = shownTab() // what was asked for in one tab is never done in another, shown before the canvas settled
        Qt.callLater(() => fugueCanvas.whenSettled(() => { if (shownTab() === tab) then(true) }))
    }
    function syncAreas() {
        const wasApp = areaHost !== null && App.appView !== null && App.appView.shown
        const tree = App.workspace ? App.workspace.tree : AreaLayout.defaultTree()
        // The host is for every layout but the default one: the Graph alone in the one area, drawn by the window's column.
        const split = !(tree.root?.type === "leaf" && tree.root.view === "graph")
        if (split && !areaHost) {
            areaHost = areaHostComponent.createObject(mainLayout) as Item
            fugueCanvas.parent = areaHost
        }
        // The Graph is listed only while an area shows it: with none, no area adopts it and nothing places it.
        const views = {}
        const graphArea = App.workspace ? App.workspace.graphArea : 1
        if (graphArea > 0)
            views[String(graphArea)] = fugueCanvas
        areas.views = views
        areas.host = split ? areaHost : null
        areas.node = tree.root
        if (!split && areaHost) {
            fugueCanvas.parent = mainLayout
            areaHost.destroy()
            areaHost = null
        }
        syncAppAreas()
        // The one area that showed the App now shows the Graph (picked in its menu, or Ctrl+Alt+A): the tab's own mode would
        // show the App page instead.
        if (!split && wasApp)
            App.appView.openInGraph()
    }
    // A press in an area makes it the active one (the commands act on it), and gives its view the keys.
    function activateAreaAt(point) {
        const id = areas.areaAt(point.x, point.y)
        if (id <= 0 || !App.workspace)
            return
        App.workspace.active = id
        const view = areas.viewOf(id)
        let focused = win.activeFocusItem
        while (focused && focused !== view)
            focused = focused.parent
        if (view && !focused)
            view.forceActiveFocus()
    }
    // So does the keyboard focus arriving in an area (Tab).
    onActiveFocusItemChanged: {
        if (!areaHost || !App.workspace)
            return
        let item = activeFocusItem
        while (item && item.parent !== areaHost)
            item = item.parent
        const id = item ? areas.areaOfItem(item) : 0
        if (id > 0)
            App.workspace.active = id
    }
    Connections {
        target: App.workspace
        function onChanged() { win.syncAreas() }
    }
    Binding {
        when: App.workspace !== null
        target: App.workspace
        property: "bodySize"
        value: Qt.size(win.cardItem.width, win.cardItem.height) // a covered canvas keeps the size it had
    }
    Component {
        id: areaHostComponent
        AreaHost {
            objectName: "areaHost"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: win.bodyMargin("left") + win.cardHalf
            Layout.rightMargin: win.bodyMargin("right") + win.cardHalf
            Layout.topMargin: win.cardHalf
            Layout.bottomMargin: win.cardHalf
            onPressed: point => win.activateAreaAt(point)
        }
    }
    Component {
        id: areaHeaderComponent
        AreaHeader {}
    }
    Component {
        id: areaFrameComponent
        AreaFrame {}
    }
    Component {
        id: areaHandleComponent
        AreaHandle { look: App.theme.look }
    }

    // Settings (#51): app.settings (Ctrl+,) and whatever else asks for a page (openSettings, below).
    Connections {
        target: App.commands
        function onWindowRequested(id) {
            if (id === "file.templates") {
                if (!win.templatesDialog && win.templatesIncubator)
                    win.templatesIncubator.forceCompletion() // made ahead, not done yet: done now
                if (!win.templatesDialog)
                    win.templatesDialog = templatesComponent.createObject(win.contentItem)
                win.openInstead(win.templatesDialog, win.appsDialog)
                return
            }
            if (id === "app.show-all") {
                if (!win.appsDialog)
                    win.appsDialog = appsComponent.createObject(win.contentItem)
                win.openInstead(win.appsDialog, win.templatesDialog)
                return
            }
            if (id === "app.photocraft") {
                win.openPhotoCraft()
                return
            }
            if (id === "file.projects") {
                if (App.projects === null)
                    return
                if (!win.projectsDialog)
                    win.projectsDialog = projectsComponent.createObject(win.contentItem)
                win.projectsDialog.open()
                return
            }
            if ((id !== "app.settings" && id !== "cache.clear-previews") || !win.appSettingsModel)
                return
            if (id === "cache.clear-previews") {
                // Settings > Cache, asking about the previews: what is lost is said there (#141).
                win.openSettings("cache")
                win.appSettingsModel.cache.refresh()
                win.appSettingsModel.cache.ask("thumbnails")
            } else {
                win.openSettings("")
            }
        }
    }
    // Settings is a sheet over the canvas (settings/SettingsSheet.qml, #942); its "Open in its own window" moves it to a window of its
    // own (settings/SettingsWindow.qml, #748). Each is made the first time and kept. While the window is shown it is the one that answers
    // (raised, at `page`); once it is closed the sheet answers again, at the page the window had. Nothing remembers the choice.
    property var settingsSheet: null
    property var settingsWindow: null
    // Nothing of this window is ever hidden behind the Settings window (#748): a floating window stays over a tiled one in sway and Hyprland,
    // so a modal popup that opens here (a question, the model setup, Templates, Projects, Get ready) closes it first. One place for all of
    // them: the overlay's children change when a popup opens, and the popup is looked at once it is shown. The sheet needs none of this: a
    // popup that opens after it is stacked over it.
    Connections {
        target: win.contentItem.Overlay.overlay
        function onChildrenChanged() { Qt.callLater(win.closeSettingsUnderModal) }
    }
    function closeSettingsUnderModal() {
        if (win.settingsWindow && win.settingsWindow.visible && App.modalPopupOpen(win))
            win.settingsWindow.close()
    }
    // At `page` ("" keeps the page it shows); gives the host it shows in (null without a model).
    function openSettings(page: string): var {
        if (!win.appSettingsModel)
            return null
        if (win.settingsWindow && win.settingsWindow.visible) {
            win.settingsWindow.present(page)
            return win.settingsWindow
        }
        if (!win.settingsSheet) {
            win.settingsSheet = settingsSheetComponent.createObject(win.contentItem, {model: win.appSettingsModel})
            win.settingsSheet.popOutRequested.connect(win.popOutSettings)
        }
        win.settingsSheet.present(page)
        return win.settingsSheet
    }
    // "Start pod: X" in a Run on menu: X's Start, in Settings > Providers, which asks with the GPU and the price first (spec 8.12: a run never starts a pod).
    Connections {
        target: App.runOn
        function onStartPodRequested(name) {
            win.openSettings("providers")?.startPod(name) // the row's own Start (ProvidersPage.startPod): its row opens, in view, on the question
        }
    }
    function popOutSettings() {
        const sheet = win.settingsSheet
        // At once, with no fade: a modal popup still going would close the window as it shows.
        const fade = sheet.exit
        sheet.exit = null
        sheet.close()
        sheet.exit = fade
        if (!win.settingsWindow) {
            win.settingsWindow = settingsComponent.createObject(win.contentItem, {transientParent: win})
            win.settingsWindow.visibleChanged.connect(() => {
                if (!win.settingsWindow.visible) { // the next ask, the sheet's, is where the window was left
                    sheet.page = win.settingsWindow.page
                    sheet.openServiceRow(win.settingsWindow.openService)
                }
            })
        }
        win.settingsWindow.present(sheet.page)
        win.settingsWindow.openServiceRow(sheet.openService)
    }
    Component {
        id: settingsSheetComponent
        SettingsSheet {}
    }
    // The PhotoCraft panel (#847, File > PhotoCraft panel…): a window of its own beside this one, made the first time it is asked for and kept
    // (the poll runs only while it is shown); a transient child as the Settings window is, so it floats and goes with this window. Asked again it comes forward.
    property var photoCraftWindow: null
    function openPhotoCraft() {
        if (App.photoCraft === null)
            return
        if (!win.photoCraftWindow) {
            win.photoCraftWindow = photoCraftComponent.createObject(win.contentItem, {transientParent: win})
            return
        }
        if (win.photoCraftWindow.visible) {
            if (Qt.platform.pluginName === "xcb") // Wayland and the test platform have no raise: activating is what brings it forward there
                win.photoCraftWindow.raise()
            win.photoCraftWindow.requestActivate()
        } else {
            win.photoCraftWindow.show()
        }
    }
    Component {
        id: photoCraftComponent
        PhotoCraftWindow {}
    }
    // Fugue… in PhotoCraft's Filter > Plug-ins, or an action picked there that cannot run now (#847 slice 4): the window comes forward.
    Connections {
        target: App.photoCraft
        function onRaiseRequested() { win.openPhotoCraft() }
    }
    // The banner's Install for a workflow's missing pack (#91): Settings > Packs, which shows
    // what it is and asks before it installs and before it is trusted.
    Connections {
        target: App.workflows
        function onPackInstallRequested(source, ref) {
            if (!win.appSettingsModel)
                return
            win.openSettings("packs")
            win.appSettingsModel.packs.add(source, ref)
        }
    }
    // Apps and Templates are one window at a time, in the same frame: opening one closes the other, whatever asked (the keys, the bar, the
    // menus, the Browse templates chip). The one that goes does so at once, so two scrims never fade over each other.
    function openInstead(dialog, other) {
        if (other && other.visible) {
            const fade = other.exit
            other.exit = null
            other.close()
            other.exit = fade
        }
        dialog.open()
    }
    // The Apps dialog (#388), made the first time app.show-all asks for it.
    property var appsDialog: null
    Component {
        id: appsComponent
        AppsDialog {}
    }
    // The Templates dialog (#83), made the first time file.templates asks for it, or ahead: main.cpp calls
    // prepareTemplatesDialog() once the start is over and the template cards are read, and it is made in the time between
    // frames (an asynchronous incubation), so the first click does not make it.
    property var templatesDialog: null
    property var templatesIncubator: null
    function prepareTemplatesDialog() {
        if (win.templatesDialog || win.templatesIncubator)
            return
        const incubator = templatesComponent.incubateObject(win.contentItem, {}, Qt.Asynchronous)
        if (!incubator)
            return
        const done = () => {
            if (incubator.status === Component.Ready && !win.templatesDialog)
                win.templatesDialog = incubator.object
            if (incubator.status !== Component.Loading)
                win.templatesIncubator = null
        }
        if (incubator.status !== Component.Loading) {
            done()
            return
        }
        win.templatesIncubator = incubator
        incubator.onStatusChanged = done
    }
    Component {
        id: templatesComponent
        TemplatesDialog {}
    }
    // The Projects dialog (spec 1.4.2), made the first time file.projects (or the project chip) asks for it.
    property var projectsDialog: null
    Component {
        id: projectsComponent
        ProjectsDialog { model: App.projects }
    }
    Component {
        id: settingsComponent
        SettingsWindow { model: win.appSettingsModel }
    }

    // The run toolbar (#60), floating over the canvas. It is made when it is shown and dropped when it
    // is not, and not at all in a window without runs: the window keeps few items (#5), and not even a
    // Loader is left standing for it. The run queue is an area view (#648, workspace/QueueArea.qml).
    property Item runToolbarItem: null
    readonly property bool runBarWanted: App.runBar !== null && App.runs !== null && App.runQueue !== null
    function syncRunBar() {
        const toolbar = runBarWanted && App.runBar.visible
        if (toolbar && !runToolbarItem)
            runToolbarItem = runToolbarComponent.createObject(fugueCanvas) as Item
        else if (!toolbar && runToolbarItem) {
            runToolbarItem.destroy()
            runToolbarItem = null
        }
    }
    Component.onCompleted: {
        syncRunBar()
        syncSidePanel()
        syncAreas()
        syncApp()
        syncNoApp()
    }
    Connections {
        target: App.runBar
        function onVisibleChanged() { win.syncRunBar() }
    }
    Component {
        id: runToolbarComponent
        RunToolbar {
            look: App.theme.look
            busy: App.runs.busy
            canCancel: App.runs.busy
            pending: App.runQueue.count
            progress: App.runs.running ? App.runs.progress : -1
            batch: App.runs.batch
            maxBatch: 99
            place: App.runBar.place
            queueOpen: App.workspace !== null && App.workspace.queueArea > 0
            runOnEntries: App.runOn ? App.runOn.workflowEntries : []
            runOnText: App.runOn ? App.runOn.workflowText : ""
            runOnState: App.runOn ? App.runOn.workflowState : "unknown"
            runOnSummary: App.runOn ? App.runOn.summaryText : ""
            runOnKind: App.runOn ? App.runOn.summaryKind : ""
            runOnNodes: App.runOn ? App.runOn.differing : []
            runOnBilled: App.runOn ? App.runOn.billed : false
            runOnCanSetDefault: App.runOn !== null && App.settings !== null && App.runOn.canSetDefault
            runOnIsDefault: App.runOn !== null && App.runOn.workflow !== "" && App.runOn.workflow === App.runOn.computerDefault
            runOnMissingDefault: App.runOn ? App.runOn.missingDefault : ""
            onRunOnAlways: {
                const problem = App.settings.set("run_on", App.runOn.workflow)
                if (problem !== "")
                    App.workflows.notify(problem)
                else
                    App.runOn.setWorkflow("auto") // it follows the setting now: one step Undo takes back
            }
            onRunOnOpening: App.runOn.refresh()
            onRunOnPicked: value => App.runOn.setWorkflow(value)
            onRunOnNodeChosen: node => App.canvasModel.reveal(node)
            memory: App.runs.gpuMemory
            runTime: App.runs.runTime
            cost: App.runs.runCost
            onMemoryChosen: node => App.canvasModel.reveal(node)
            onMenuAboutToOpen: menuItems = App.commands.menu("run")
            onRunRequested: App.commands.trigger("run.start")
            onCancelRequested: App.runs.cancel() // the graph's own, whatever run.cancel would end
            onBatchRequested: value => App.runs.batch = value
            onQueueToggled: App.commands.trigger("panel.queue")
            onPlaceRequested: place => App.runBar.place = place
        }
    }
    // The queue reads the going run's events and the history while a Queue area is in the layout, whatever view object shows it (a swap
    // of areas makes the new view before the old one goes).
    Binding {
        when: App.runQueue !== null
        target: App.runQueue
        property: "watching"
        value: App.workspace !== null && App.workspace.queueArea > 0
    }
    // Alt+Q made a Queue area: it takes the keyboard unless the area it was split from shows the App.
    Connections {
        target: App.workspace
        function onQueueOpened(area, focus) {
            if (focus)
                (areas.viewOf(area) as QueueArea)?.focusFirst()
        }
    }
    // What a finished row of the Queue area asks for (#133): its results, shown by showRunResults.
    Connections {
        target: App.runQueue
        function onResultsRequested(run) { win.showRunResults(run) }
    }

    // The side panels (#56): the node library (N) and the workflows panel (W), one open at a time
    // on the left or the right of the canvas, which gives up their width. Made when one is
    // open and dropped when none is, and not at all in a window without them: the window keeps
    // few items (#5). The panels know nothing of the canvas or of App; what they ask is done here.
    property Item sidePanelItem: null
    // A run whose results the workflows panel opens on once it is made (see showRunResults).
    property string pendingResultsRun: ""
    // What a finished row of the run queue asks for (#133): the media browser opens on that run's
    // results, in the workflows panel; the nodes of the saved workflow it came from show them too
    // when that workflow is the one open. A window without side panels only has the canvas, and
    // says when that cannot show them.
    function showRunResults(run) {
        const onCanvas = App.runs.showResults(run, App.runQueue.workflowOf(run))
        if (!sidePanelsWanted || App.mediaLibrary === null) {
            if (!onCanvas)
                App.workflows.notify(qsTr("Open the workflow that run started from to see its results."))
            return
        }
        const panel = App.sidePanels.tab === "workflows" ? sidePanelContent as WorkflowsPanel : null
        if (panel) {
            panel.showRun(run)
        } else {
            pendingResultsRun = run
            App.sidePanels.tab = "workflows"
        }
    }
    // The tab strip (#159) on the left edge under the bars: made while the registry shows it
    // (focus mode hides it), and not at all in a window without side panels.
    // The bar is the same in the graph and the App view; the App page (and No app yet) have no panels beside them: the bar's
    // tools are Results there, and the open panel comes back with the graph (apps/window_view.h).
    readonly property bool sidePanelsVisible: sidePanelsWanted && !App.windowView.page
    onSidePanelsVisibleChanged: syncSidePanel()
    readonly property bool stripWanted: sidePanelsWanted && win.chromeIsShown("side-tabs")
    readonly property real stripWidth: stripWanted && stripLoader.item ? (stripLoader.item as Item).width : 0
    // The most of the window the panel may take: the canvas keeps at least 160px.
    readonly property real sidePanelWidth: Math.max(0, Math.min(App.sidePanels ? App.sidePanels.width : 0, windowRoot.width - stripWidth - 160))
    property Item sidePanelContent: null
    property string sidePanelShown: ""
    // Node help (12.14): the node the help panel is on, which follows the selection while one node is selected, or a type from the
    // node search until a node is selected again.
    property string helpNode: ""
    property string helpType: ""
    // The node's text field F1 was pressed in: closing the help panel, or Enter there, goes back to it.
    property Item helpReturn: null
    // Not while a marquee is drawn: it passes over one node on its way to others.
    function followHelp() {
        const selected = App.canvasModel.selection
        if (selected.length === 1 && App.canvasModel.gesture.current !== "marquee") {
            win.helpNode = selected[0]
            win.helpType = ""
        }
    }
    function leaveHelp() {
        const field = win.helpReturn
        win.helpReturn = null
        if (!win.graphOnScreen)
            return
        fugueCanvas.forceActiveFocus()
        if (field && field.visible)
            fugueCanvas.reopenTextField(field)
    }
    Connections {
        target: App.canvasModel.gesture
        function onCurrentChanged() { win.followHelp() }
    }
    Connections {
        target: App.canvasModel
        function onSelectionChanged() { win.followHelp() }
        // Another level has its own ids.
        function onScopeChanged() {
            win.helpNode = ""
            win.helpType = ""
            win.followHelp()
        }
        function onNodeHelpRequested(node, typeId, toggle) {
            if (!win.sidePanelsWanted)
                return
            if (toggle && App.sidePanels.tab === "help" && win.helpType === "" && win.helpNode === node) {
                App.sidePanels.tab = ""
                return
            }
            win.helpReturn = fugueCanvas.focusedTextField()
            win.helpNode = node
            win.helpType = typeId
            App.sidePanels.tab = "help"
            // Later: a popup that asked (the node search) gives the keys back as it closes.
            Qt.callLater(() => {
                win.syncSidePanel()
                ;(win.sidePanelItem as SidePanel)?.focusFirst()
            })
        }
    }
    readonly property bool sidePanelsWanted: App.sidePanels !== null && App.nodeLibrary !== null && App.recentFiles !== null && App.modelBrowser !== null
    // The width the body gives up on `side` ("left" or "right") to the strip and the panel, which keep the window's sides. The layout
    // mirrors its margins in a right-to-left window, so each is asked for on the side it will be drawn on.
    // The bar is at the start edge: the left, the right in a right-to-left window (the left bar mirrors; the canvas and the panels' docks do not).
    function bodyMargin(side) {
        const drawn = !rightToLeft ? side : side === "left" ? "right" : "left"
        const stripSide = rightToLeft ? "right" : "left"
        return (drawn === stripSide ? stripWidth : 0) + (sidePanelItem && App.sidePanels.dock === drawn ? sidePanelWidth : 0)
    }
    function syncSidePanel() {
        const tab = sidePanelsVisible ? App.sidePanels.tab : ""
        if (tab === "") {
            // Closing the panel from inside it (Escape) gives the keys back to the canvas, which opened it.
            let hadFocus = false
            for (let at = win.activeFocusItem; sidePanelItem && at && !hadFocus; at = at.parent)
                hadFocus = at === sidePanelItem
            if (sidePanelItem)
                sidePanelItem.destroy()
            if (hadFocus && fugueCanvas.visible) {
                if (sidePanelShown === "help")
                    win.leaveHelp()
                else
                    fugueCanvas.forceActiveFocus()
            }
            sidePanelItem = null
            sidePanelContent = null
            sidePanelShown = ""
            return
        }
        if (!sidePanelItem)
            sidePanelItem = sidePanelComponent.createObject(windowRoot) as Item
        if (sidePanelContent && sidePanelShown !== tab) {
            sidePanelContent.destroy()
            sidePanelContent = null
        }
        if (!sidePanelContent) {
            const area = (sidePanelItem as SidePanel).contentArea
            sidePanelContent = (tab === "nodes" ? nodeLibraryComponent : tab === "models" ? modelLibraryComponent
                                : tab === "help" ? nodeHelpComponent : workflowsPanelComponent).createObject(area) as Item
            ;(sidePanelItem as SidePanel).focusTarget = tab === "nodes" ? (sidePanelContent as NodeLibraryPanel).focusTarget
                                                      : tab === "models" ? (sidePanelContent as ModelLibraryPanel).focusTarget
                                                      : tab === "help" ? (sidePanelContent as NodeHelpPanel).focusTarget
                                                                         : (sidePanelContent as WorkflowsPanel).focusTarget
        }
        sidePanelShown = tab
    }
    Loader {
        id: stripLoader
        parent: windowRoot
        active: win.stripWanted
        x: win.rightToLeft ? windowRoot.width - width : 0
        y: mainLayout.y + win.cardTop
        height: win.cardBottom - win.cardTop
        sourceComponent: SideTabStrip {
            look: App.theme.look
            panels: App.sidePanels.panels
            onTabRequested: tab => App.sidePanels.toggle(tab)
            onActionRequested: command => App.commands.trigger(command)
        }
        onLoaded: (item as Item).height = Qt.binding(() => stripLoader.height)
    }
    Connections {
        target: App.sidePanels
        function onTabChanged() { win.syncSidePanel() }
        function onFocusRequested() {
            win.syncSidePanel()
            ;(win.sidePanelItem as SidePanel)?.focusFirst()
        }
    }
    Component {
        id: sidePanelComponent
        SidePanel {
                look: App.theme.look
            title: App.sidePanels.tab === "nodes" ? qsTr("Node library") : App.sidePanels.tab === "models" ? qsTr("Model library")
                   : App.sidePanels.tab === "help" ? qsTr("Help") : qsTr("Workflows")
            // The window's tone; the results browser is ember (docs/canvas-look.md 20.1, 4).
            tone: App.sidePanels.tab === "workflows" && (win.sidePanelContent as WorkflowsPanel)?.view === "results" ? "ember" : "dusk"
            dock: App.sidePanels.dock
            width: win.sidePanelWidth
            minWidth: App.sidePanels.minWidth
            maxWidth: App.sidePanels.maxWidth
            x: dock === "right" ? windowRoot.width - width - (win.rightToLeft ? win.stripWidth : 0) : (win.rightToLeft ? 0 : win.stripWidth)
            y: mainLayout.y + win.cardTop
            height: win.cardBottom - win.cardTop
            gap: win.cardHalf
            onCloseRequested: App.sidePanels.tab = ""
            onDockRequested: dock => App.sidePanels.dock = dock
            onWidthRequested: width => App.sidePanels.width = width
        }
    }
    Component {
        id: nodeLibraryComponent
        NodeLibraryPanel {
            anchors.fill: parent
            look: App.theme.look
            rows: App.nodeLibrary.rows
            query: App.nodeLibrary.query
            nodeCount: App.nodeLibrary.nodeCount
            onQueryEdited: query => App.nodeLibrary.query = query
            onCategoryToggled: key => App.nodeLibrary.toggle(key)
            onCloseRequested: App.sidePanels.tab = ""
            // A group of the library deleted after its question (#156): the one call Settings >
            // Packs > Library uses; the registry is read again, so the row and the search result
            // go at once. The window's notice line says it, or why not.
            onGroupDeleted: (typeId, name) => {
                const packs = App.settings ? App.settings.packs : null
                const done = packs !== null && packs.removeLibraryGroup(typeId)
                App.canvasModel.groups.announceLibraryResult(qsTr("Deleted %1 from the library").arg(name),
                    done ? "" : (packs && packs.failure !== "" ? packs.failure
                                 : qsTr("%1 could not be deleted from the library.").arg(name)))
            }
            // A click adds the node in the middle of the view; a drop, where it was let go (the pointer at the middle of
            // its title bar), and into the wire it lies on there unless Alt is held (#949); the wire is lit meanwhile.
            // With the Graph not on screen (an area, No app yet), a click brings it first; a drop there does nothing.
            onNodeActivated: typeId => win.atGraphCentre(p => App.canvasModel.addNode(typeId, p.x, p.y))
            onNodeDragged: (typeId, sceneX, sceneY) => {
                win.libraryDrag = { type: typeId, x: sceneX, y: sceneY }
                win.lightDrop(App.canvasModel.gesture.altDown())
            }
            onNodeDropped: (typeId, sceneX, sceneY) => {
                const splice = !App.canvasModel.gesture.altDown()
                win.endLibraryDrag()
                win.atGraphPoint(sceneX, sceneY, p => App.canvasModel.addNodeOnWire(typeId, p.x, p.y, splice))
            }
            onNodeDragEnded: win.endLibraryDrag()
            Component.onDestruction: if (win.libraryDrag !== null) win.endLibraryDrag() // the panel closed mid-drag (N)
        }
    }
    // The drag out of the node library, {type, x, y} in the scene, or null; and the wire its drop would insert into.
    property var libraryDrag: null
    function lightDrop(alt) {
        const p = libraryDrag && !alt ? graphPoint(libraryDrag.x, libraryDrag.y) : null
        fugueCanvas.paletteSplice = p ? App.canvasModel.spliceTypeAt(libraryDrag.type, p.x, p.y) : ({})
    }
    function endLibraryDrag() {
        libraryDrag = null
        fugueCanvas.paletteSplice = ({})
    }
    // What changes the light with the pointer still: Alt, an edit or an undo from a key, wires hidden or shown.
    Connections {
        target: App.canvasModel.gesture
        enabled: win.libraryDrag !== null
        function onAltKeyChanged(held) { win.lightDrop(held) }
    }
    Connections {
        target: App.canvasModel
        enabled: win.libraryDrag !== null
        function onEdited() { win.lightDrop(App.canvasModel.gesture.altDown()) }
        function onLinksHiddenChanged() { win.lightDrop(App.canvasModel.gesture.altDown()) }
        function onShowTaggedChanged() { win.lightDrop(App.canvasModel.gesture.altDown()) }
    }
    // Where a panel's row lands: the middle of the view, the Graph brought on screen when it is not...
    function atGraphCentre(add) {
        win.bringGraph(() => add(fugueCanvas.toWorld(fugueCanvas.width / 2, fugueCanvas.height / 2)))
    }
    // ... or where it is let go: the Graph's world point there, nothing over another area or a panel.
    function atGraphPoint(sceneX, sceneY, add) {
        const p = win.graphPoint(sceneX, sceneY)
        if (p)
            add(p)
    }
    function graphPoint(sceneX, sceneY) {
        if (!win.graphOnScreen)
            return null
        const at = fugueCanvas.mapFromItem(null, sceneX, sceneY)
        if (at.x < 0 || at.y < 0 || at.x > fugueCanvas.width || at.y > fugueCanvas.height)
            return null
        return fugueCanvas.toWorld(at.x, at.y)
    }
    // The model library (#444): what a person does with a file, and the notice line when it cannot be done.
    Component {
        id: modelLibraryComponent
        ModelLibraryPanel {
            anchors.fill: parent
            look: App.theme.look
            browser: App.modelBrowser
            function say(problem) {
                if (problem !== "")
                    App.workflows.notify(problem)
            }
            dropHint: (key, sceneX, sceneY) => {
                const p = win.graphPoint(sceneX, sceneY)
                return p ? App.modelBrowser.dropAt(key, p.x, p.y) : null
            }
            onFileActivated: key => win.atGraphCentre(p => say(App.modelBrowser.add(key, p.x, p.y)))
            onFileSet: (key, node, input) => win.bringGraph(() => say(App.modelBrowser.set(key, node, input)))
            onFileDropped: (key, sceneX, sceneY) => win.atGraphPoint(sceneX, sceneY, p => say(App.modelBrowser.drop(key, p.x, p.y)))
            // After a drop the keys act on the node dropped or dropped on.
            Connections {
                target: App.modelBrowser
                function onPlaced() { fugueCanvas.forceActiveFocus() }
            }
            onFolderRequested: path => App.mediaLibrary.openFolder(path)
            onFoldersRequested: win.openSettings("folders")
            onCloseRequested: App.sidePanels.tab = ""
        }
    }
    Component {
        id: nodeHelpComponent
        NodeHelpPanel {
            anchors.fill: parent
            look: App.theme.look
            model: App.canvasModel
            node: win.helpNode
            typeId: win.helpType
            onReturnRequested: win.leaveHelp()
        }
    }
    Component {
        id: workflowsPanelComponent
        WorkflowsPanel {
            id: workflowsPanel
            anchors.fill: parent
            look: App.theme.look
            tabs: App.workflows.tabs
            recent: App.recentFiles.entries
            onTabRequested: index => App.workflows.current = index // as the tab bar: the active area keeps its view
            onTabCloseRequested: index => App.workflows.closeTab(index)
            onFileRequested: path => {
                if (!App.workflows.openPath(path))
                    App.recentFiles.forget(path)
                else if (!(App.appView && App.appView.shown))
                    win.showGraph() // an app opened into a shown App stays there
            }
            onCloseRequested: App.sidePanels.tab = ""
            // What the browser remembers: the view, the mode and the favorites filter (media_state.h).
            view: App.mediaLibrary.resultsView
            resultsMode: App.mediaLibrary.resultsMode
            onlyFavorites: App.mediaLibrary.onlyFavorites
            onViewChanged: App.mediaLibrary.resultsView = view
            onResultsModeChanged: App.mediaLibrary.resultsMode = resultsMode
            onFavoritesToggled: App.mediaLibrary.onlyFavorites = !App.mediaLibrary.onlyFavorites
            // Made for a run's results (the queue's row asked): it opens on that run.
            Component.onCompleted: {
                if (win.pendingResultsRun !== "") {
                    showRun(win.pendingResultsRun)
                    win.pendingResultsRun = ""
                }
            }
            // The results of the current workflow (#133): looked up when the view opens, when the
            // workflow changes, and when a run ends; the list is replaced only when it differs.
            function refreshResults() {
                const rows = workflowsPanel.resultsRun !== "" ? App.mediaLibrary.resultsOfRun(workflowsPanel.resultsRun)
                                                              : App.mediaLibrary.resultsOf(workflowsPanel.workflowPath)
                const key = list => JSON.stringify(list.map(r => [r.path, r.favorite]))
                if (key(rows) !== key(workflowsPanel.results))
                    workflowsPanel.results = rows
            }
            onResultsRequested: refreshResults()
            onResultChosen: item => {
                workflowsPanel.resultDetails = App.mediaLibrary.detailsOf(item.path, item.run, item.node)
                workflowsPanel.resultCaps = App.mediaLibrary.capabilitiesOf(item.path)
            }
            onResultAction: (action, item) => {
                if (action === "open") App.mediaLibrary.openFile(item.path)
                else if (action === "folder") App.mediaLibrary.openFolder(item.path)
                else if (action === "copy") App.mediaLibrary.copyPath(item.path)
                else if (action === "favorite") App.mediaLibrary.toggleFavorite(item.path)
                else if (action === "send") win.bringGraph(() => App.workflows.sendImage(item.path))
                else if (action === "workflow") {
                    if (App.workflows.openPath(item.path))
                        win.showGraph()
                }
                else if (action === "rerun") {
                    if (App.workflows.openPath(item.path)) {
                        win.showGraph()
                        App.commands.trigger("run.start")
                    }
                }
                else if (action === "delete") App.mediaLibrary.trash(item.path)
            }
            Connections {
                target: App.runQueue
                function onChanged() { if (workflowsPanel.view === "results") Qt.callLater(workflowsPanel.refreshResults) }
            }
            Connections {
                target: App.mediaLibrary
                function onResultsChanged() { if (workflowsPanel.view === "results") Qt.callLater(workflowsPanel.refreshResults) }
            }
        }
    }

    NodeSearchPopup {
        id: searchPopup
        canvas: fugueCanvas
    }
}
