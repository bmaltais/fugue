pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../kit"
import "../menu"
import "../canvas"
import "../kit/KitKeys.js" as KitKeys

// The settings pages (#51), shown by SettingsSheet.qml, a large sheet over the canvas (#942), or by SettingsWindow.qml, a window of
// its own beside it (#748), whichever the person chose (the sheet's "Open in its own window"): the pages on the left, the page on
// the right. Each change goes to the model (settings_model.h), which checks it and
// writes the file at once; a refused change shows why under the page and writes nothing.
// In the Drift kit (docs/canvas-look.md 20, #464): a Slate KitPanel with a KitHero header, the pages as tone-tinted rows on the left
// (as the Templates categories), each page's settings as kit cards and rows on the right. Keys: opening focuses the current page, Tab
// and Shift+Tab walk the page list, then the page's controls, Up and Down move in the list, Space flips a toggle. The keys of both
// hosts are here: Escape, Ctrl+W and the key of app.settings (Ctrl+,) close it, as the hero's x does (`closeRequested`), Ctrl+Q is the
// quit command, Ctrl+F the page's search. A popup inside takes its own keys, so Escape in a picker closes the picker only.
FocusScope {
    id: panel
    objectName: "settingsPanel"
    required property SettingsModel model

    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    property string page: "general" // a page id (pages)
    // Another page starts at its top, not where the last one was scrolled to (owner, 2026-11-25).
    onPageChanged: scroller.contentY = 0
    // Why the last change was refused, until the next change.
    property string error: ""
    // The card's corner: the host gives the one it has (square where it has no rounded edge of its own).
    property real cardRadius: 0
    // In the sheet the header offers "Open in its own window", and what asks for the model setup is the main window's (ModelSetup::where).
    property bool inSheet: false
    readonly property string setupPlace: inSheet ? "" : "settings"
    signal closeRequested()
    signal popOutRequested()
    // Ctrl+F: the page that has a search puts the keyboard in it.
    signal findRequested()
    // The service row open on the Providers page: it goes with the page to the other host (Main.qml), so a start question asked in it
    // is not left in a closed row.
    readonly property string openService: providers.expandedName
    function startPod(name: string) { providers.startPod(name) }
    function openServiceRow(name: string) {
        if (name === "")
            providers.expandedName = ""
        else
            providers.setExpanded(name, true)
    }

    // Closing and popping out. A field commits as the keyboard leaves it, so that happens here, while the page is still seen: false when
    // the model refuses what was typed there and then (or it starts the check of a held pod's new key), and Settings stays with the
    // words. Asked again it goes: the field has the stored value back. A Field commits only when the focus leaves all of it, so the focus
    // on its eye (Tab from the key) counts as in it.
    function settle(): bool {
        let inField = false
        for (let item = Window.activeFocusItem; item && !inField; item = item.parent)
            inField = item instanceof TextInput || item.input instanceof TextInput // a SettingsParts.Field (an inline component: no instanceof)
        if (!inField)
            return true
        const checking = model.runpod.keyChecking
        error = ""
        const tab = pageTabs.itemAt(Math.max(0, pages.findIndex(p => p.id === page)))
        if (tab)
            tab.forceActiveFocus()
        return error === "" && (checking || !model.runpod.keyChecking)
    }
    function requestClose() {
        if (settle())
            closeRequested()
    }

    // Escape closes from any page and from a text field. Ctrl+W, the key of app.settings and the quit command's are taken as key presses:
    // the window host keeps its keys (`ownKeys`, modal_guard.h) and the sheet is modal, which puts the main window's shortcuts to sleep.
    Keys.onEscapePressed: requestClose()
    Keys.onPressed: event => {
        if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_W) {
            requestClose()
        } else if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_F) {
            findRequested()
        } else if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) { // never a bare letter: a field owns it
            const id = App.commands.ownerOfPress(event.key, event.modifiers)
            if (id === "app.settings")
                requestClose()
            else if (id === "app.quit")
                App.commands.trigger("app.quit") // its question, if it asks one, opens over the sheet or closes the window first
            else
                return
        } else {
            return
        }
        event.accepted = true
    }
    // Tab walks the panel's controls: it is also the main window's "Add a node by search" key.
    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab

    // The host was shown: a refusal of last time is gone, the files are read again, and the current page's tab has the keyboard.
    function begin() {
        error = ""
        model.reload()
        const tab = pageTabs.itemAt(Math.max(0, pages.findIndex(p => p.id === page)))
        if (tab)
            tab.forceActiveFocus()
    }

    // Scrolls the page so `item` (a card whose title has 5u of room above it) starts with its title 3u under the top, as far as the
    // page allows: a service just added, below the fold, shows from its title and no sliver of the group before it.
    function reveal(item) {
        Qt.callLater(() => {
            if (!item || typeof item.mapToItem !== "function") // rebuilt before this ran
                return
            const r = item.mapToItem(scroller.contentItem, 0, 0)
            scroller.contentY = Math.max(0, Math.min(r.y + 2 * u, scroller.contentHeight - scroller.height))
        })
    }

    // Moves the page by `dy` (a row above the pointer closed: what is under the pointer stays under it).
    function scrollBy(dy) {
        scroller.contentY = Math.max(0, scroller.contentY + dy)
    }
    // Scrolls the page as little as it takes to show `item` whole; one taller than the page shows from its top, 2u below the page's edge.
    function showAll(item, height) {
        Qt.callLater(() => {
            if (!item || typeof item.mapToItem !== "function")
                return
            const h = height ?? item.height // a row that is still growing says how tall it will be
            const r = item.mapToItem(scroller.contentItem, 0, 0)
            if (h > scroller.height - 4 * u || r.y < scroller.contentY)
                scroller.contentY = Math.max(0, r.y - 2 * u)
            else if (r.y + h > scroller.contentY + scroller.height)
                scroller.contentY = r.y + h - scroller.height + 2 * u
        })
    }

    // Runs a model call and keeps its refusal, if any.
    function apply(result) { error = result; return result === "" }

    // The pages by their stable id, in the order of their translated titles (locale-aware, so each language sorts
    // its own way). Code and tests name a page by id, never by its place.
    readonly property var pages: [{id: "general", title: qsTr("General")}, {id: "folders", title: qsTr("Folders")},
                                  {id: "run", title: qsTr("Run")}, {id: "providers", title: qsTr("Providers")},
                                  {id: "keymap", title: qsTr("Keymap")}, {id: "theme", title: qsTr("Theme")},
                                  {id: "packs", title: qsTr("Packs")}, {id: "cache", title: qsTr("Cache")}]
                                 .sort((a, b) => a.title.localeCompare(b.title))
    // The pages whose changes go to settings.json (the files' note under the page).
    readonly property bool inSettingsFile: page === "general" || page === "folders" || page === "run"

    // The desktop portal's folder picker (Qt's own where there is none).
    property var pickDone: null
    function pickFolder(callback) {
        pickDone = callback
        // A line starting with "(" would continue the line above as a call of `callback`.
        const dialog = folderDialog.createObject(panel) as FilePicker
        dialog.open()
    }
    Component {
        id: folderDialog
        FilePicker {
            id: d
            objectName: "settingsFolderDialog"
            fileMode: PortalFileDialog.Directory
            onAccepted: { if (panel.pickDone) panel.pickDone(d.selectedFolder); d.destroy() }
            onRejected: d.destroy()
        }
    }

    // --- the panel ---------------------------------------------------------------------

    KitPanel {
      id: card
      objectName: "settingsCard"
      anchors.fill: parent
      look: panel.look
      tone: "slate"
      radius: panel.cardRadius
      clip: true
      ColumnLayout {
        anchors { fill: parent; margins: 1 }
        spacing: 0
        LayoutMirroring.enabled: panel.rightToLeft
        LayoutMirroring.childrenInherit: true

        KitHero {
            id: hero
            objectName: "settingsHero"
            Layout.fillWidth: true
            look: panel.look
            tone: card.tone
            title: qsTr("Settings")
            subtitle: qsTr("How Fugue looks, where it keeps things and how it runs.")
            showClose: true
            onClosed: panel.requestClose()
            KitChip {
                objectName: "settingsPopOut"
                visible: panel.inSheet
                look: panel.look
                frosted: true
                backdrop: hero.backdropItem
                backdropSource: hero.shownSource
                glyph: "app-window"
                text: qsTr("Open in its own window")
                tip: qsTr("Keep Settings beside the graph while you work")
                onTapped: if (panel.settle()) panel.popOutRequested()
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            // The pages.
            ColumnLayout {
                Layout.preferredWidth: 36 * panel.u
                Layout.fillWidth: false
                Layout.fillHeight: true
                Layout.margins: 4 * panel.u
                spacing: 0
                Repeater {
                    id: pageTabs
                    model: panel.pages
                    delegate: Rectangle {
                        id: tab
                        required property var modelData
                        required property int index
                        readonly property string pageId: modelData.id
                        objectName: "settingsPage-" + pageId
                        Layout.fillWidth: true
                        implicitHeight: 7 * panel.u
                        radius: Math.min(panel.look.params.cornerChip * panel.u, 0.45 * height)
                        // The chosen page takes the window's tone, as a chip that is on does (Templates' categories).
                        color: panel.page === tab.pageId ? Qt.alpha(panel.look.tone(card.tone).glass, 0.34) : tabHover.hovered ? panel.look.kitChipHover : "transparent"
                        border.width: activeFocus && FocusInput.keyboard ? 2 : 0
                        border.color: panel.look.accent
                        activeFocusOnTab: true
                        Accessible.role: Accessible.PageTab
                        Accessible.name: modelData.title
                        Accessible.selected: panel.page === tab.pageId
                        Keys.onSpacePressed: event => KitKeys.press(event, () => panel.page = tab.pageId)
                        Keys.onReturnPressed: event => KitKeys.press(event, () => panel.page = tab.pageId)
                        Keys.onEnterPressed: event => KitKeys.press(event, () => panel.page = tab.pageId)
                        Keys.onUpPressed: if (index > 0) panel.page = panel.pages[index - 1].id
                        Keys.onDownPressed: if (index < panel.pages.length - 1) panel.page = panel.pages[index + 1].id
                        HoverHandler { id: tabHover }
                        TapHandler { gesturePolicy: TapHandler.WithinBounds; onTapped: { panel.page = tab.pageId; panel.error = "" } }
                        Text {
                            textFormat: Text.PlainText
                            anchors { verticalCenter: parent.verticalCenter; left: parent.left; leftMargin: 2 * panel.u }
                            text: tab.modelData.title
                            color: panel.look.text
                            font.pixelSize: panel.look.textSize
                            font.weight: panel.page === tab.pageId ? Font.DemiBold : Font.Normal
                        }
                    }
                }
                Item { Layout.fillHeight: true }
            }
            Rectangle { Layout.fillHeight: true; implicitWidth: 1; color: panel.look.hairline }

            // The page.
            Flickable {
                id: scroller
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                contentWidth: width
                contentHeight: pageColumn.implicitHeight + 12 * panel.u
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: FugueScrollBar { look: panel.look }
                ColumnLayout {
                    id: pageColumn
                    x: 6 * panel.u
                    y: 6 * panel.u
                    width: scroller.width - 12 * panel.u - (scroller.ScrollBar.vertical as FugueScrollBar).breadth // the bar's gutter stays reserved: the page does not shift when it appears
                    spacing: 3 * panel.u

                    // settings.json cannot be used as it is.
                    Repeater {
                        model: panel.inSettingsFile ? panel.model.problems : []
                        delegate: Text {
                            textFormat: Text.PlainText
                            required property string modelData
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            color: panel.look.error
                            font.pixelSize: panel.look.labelSize
                            text: modelData
                        }
                    }

                    // General
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Graph navigation") // "canvas" is the picture to a person; the node view is the Graph (#228)
                        key: "navigation"
                        origin: panel.model.origins["navigation"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("navigation"))
                        note: panel.model.navigation === "legacy"
                              ? qsTr("Left-drag on an empty part of the graph pans and the wheel zooms; Ctrl+drag selects. ComfyUI's default.")
                              : qsTr("Left-drag on an empty part of the graph selects and the wheel pans; Ctrl+wheel zooms.")
                        Choices {
                            Layout.fillWidth: true
                            name: "navigation"
                            current: panel.model.navigation
                            options: [{value: "legacy", text: qsTr("Legacy")}, {value: "standard", text: qsTr("Standard")}]
                            onPicked: value => panel.apply(panel.model.set("navigation", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Magnify small nodes on hover")
                        key: "hover_magnifier"
                        origin: panel.model.origins["hover_magnifier"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("hover_magnifier"))
                        note: qsTr("Zoomed far out, a short hover over a node shows it at full size over itself, so a wire can start there. Off by default.")
                        head: SettingsParts.Toggle {
                            objectName: "hoverMagnifier"
                            text: qsTr("Magnify small nodes on hover")
                            on: panel.model.hoverMagnifier
                            onToggled: value => panel.apply(panel.model.set("hover_magnifier", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Node pictures")
                        key: "picture_mode"
                        origin: panel.model.origins["picture_mode"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("picture_mode"))
                        note: panel.model.pictureMode === "all"
                              ? qsTr("Every node that has a picture shows it.")
                              : panel.model.pictureMode === "sinks"
                                ? qsTr("Only the nodes that load a file and the ones that end a chain (Preview, Save, Compare) show a picture.")
                                : qsTr("Nodes that make a picture, load one or end a chain show it; a node that only changes the one before it does not. A node's right-click menu can show or hide its picture.")
                        Choices {
                            Layout.fillWidth: true
                            name: "pictureMode"
                            current: panel.model.pictureMode
                            options: [{value: "smart", text: qsTr("Smart")}, {value: "sinks", text: qsTr("Sinks and inputs only")},
                                      {value: "all", text: qsTr("All")}]
                            onPicked: value => panel.apply(panel.model.set("picture_mode", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Sampler preview")
                        key: "step_preview"
                        origin: panel.model.origins["step_preview"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("step_preview"))
                        note: panel.model.stepPreview === "off"
                              ? qsTr("The Sampler's card shows nothing until the image is done.")
                              : panel.model.stepPreview === "fast"
                                ? qsTr("The Sampler's card shows a rough picture of the image about eight times while it is made. It costs almost no time. Only for a model on this computer.")
                                : qsTr("The Sampler's card shows the image as the model's decoder draws it, about eight times while it is made. It is clearer and costs a little more time and memory. Only for a model on this computer.")
                        Choices {
                            Layout.fillWidth: true
                            name: "stepPreview"
                            current: panel.model.stepPreview === "tae" ? "vae" : panel.model.stepPreview
                            options: [{value: "off", text: qsTr("Off")}, {value: "fast", text: qsTr("Fast")},
                                      {value: "vae", text: qsTr("Full picture")}]
                            onPicked: value => panel.apply(panel.model.set("step_preview", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("When a model is missing but the same model is on disk")
                        key: "use_on_disk"
                        origin: panel.model.origins["use_on_disk"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("use_on_disk"))
                        note: panel.model.useOnDisk === "ask"
                              ? qsTr("Get ready and the Needs panel offer your file beside the download, with your file chosen. Nothing is swapped until you say yes.")
                              : qsTr("Fugue uses your file by itself when it opens a template, an app or a workflow, and says which file it used, with Undo. The workflow file is changed only when you save it.")
                        Choices {
                            Layout.fillWidth: true
                            name: "useOnDisk"
                            current: panel.model.useOnDisk
                            options: [{value: "use", text: qsTr("Use my file")}, {value: "ask", text: qsTr("Ask me")}]
                            onPicked: value => panel.apply(panel.model.set("use_on_disk", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Reopen tabs at start")
                        key: "restore_tabs"
                        origin: panel.model.origins["restore_tabs"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("restore_tabs"))
                        note: qsTr("Start with the saved workflows that were open when this session ended, on the tab you were on. Each project and the Default session remember their own. A new workflow that was never saved does not come back (its unsaved changes are offered as a recovery copy after a crash). Starting Fugue with a file opens only that file.")
                        head: SettingsParts.Toggle {
                            objectName: "restoreTabs"
                            text: qsTr("Reopen tabs at start")
                            on: panel.model.restoreTabs
                            onToggled: value => panel.apply(panel.model.set("restore_tabs", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("When Fugue starts with nothing open")
                        key: "start_with"
                        origin: panel.model.origins["start_with"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("start_with"))
                        note: panel.model.startWith === "apps"
                              ? qsTr("Start on an empty graph with the Apps window open over it. Reopened tabs or a file open without it.")
                              : panel.model.startWith === "templates"
                              ? qsTr("Start on an empty graph with the Templates window open over it. Reopened tabs or a file open without it.")
                              : qsTr("Start on an empty graph. Apps and Templates are at the top of the left bar.")
                        Choices {
                            Layout.fillWidth: true
                            name: "startWith"
                            current: panel.model.startWith
                            options: [{value: "graph", text: qsTr("Graph")}, {value: "apps", text: qsTr("Apps")},
                                      {value: "templates", text: qsTr("Templates")}]
                            onPicked: value => panel.apply(panel.model.set("start_with", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Get new templates")
                        key: "fetch_templates"
                        origin: panel.model.origins["fetch_templates"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("fetch_templates"))
                        note: qsTr("Fugue looks for new and fixed templates from time to time and keeps them beside the ones that came with it, so they arrive without a new release. Off: only the bundled templates and your own. A template this Fugue cannot open yet never hides the bundled one. %1").arg(panel.model.templatesStatus)
                        head: SettingsParts.Toggle {
                            objectName: "fetchTemplates"
                            text: qsTr("Get new templates")
                            on: panel.model.fetchTemplates
                            onToggled: value => panel.apply(panel.model.set("fetch_templates", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Update my hosts")
                        key: "update_hosts"
                        origin: panel.model.origins["update_hosts"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("update_hosts"))
                        note: qsTr("A host you set up with `fugue pair` whose helper is another build than this Fugue's is updated on its own, from the signed prebuilt helper; a helper that does not answer is put back. Off: Settings > Providers offers Update on its row. Hosts you set up by hand are never changed. A new ssh host with no helper gets one when you first Test it.")
                        head: SettingsParts.Toggle {
                            objectName: "updateHosts"
                            text: qsTr("Update my hosts")
                            on: panel.model.updateHosts
                            onToggled: value => panel.apply(panel.model.set("update_hosts", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Run AI nodes on")
                        key: "run_on"
                        origin: panel.model.origins["run_on"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("run_on"))
                        note: (panel.model.runOnMissing !== "" ? qsTr("\u201c%1\u201d is not set up here: Automatic is used.").arg(panel.model.runOnMissing) + " " : "")
                              + qsTr("Where AI nodes run on this computer, for every workflow left on Automatic. On a computer with no GPU and one host (ssh or RunPod), Automatic means that host. A workflow's own choice and a node's own setting still win. It is never saved into a workflow.")
                        Choices {
                            Layout.fillWidth: true
                            name: "runAiOn"
                            markCurrent: true
                            current: panel.model.runOn
                            options: panel.model.runOnPlaces
                            onPicked: value => panel.apply(panel.model.set("run_on", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "general"
                        title: qsTr("Language")
                        key: "language"
                        origin: panel.model.origins["language"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("language"))
                        note: qsTr("Follows Omarchy's language unless you pick one here.")
                        Choices {
                            Layout.fillWidth: true
                            name: "language"
                            current: panel.model.language
                            options: [{value: "", text: qsTr("Follow Omarchy")}].concat(
                                         panel.model.languages.map(l => ({value: l.code, text: l.name})))
                            onPicked: value => panel.apply(panel.model.set("language", value))
                        }
                    }

                    // Folders
                    FoldersPage {
                        visible: panel.page === "folders"
                        Layout.fillWidth: true
                        host: panel
                    }

                    // Run
                    SettingsParts.Setting {
                        visible: panel.page === "run"
                        title: qsTr("Seeds of new nodes")
                        key: "new_seed"
                        origin: panel.model.origins["new_seed"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("new_seed"))
                        note: qsTr("Randomize makes a new picture each run; fixed starts on a random number that stays.")
                        Choices {
                            Layout.fillWidth: true
                            name: "newSeed"
                            current: panel.model.newSeed
                            options: [{value: "random", text: qsTr("Randomize")}, {value: "fixed", text: qsTr("Fixed")}]
                            onPicked: value => panel.apply(panel.model.set("new_seed", value))
                        }
                    }
                    SettingsParts.Setting {
                        visible: panel.page === "run"
                        title: qsTr("Embed the workflow in new Save Image nodes")
                        key: "embed_workflow"
                        origin: panel.model.origins["embed_workflow"] ?? ""
                        onUseDefaultRequested: panel.apply(panel.model.useDefault("embed_workflow"))
                        note: qsTr("Dropping an image back onto Fugue reloads its workflow. Local file paths are never embedded.")
                        Choices {
                            Layout.fillWidth: true
                            name: "embed"
                            current: panel.model.embedWorkflow
                            options: [{value: "full", text: qsTr("Full")}, {value: "no-prompts", text: qsTr("Without prompts")},
                                      {value: "none", text: qsTr("None")}]
                            onPicked: value => panel.apply(panel.model.set("embed_workflow", value))
                        }
                    }

                    // Providers
                    ProvidersPage {
                        id: providers
                        visible: panel.page === "providers"
                        Layout.fillWidth: true
                        host: panel
                    }

                    // Packs
                    PacksPage {
                        visible: panel.page === "packs"
                        Layout.fillWidth: true
                        host: panel
                    }

                    // Cache (#141): made when first shown, so the page costs nothing until then.
                    Loader {
                        active: panel.page === "cache" || item !== null
                        visible: panel.page === "cache"
                        Layout.fillWidth: true
                        sourceComponent: CachePage { host: panel }
                    }

                    // Keymap
                    SettingsParts.Setting {
                        visible: panel.page === "keymap"
                        title: qsTr("Keymap file")
                        note: qsTr("Your changes to the default keys, as a list of keys added and keys unset. Press ? for every key.")
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2 * panel.u
                            Text {
                                textFormat: Text.PlainText
                                objectName: "keymapPath"
                                text: App.commands.keymapFile
                                color: panel.look.text
                                font.pixelSize: panel.look.textSize
                            }
                            Row {
                                spacing: panel.u
                                SettingsParts.SmallButton {
                                    objectName: "keymapOpen"
                                    text: qsTr("Open")
                                    onClicked: panel.model.openKeymap()
                                }
                                SettingsParts.SmallButton {
                                    objectName: "keymapReload"
                                    text: qsTr("Reload")
                                    onClicked: panel.model.reloadKeymap()
                                }
                            }
                            Text {
                                textFormat: Text.PlainText
                                visible: App.commands.problems.length === 0
                                text: qsTr("No problems.")
                                color: panel.look.label
                                font.pixelSize: panel.look.labelSize
                            }
                            Repeater {
                                model: App.commands.problems
                                delegate: Text {
                                    textFormat: Text.PlainText
                                    required property string modelData
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    color: panel.look.error
                                    font.pixelSize: panel.look.labelSize
                                    text: modelData
                                }
                            }
                        }
                    }

                    // Theme: the kit's look (a preset and six sliders, live; Reset puts them back) as one group of rows, then what the
                    // Omarchy theme says. The sliders change parameters, never per-frame work (docs/canvas-look.md 20.13).
                    Column {
                        id: themePage
                        visible: panel.page === "theme"
                        Layout.fillWidth: true
                        readonly property real frostAmount: panel.model.frost
                        component LookRow: KitRow {
                            id: lookRow
                            required property string settingKey
                            required property string caption
                            required property real amount
                            property alias objectNameOfSlider: slide.objectName
                            look: panel.look
                            label: caption
                            KitSlider {
                                id: slide
                                look: panel.look
                                railWidth: 36 * panel.u
                                from: 0
                                to: 1
                                stepSize: 0.05
                                value: lookRow.amount
                                showValue: true
                                displayScale: 100
                                suffix: "%"
                                text: lookRow.caption
                                onMoved: v => panel.apply(panel.model.set(lookRow.settingKey, Math.round(v * 20) / 20))
                            }
                        }
                        KitSection { look: panel.look; text: qsTr("Look"); topPadding: 0 }
                        KitGroup {
                            look: panel.look
                            KitRow {
                                look: panel.look
                                label: qsTr("Preset")
                                hint: qsTr("Calm is the full look, Flat the plain one.")
                                KitSegmented {
                                    id: presets
                                    objectName: "lookPreset"
                                    look: panel.look
                                    text: qsTr("Look")
                                    readonly property var shown: panel.model.lookPresets.concat([{value: "custom", text: qsTr("Custom")}])
                                    options: shown.map(o => o.text)
                                    optionNames: shown.map(o => "lookPreset-" + o.value)
                                    currentIndex: Math.max(0, shown.findIndex(o => o.value === panel.model.lookPreset))
                                    onMoved: index => { if (shown[index].value !== "custom") panel.apply(panel.model.applyLookPreset(shown[index].value)) }
                                }
                            }
                            // The node card's face (docs/canvas-look.md 20.14, #466): live; the Flat preset also sets it, and the
                            // two can be mixed.
                            KitRow {
                                look: panel.look
                                label: qsTr("Node style")
                                hint: qsTr("Compact cards, or the flat face.")
                                KitSegmented {
                                    objectName: "nodeStyle"
                                    look: panel.look
                                    text: qsTr("Node style")
                                    options: [qsTr("Compact"), qsTr("Flat")]
                                    currentIndex: panel.model.nodeStyle === "flat" ? 1 : 0
                                    onMoved: index => panel.apply(panel.model.set("node_style", index === 1 ? "flat" : "compact"))
                                }
                            }
                            LookRow { objectNameOfSlider: "lookColour"; settingKey: "look_colour"; caption: qsTr("Colour"); amount: panel.model.lookColour }
                            LookRow { objectNameOfSlider: "lookGlow"; settingKey: "look_glow"; caption: qsTr("Glow"); amount: panel.model.lookGlow }
                            KitRow {
                                id: frostRow
                                look: panel.look
                                label: qsTr("Frost")
                                hint: themePage.frostAmount <= 0 ? qsTr("Off: the buttons over a picture are plain.")
                                    : themePage.frostAmount < 0.4 ? qsTr("Light: faintly frosted.")
                                    : themePage.frostAmount < 0.75 ? qsTr("Medium: frosted glass, the picture blurred behind.")
                                    : qsTr("Strong: thick frosted glass.")
                                SettingsParts.SmallButton {
                                    objectName: "useDefault-frost"
                                    visible: (panel.model.origins["frost"] ?? "") === "override"
                                    text: qsTr("Use Default's value")
                                    onClicked: panel.apply(panel.model.useDefault("frost"))
                                }
                                KitSlider {
                                    objectName: "frost"
                                    look: panel.look
                                    railWidth: 36 * panel.u
                                    from: 0
                                    to: 1
                                    stepSize: 0.1
                                    value: themePage.frostAmount
                                    text: qsTr("Frost")
                                    showValue: true
                                    displayScale: 100
                                    suffix: "%"
                                    onMoved: v => panel.apply(panel.model.set("frost", Math.round(v * 10) / 10))
                                }
                            }
                            LookRow { objectNameOfSlider: "lookDepth"; settingKey: "look_depth"; caption: qsTr("Depth"); amount: panel.model.lookDepth }
                            LookRow { objectNameOfSlider: "lookCorners"; settingKey: "look_corners"; caption: qsTr("Corners"); amount: panel.model.lookCorners }
                            KitRow {
                                look: panel.look
                                label: qsTr("Follow Omarchy's rounding")
                                hint: qsTr("The Corners slider starts from the Omarchy theme's window rounding instead of 8 px.")
                                KitToggle {
                                    objectName: "lookCornersOmarchy"
                                    look: panel.look
                                    text: qsTr("Follow Omarchy's rounding")
                                    checked: panel.model.lookCornersOmarchy
                                    onToggled: value => panel.apply(panel.model.set("look_corners_omarchy", value))
                                }
                            }
                            LookRow { objectNameOfSlider: "lookSpacing"; settingKey: "look_spacing"; caption: qsTr("Spacing"); amount: panel.model.lookSpacing }
                            KitRow {
                                look: panel.look
                                label: qsTr("Reset")
                                hint: qsTr("Back to Calm.")
                                SettingsParts.SmallButton {
                                    objectName: "lookFile"
                                    text: qsTr("Open look file…")
                                    onClicked: panel.model.openLookFile()
                                }
                                SettingsParts.SmallButton {
                                    objectName: "lookReset"
                                    text: qsTr("Reset to defaults")
                                    onClicked: panel.apply(panel.model.applyLookPreset("calm"))
                                }
                            }
                        }
                        Text {
                            textFormat: Text.PlainText
                            width: parent.width
                            topPadding: panel.u
                            leftPadding: 2 * panel.u
                            wrapMode: Text.Wrap
                            color: panel.look.label
                            font.pixelSize: panel.look.labelSize
                            text: qsTr("A preset sets the sliders; moving one makes it Custom. A look.json file in the settings folder can set any look parameter by name.")
                        }
                        KitSection { look: panel.look; text: qsTr("Omarchy theme") }
                        KitGroup {
                            look: panel.look
                            KitRow {
                                look: panel.look
                                label: qsTr("Mode")
                                Text { textFormat: Text.PlainText; text: App.theme.light ? qsTr("Light") : qsTr("Dark"); color: panel.look.text; font.pixelSize: panel.look.textSize }
                            }
                            KitRow {
                                look: panel.look
                                label: qsTr("Window rounding")
                                Text { textFormat: Text.PlainText; text: App.theme.radius; color: panel.look.text; font.pixelSize: panel.look.textSize }
                            }
                            KitRow {
                                look: panel.look
                                label: qsTr("Text size")
                                Text { textFormat: Text.PlainText; text: App.theme.textSize; color: panel.look.text; font.pixelSize: panel.look.textSize }
                            }
                            KitRow {
                                look: panel.look
                                label: qsTr("Colors")
                                hint: qsTr("Fugue follows the Omarchy theme and the desktop text size; change them in Omarchy.")
                                Flow {
                                    id: swatches
                                    width: 52 * panel.u
                                    spacing: panel.u
                                    Repeater {
                                        model: Object.keys(App.theme.colors)
                                        delegate: Rectangle {
                                            required property string modelData
                                            width: 4 * panel.u
                                            height: 4 * panel.u
                                            radius: panel.look.smallCorner
                                            color: App.theme.colors[modelData]
                                            border.width: 1
                                            border.color: panel.look.hairline
                                            Accessible.name: modelData
                                            ToolTip.visible: swatchHover.hovered
                                            ToolTip.delay: App.theme.look.tooltipDelay
                                            ToolTip.text: modelData
                                            HoverHandler { id: swatchHover }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // The refusal of the last change, and where the settings live.
        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: panel.look.hairline }
        RowLayout {
            Layout.fillWidth: true
            Layout.margins: 3 * panel.u
            Layout.leftMargin: 6 * panel.u
            Layout.rightMargin: 6 * panel.u
            Text {
                textFormat: Text.PlainText
                objectName: "settingsError"
                Layout.fillWidth: true
                visible: panel.error !== ""
                text: panel.error
                wrapMode: Text.Wrap
                color: panel.look.error
                font.pixelSize: panel.look.labelSize
            }
            Text {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                visible: panel.error === ""
                elide: Text.ElideMiddle
                // Where the page's changes go; the keymap and theme pages say it themselves.
                text: panel.page === "providers" ? qsTr("Saved to %1 as you change it.").arg(panel.model.providersPath)
                    : panel.inSettingsFile ? qsTr("Saved to %1 as you change it.").arg(panel.model.path) : ""
                color: panel.look.label
                font.pixelSize: panel.look.captionSize
            }
            Text {
                textFormat: Text.PlainText
                text: qsTr("Esc to close")
                color: panel.look.label
                font.pixelSize: panel.look.captionSize
            }
        }
      }
    }
}
