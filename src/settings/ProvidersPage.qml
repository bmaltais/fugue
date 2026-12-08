pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../kit"
import "../canvas"
import "../kit/KitKeys.js" as KitKeys

// The Providers page of the settings panel (spec 8.2, 8.8), on the Drift kit: a search box, then one line per service in a list
// (name, what it offers, its status, its switch) in a card per machine (heading: This computer, gx10, RunPod, Cloud services), one of them
// open at a time to show its settings in a tray, and a closed row
// "Add a computer or service" that holds the well-known services by goal (provider_presets.h). The search filters the list and the catalogue as you
// type (SettingsModel.providerMatches). A cloud service opens on its Key; its name, address and rare settings sit under Advanced. A key
// shows only whether it is set: typing one sends it to the model once, and it is never shown (the eye shows what is being typed, not
// what is stored). Adding a service opens its row with the focus where the person types next. Defaults (no providers.json yet) say
// "Built in" until the first change writes them all. The RunPod card is one account: its heading sums the pods that run, and its tray
// holds the one key every RunPod entry uses, the volumes they name and "Add another pod…"; each RunPod line is one pod.
//
// The list is made again on every change, so the page keeps its own state by the instance's NAME, not its place: which row is open
// (`expandedName`), which have Advanced open (`advancedOpen`), and where the focus was (`keep`, put back by `restoreFocus()` when
// the row is made again). A row that moves keeps its state because the name moves with it.
ColumnLayout {
    id: page
    required property var host // the SettingsPanel: its model and apply()
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    readonly property SettingsModel model: host.model
    spacing: 0
    Component.onCompleted: {
        model.checkProviders() // a light, bounded check of the services on this computer and network: the lines say what answered
        accountOpen = model.providers.some(p => p.runpod && !p.keySet) // RunPod with no key: its heading's tray opens on the Key
    }

    Connections { // an entry added, or the file changed outside: what has no fresh answer is asked (the rest is kept)
        target: page.model
        function onProvidersChanged() { page.model.checkProviders() }
    }

    property string expandedName // the one open row ("" none)
    property var advancedOpen: ({}) // name -> true
    property var storageOpen: ({}) // name -> true: a RunPod row's "Keep models between pods"
    property var foldersOpen: ({}) // name -> true: an ssh host's "Model folders"
    property bool catalogueOpen: false
    property bool moreWaysOpen: false // the catalogue's "More ways to connect", folded until asked (a search shows what it finds there anyway)
    property string revealName // the row that is opening scrolls itself into view while it grows
    property var keep: null // {name, part}: the focus to put back once the list is made again
    property string tabName // the last header used: the only one Tab stops on
    property int removeRow: -1
    property string keepMachine // the machine whose heading has the focus again once the cards are made again (after a move by key)
    property bool accountOpen: false // the RunPod heading's tray: the account every RunPod entry shares (its key, its volumes)
    // What the RunPod heading shows each second: the pods that run and what they cost, whether one holds the key (RunPodModel::group).
    readonly property var runpodGroup: { void page.model.runpod.tick; void page.model.providers; return page.model.runpod.group() }

    readonly property string query: search.text.trim()
    readonly property bool searching: query !== ""
    readonly property bool locked: model.providersProblem !== ""
    readonly property var presets: model.providerPresets()
    readonly property var shownPresets: searching ? presets.filter(p => model.providerMatches(query, p)) : presets
    readonly property var shownNames: model.providers.filter(i => !searching || model.providerMatches(query, i)).map(i => i.name)
    readonly property bool nothing: searching && shownNames.length === 0 && shownPresets.length === 0
    readonly property string tabRow: shownNames.includes(tabName) ? tabName : (shownNames.length > 0 ? shownNames[0] : "")

    // The machines in order, each with its services (the model's rows, which the engine keeps together): [{id, title, kind, meta, members}].
    readonly property var machineGroups: {
        const groups = []
        for (const entry of model.providers) {
            if (entry.machineFirst)
                groups.push({id: entry.machineId, title: entry.machineTitle, kind: entry.machineKind, meta: entry.machineMeta, members: []})
            groups[groups.length - 1].members.push(entry)
        }
        return groups
    }

    // --- state, kept by name ------------------------------------------------------------------

    function allRows() {
        const found = []
        for (let g = 0; g < machines.count; ++g) {
            const card = machines.itemAt(g)
            for (let k = 0; card && k < card.serviceRepeater.count; ++k) {
                const r = card.serviceRepeater.itemAt(k) as KitDisclosureRow
                if (r)
                    found.push(r)
            }
        }
        return found
    }
    function indexOfName(name) { return allRows().find(r => r.rowKey === name)?.index ?? -1 }
    function rowByName(name) { return allRows().find(r => r.rowKey === name) ?? null }
    function findPart(item, objectName) {
        if (item.objectName === objectName && item.visible)
            return item
        for (const child of item.children) {
            const found = page.findPart(child, objectName)
            if (found)
                return found
        }
        return null
    }
    // Remembers where the focus is, to put it back when the rows are made again (a change rebuilds them all).
    function noteFocus() {
        keep = null
        const focused = page.Window.activeFocusItem
        let part = ""
        for (let p = focused; p; p = p.parent) {
            if (part === "" && p.objectName && p.objectName.startsWith("provider"))
                part = p.objectName.replace(/-\d+/, "-#")
            else if (part === "" && p.objectName && p.objectName.startsWith("runpod")) // RunPodRows: one per row, its names carry no row
                part = p.objectName
            const r = p as KitDisclosureRow
            if (r && r.rowKey !== "") {
                keep = {name: r.rowKey, part: part === "" || focused === r.header ? "header" : part}
                return
            }
        }
        const pod = model.providers.find(i => i.runpod)
        if (part.startsWith("runpodAccount") && pod) // the RunPod heading's tray: kept by the first RunPod entry's name
            keep = {name: pod.name, part: part}
    }
    function restoreFocus() {
        if (!keep)
            return
        const at = indexOfName(keep.name)
        const part = keep.part
        keep = null
        if (at < 0)
            return
        const inAccount = part.startsWith("runpodAccount") ? findPart(machinesColumn, part) : null
        if (inAccount) {
            (inAccount.input ?? inAccount).forceActiveFocus(Qt.OtherFocusReason)
            return
        }
        const r = allRows().find(row => row.index === at)
        const target = part === "header" ? r.header : (findPart(r, part.replace("-#", "-" + at)) ?? r.header)
        const focusable = target.input ?? target // a field's text input, else the item itself
        focusable.forceActiveFocus(Qt.OtherFocusReason)
    }
    // Runs a model change that rebuilds the rows, keeping the focus. `rename` {from, to} carries the state of a row whose name changes.
    function edit(call, rename) {
        noteFocus()
        if (rename)
            page.carry(rename.from, rename.to)
        const ok = page.host.apply(call())
        if (!ok && rename)
            page.carry(rename.to, rename.from)
        return ok
    }
    function moveMachine(card, delta) {
        if (page.searching || page.locked || card.index + delta < 0 || card.index + delta >= page.machineGroups.length)
            return
        page.keepMachine = card.modelData.id
        if (!page.edit(() => page.model.moveMachine(card.modelData.members[0].row, delta)))
            page.keepMachine = ""
    }
    function carry(from, to) {
        if (expandedName === from)
            expandedName = to
        if (tabName === from)
            tabName = to
        if (keep && keep.name === from)
            keep = {name: to, part: keep.part}
        const moved = map => {
            const next = Object.assign({}, map)
            if (from in next) {
                next[to] = next[from]
                delete next[from]
            }
            return next
        }
        advancedOpen = moved(advancedOpen)
        storageOpen = moved(storageOpen)
        foldersOpen = moved(foldersOpen)
    }
    function flip(map, name) {
        const next = Object.assign({}, map)
        next[name] = !(map[name] === true)
        return next
    }
    function setExpanded(name, open) {
        if (!open) {
            if (expandedName === name)
                expandedName = ""
            return
        }
        if (expandedName === name)
            return
        const was = rowByName(expandedName)
        const now = rowByName(name)
        // The row that was open closes at once; when it is above, the page drops by its body so the new row stays under the pointer.
        if (was) {
            was.animate = false
            if (now && was.y < now.y)
                page.host.scrollBy(-was.shown)
        }
        revealName = name
        revealTimer.restart()
        expandedName = name
        if (was)
            Qt.callLater(() => was.animate = true)
    }
    Timer { id: revealTimer; interval: 400; onTriggered: page.revealName = "" }

    // Start of a pod, from its line or the Run on menu's "Start pod: X": the tray holds the price question, so its row opens and scrolls into
    // view there. Pressing Start on an entry that was off means to use it.
    function startPod(name) {
        const at = model.providers.findIndex(p => p.name === name)
        if (at >= 0 && !model.providers[at].enabled)
            page.edit(() => page.model.setProviderField(at, "enabled", true))
        Qt.callLater(() => {
            page.setExpanded(name, true)
            revealName = name // the question grows the open row: it is shown whole as it does
            revealTimer.restart()
            page.model.runpod.prepareStart(name)
        })
    }
    // Opens a service's row and puts the focus on a part of it.
    function show(name, part) {
        page.setExpanded(name, true)
        keep = {name: name, part: part}
        Qt.callLater(page.restoreFocus)
    }
    // Whether Add of this preset goes to the entry already there (one account per cloud service; RunPod is the exception: one
    // account, several entries).
    function presetAdded(p) {
        return p.keyUrl !== "" && p.type !== "runpod" && model.providers.some(x => x.preset === p.id)
    }
    // `address`: what the person typed on the row of a preset that asks for it first (a helper by address), or an ssh host's
    // destination from the computer field. The name of the entry added, or "" when none was.
    function addPreset(id, address) {
        const p = presets.find(x => x.id === id)
        if (!p)
            return ""
        if (presetAdded(p)) {
            page.show(model.providers.find(x => x.preset === id).name, "providerKey-#")
            return ""
        }
        const name = model.presetName(id, address ?? "")
        const wasOpen = expandedName
        const accountWasOpen = accountOpen
        search.text = ""
        expandedName = name
        revealName = name
        revealTimer.restart()
        keep = {name: name, part: model.presetFocus(id)}
        if (keep.part === "runpodAccountKey") // no RunPod key yet: it is asked once, in the RunPod heading's tray
            accountOpen = true
        if (!page.host.apply(model.addPreset(id, address ?? ""))) {
            expandedName = wasOpen
            accountOpen = accountWasOpen
            keep = null
            return ""
        }
        catalogueOpen = false
        return name
    }
    // The computer field of "Run AI models on another computer": an ssh host by the name typed or chosen, then today's Test (connect and
    // describe; with no helper there, the install it offers).
    function addComputer(destination) {
        const name = addPreset("ssh-host", destination)
        if (name !== "")
            model.testProvider(name)
    }
    // The Tailscale network as the computer field lists it (SettingsModel::readTailnet), read when the field opens; empty until then.
    property var tailnet: ({})
    // The trash always asks, naming what is lost (provider_lifecycle.h).
    function askRemove(row) {
        page.removeRow = row
        removeAsk.open()
    }
    // The line the focus goes to once `name` is gone: the next shown, else the one before.
    function nextAfter(name) {
        const at = shownNames.indexOf(name)
        return at >= 0 ? (shownNames[at + 1] ?? shownNames[at - 1] ?? "") : ""
    }
    // An uninstall the trash started went well: the entry goes as a plain removal takes it.
    Connections {
        target: page.model.hostUpdates
        function onUninstalled(name, ok) {
            const at = page.model.providers.findIndex(each => each.name === name)
            if (ok && at >= 0)
                page.removeNow(at, page.nextAfter(name))
        }
    }
    // Whether the line has the Start/Stop and trash: every entry but one the system found.
    function controlled(instance) {
        return instance.lifecycle.kind !== "none"
    }
    function removeNow(row, next) {
        const name = model.providers[row].name
        if (expandedName === name)
            expandedName = ""
        keep = next !== "" ? {name: next, part: "header"} : null
        if (page.host.apply(model.removeProvider(row))) {
            if (next === "")
                search.focusField()
        } else {
            keep = null
        }
    }
    function focusName(name) {
        const r = rowByName(name)
        if (r)
            r.focusHeader()
    }
    // Up, Down, Home and End on a header: the next visible header, none past the ends (Down from the last goes on to "Add a computer or service").
    function step(name, delta) {
        const at = shownNames.indexOf(name)
        if (at < 0)
            return
        if (Math.abs(delta) >= 1000)
            focusName(shownNames[delta < 0 ? 0 : shownNames.length - 1])
        else if (at + delta >= shownNames.length)
            catalogue.focusHeader()
        else if (at + delta >= 0)
            focusName(shownNames[at + delta])
    }
    function focusFirst() {
        if (shownNames.length > 0) {
            focusName(shownNames[0])
            return
        }
        for (const p of shownPresets) {
            const chip = findPart(catalogueBody, "providerPresetAdd-" + p.id) ?? findPart(catalogueBody, "providerPresetShow-" + p.id)
            if (chip) {
                chip.forceActiveFocus(Qt.TabFocusReason)
                return
            }
        }
    }
    // The dim line of a body: what a cloud service is sent, else where it runs (the engine's placement, as the Where column).
    // The first line of a found service's page: who runs it, and that Fugue leaves it alone.
    function foundLine(modelData) {
        if (modelData.type === "fugue-helper")
            return qsTr("Fugue's own engine for your model files on this computer. It starts when a run needs it and stops after a while without a job.")
        return modelData.machineKind === "machine"
               ? qsTr("Found on this computer. omarchy-local-ai runs these models; Fugue uses them as they are and never starts or stops them.")
               : qsTr("Found by omarchy-local-ai on %1. It runs these models; Fugue uses them as they are and never starts or stops them.").arg(modelData.machineTitle)
    }
    function placementLine(modelData) {
        if (modelData.privacy !== "")
            return modelData.privacy
        return modelData.placement === "cloud" && modelData.host !== "" ? qsTr("At %1").arg(modelData.host) : modelData.placementText
    }

    Connections { // Ctrl+F, taken by the window (SettingsWindow.qml); unused in the command registry
        target: page.host
        function onFindRequested() { if (page.visible) search.focusField() }
    }

    Text {
        Layout.fillWidth: true
        Layout.leftMargin: 2 * page.u
        text: qsTr("Services that run models, tried top to bottom.")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: page.look.label
        font.pixelSize: page.look.labelSize
    }

    RowLayout {
        visible: page.model.providersProblem !== ""
        Layout.fillWidth: true
        Layout.topMargin: 2 * page.u
        spacing: page.u
        Text {
            textFormat: Text.PlainText
            id: problemText
            objectName: "providersProblem"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            color: page.look.error
            font.pixelSize: page.look.labelSize
            text: qsTr("%1 cannot be read, so nothing here can change until it is fixed: %2")
                      .arg(page.model.providersPath).arg(page.model.providersProblem)
        }
        KitCopyButton {
            objectName: "providersProblemCopy"
            look: page.look
            Layout.alignment: Qt.AlignTop
            copyText: problemText.text
        }
    }

    KitSearch {
        id: search
        objectName: "providerSearch"
        Layout.fillWidth: true
        Layout.topMargin: 3 * page.u
        look: page.look
        placeholder: qsTr("Search services")
        // Typing opens the catalogue, so a service that is not on the list yet shows up in the same search.
        onTextChanged: if (text.trim() !== "") page.catalogueOpen = true
        onDown: page.focusFirst()
        onAccepted: page.focusFirst()
    }

    // --- the list ------------------------------------------------------------------------------

    // The rows of a machine's card: one Component, made by each machine's Repeater below with that entry's map as `modelData`.
    Component {
        id: serviceRow
        KitDisclosureRow {
            id: row
            required property var modelData
            readonly property int index: modelData.row // its place in the whole list, which the model's setters take
                readonly property bool cloud: modelData.cloud === true
                readonly property string keyUrl: WebLink.address(modelData.keyUrl ?? "") // only a plain web address, in its encoded form; else empty, and no "Get a key"
                readonly property bool advancedShown: page.advancedOpen[modelData.name] === true
                readonly property bool runpod: modelData.runpod === true // RunPodRows lays out all of its settings, ending in Start
                readonly property bool ssh: modelData.ssh === true // an ssh host: a destination instead of an address, no key, and a Test
                readonly property var test: page.model.providerTests[modelData.name] ?? null
                // A host `fugue pair` set up (spec 8.7): an offer to update its helper to this Fugue's engine build, and how it went.
                readonly property var hostUpdate: page.model.hostUpdates.hosts[modelData.name] ?? null
                readonly property bool found: modelData.found === true // the system provides it: what it offers and its status, nothing to edit, switch or remove
                readonly property bool podHeld: modelData.podHeld === true // a RunPod pod is recorded: name and Remove wait for Stop
                // A pod, read each second: its status word ("Running · $0.42") and the dim line that tells it from the other pods.
                readonly property var podLive: { const second = page.model.runpod.tick; return runpod && second >= 0 ? page.model.runpod.status(modelData.name) : ({}) }
                readonly property string podLine: { void page.model.runpod.tick; void page.model.runpod.gpus; return runpod ? page.model.runpod.podLine(modelData.name) : "" }
                readonly property var plainFields: runpod ? [] : modelData.fields.filter(f => !f.advanced && !(ssh && f.name === "models")) // an ssh host's model folders are the list below, not a text field
                readonly property var advancedFields: runpod ? [] : modelData.fields.filter(f => f.advanced)
                property bool reveal: false

                objectName: "providerRow-" + index
                rowKey: modelData.name
                statusName: "providerStatus-" + index
                bodyName: "providerBody-" + index
                look: page.look
                visible: !page.searching || page.shownNames.includes(modelData.name)
                label: modelData.offerTitle
                accessibleName: modelData.offerTitle === modelData.machineTitle ? modelData.offerTitle : qsTr("%1 on %2").arg(modelData.offerTitle).arg(modelData.machineTitle)
                note: modelData.serviceTitle
                subtitle: runpod ? podLine : modelData.serviceLine
                chips: modelData.chips
                where: modelData.name !== modelData.offerTitle ? modelData.name : ""
                status: runpod && (podLive.statusText ?? "") !== "" ? podLive.statusText : modelData.statusText
                statusStrong: modelData.statusStrong
                expanded: page.expandedName === modelData.name
                tabStop: page.tabRow === modelData.name
                bodyEnabled: !page.locked
                onExpandRequested: value => page.setExpanded(modelData.name, value)
                onStepRequested: delta => page.step(modelData.name, delta)
                onMoveRequested: delta => {
                    const to = row.index + delta
                    if (!page.searching && !page.locked && !(delta < 0 ? row.modelData.machineFirst : row.modelData.machineLast))
                        page.edit(() => page.model.moveProvider(row.index, to))
                }
                onShownChanged: if (page.revealName === modelData.name) page.host.showAll(row, header.height + shown)
                Connections {
                    target: row.header
                    function onActiveFocusChanged() { if (row.header.activeFocus) page.tabName = row.modelData.name }
                }

                readonly property var lifecycle: modelData.lifecycle
                readonly property bool controlled: page.controlled(modelData)
                // A pod's state is read each second: Start asks, a starting pod waits, Stop ends it.
                readonly property string lifeState: !runpod ? lifecycle.state : readPodState()
                // A pod with its id (booting or ready) can always be stopped: it bills from the start. Only the round trip before it has an id
                // (the price question's answer, the create call) and the stop itself wait.
                property bool stopAsked: false
                onLifeStateChanged: if (lifeState !== "stopping") stopAsked = false
                function readPodState() {
                    const second = page.model.runpod.tick
                    const s = second >= 0 ? page.model.runpod.status(modelData.name) : ({})
                    if (s.up === true)
                        return stopAsked && s.busy ? "stopping" : "running"
                    return s.busy || s.state === "creating" ? "starting" : "stopped"
                }
                function startNow() {
                    if (runpod)
                        page.startPod(modelData.name)
                    else
                        page.edit(() => page.model.setProviderField(index, "enabled", true))
                }
                function stopNow() {
                    if (runpod) {
                        stopAsked = true
                        page.model.runpod.stop(modelData.name)
                    }
                    else
                        page.edit(() => page.model.setProviderField(index, "enabled", false)) // only `enabled`: the key and settings stay
                }
                spaceActs: controlled
                deletable: controlled
                onActionRequested: life.activate()
                onDeleteRequested: life.askTrash()

                trailing: [
                    KitLifecycle {
                        id: life
                        toggleName: "providerLifecycle-" + row.index
                        trashName: "providerTrash-" + row.index
                        visible: row.controlled
                        look: page.look
                        tabStop: row.tabStop
                        phase: row.lifeState
                        startLabel: row.lifecycle.startLabel
                        stopLabel: row.lifecycle.stopLabel
                        startLocked: row.lifecycle.startLocked
                        trashLabel: row.lifecycle.trashLabel
                        trashLocked: row.lifecycle.trashLocked
                        locked: page.locked
                        lockedReason: qsTr("Fix providers.json first")
                        onStartRequested: row.startNow()
                        onStopRequested: row.stopNow()
                        onTrashRequested: page.askRemove(row.index)
                    }
                ]

                // The rows two places share: a cloud service keeps them under Advanced, the others show them first.
                Component {
                    id: nameRow
                    KitRow {
                        look: page.look
                        label: qsTr("Name")
                        SettingsParts.Field {
                            objectName: "providerName-" + row.index
                            label: qsTr("Name")
                            value: row.modelData.name
                            placeholder: qsTr("Name")
                            onCommitted: text => page.edit(() => page.model.setProviderField(row.index, "name", text),
                                                           {from: row.modelData.name, to: text.trim()})
                        }
                    }
                }
                Component {
                    id: addressRow
                    KitRow {
                        look: page.look
                        label: row.ssh ? qsTr("Destination") : qsTr("Address")
                        hint: row.ssh ? qsTr("As your ssh config names the host: gx10, or user@host") : row.cloud ? qsTr("Empty is the service's own") : ""
                        SettingsParts.Field {
                            objectName: "providerAddress-" + row.index
                            label: row.ssh ? qsTr("Destination") : qsTr("Address")
                            value: row.modelData.address
                            placeholder: row.ssh ? qsTr("gx10 or user@host") : qsTr("Default")
                            onCommitted: text => page.edit(() => page.model.setProviderField(row.index, "address", text))
                        }
                    }
                }
                // A setting of the module: a text field, or a switch.
                Component {
                    id: fieldRow
                    KitRow {
                        id: fr
                        required property var modelData
                        look: page.look
                        label: modelData.label
                        hint: modelData.hint
                        target: modelData.isBool ? fieldSwitch : null
                        SettingsParts.Field {
                            visible: !fr.modelData.isBool
                            objectName: "providerField-" + row.index + "-" + fr.modelData.name
                            label: fr.modelData.label
                            secret: fr.modelData.secret
                            value: fr.modelData.secret ? "" : fr.modelData.value
                            placeholder: fr.modelData.secret ? (fr.modelData.set ? qsTr("Set; type a new one to replace it") : qsTr("None")) : ""
                            onCommitted: text => {
                                if (!fr.modelData.secret || text !== "")
                                    page.edit(() => page.model.setProviderField(row.index, fr.modelData.name, text))
                            }
                        }
                        SettingsParts.Toggle {
                            id: fieldSwitch
                            visible: fr.modelData.isBool
                            objectName: "providerField-" + row.index + "-" + fr.modelData.name
                            text: fr.modelData.label
                            on: fr.modelData.value === "true"
                            onToggled: value => page.edit(() => page.model.setProviderField(row.index, fr.modelData.name, value))
                        }
                    }
                }

                // What it is sent (a cloud service) or where it runs, and whether it is only the built-in default.
                Item {
                    width: parent.width
                    height: line.height + 3 * page.u
                    Flow {
                        id: line
                        x: page.look.params.rowPadLeft * page.u
                        y: 1.5 * page.u
                        width: parent.width - (page.look.params.rowPadLeft + page.look.params.rowPadRight) * page.u
                        Text {
                            objectName: "providerPrivacy-" + row.index
                            width: Math.min(implicitWidth, line.width)
                            wrapMode: Text.Wrap
                            text: row.found ? page.foundLine(row.modelData) : row.modelData.privacy !== "" ? row.modelData.privacy : page.placementLine(row.modelData)
                            textFormat: Text.PlainText
                            color: page.look.label
                            font.pixelSize: page.look.labelSize
                        }
                        Text {
                            objectName: "providerDefault-" + row.index
                            visible: !row.modelData.saved
                            text: qsTr(" · Built in")
                            textFormat: Text.PlainText
                            color: page.look.label
                            font.pixelSize: page.look.labelSize
                        }
                    }
                }
                Repeater { model: row.cloud || row.found ? 0 : 1; delegate: addressRow }
                Repeater { model: row.cloud || row.found ? 0 : 1; delegate: nameRow }
                // A found service: what it offers, and whether it answers. The Test row below asks again where there is something to ask.
                KitRow {
                    objectName: "providerOffers-" + row.index
                    look: page.look
                    visible: row.found
                    label: qsTr("Offers")
                    hintLines: 3
                    hint: row.modelData.serviceLine !== "" ? "%1 · %2".arg(row.modelData.offerTitle).arg(row.modelData.serviceLine) : row.modelData.offerTitle
                }
                KitRow {
                    objectName: "providerFoundStatus-" + row.index
                    look: page.look
                    visible: row.found && !row.modelData.checkable
                    label: qsTr("Status")
                    hintLines: 3
                    hint: row.modelData.statusReason !== "" ? qsTr("%1: %2").arg(row.modelData.statusText).arg(row.modelData.statusReason) : row.modelData.statusText
                }
                KitRow {
                    look: page.look
                    // ssh authenticates (the session's own key is made when it starts and never stored); RunPod's one key is its heading's
                    visible: !row.ssh && !row.found && !row.runpod
                    label: qsTr("Key")
                    hint: row.modelData.keySet ? qsTr("Saved; type a new one to replace it")
                          : !row.modelData.keyRequired ? qsTr("Only if the server asks for one")
                          : row.modelData.enabled ? qsTr("Needed before %1 can run").arg(row.modelData.name) : ""
                    SettingsParts.Field {
                        id: keyField
                        objectName: "providerKey-" + row.index
                        secret: true
                        reveal: row.reveal
                        label: qsTr("Key")
                        placeholder: row.modelData.keySet ? "••••••••••••" : row.cloud ? qsTr("Paste your %1 key").arg(row.modelData.name) : qsTr("No key")
                        onCommitted: text => {
                            row.reveal = false
                            if (text !== "")
                                page.edit(() => page.model.setProviderField(row.index, "key", text))
                        }
                        adornment: SettingsParts.KeyEye {
                            objectName: "providerKeyShow-" + row.index
                            shown: row.reveal
                            onToggled: row.reveal = !row.reveal
                        }
                    }
                    KitChip {
                        objectName: "providerKeyClear-" + row.index
                        look: page.look
                        visible: row.modelData.keySet
                        text: qsTr("Clear key")
                        onTapped: page.edit(() => page.model.setProviderField(row.index, "key", ""))
                    }
                }
                KitRow {
                    look: page.look
                    visible: !row.modelData.keySet && row.keyUrl !== "" && !row.found && !row.runpod // once the key is saved there is nothing to get
                    label: qsTr("Get a key")
                    hint: row.keyUrl.replace(/^https?:\/\//, "")
                    KitChip {
                        objectName: "providerKeyGet-" + row.index
                        look: page.look
                        text: qsTr("Get a key")
                        tip: row.keyUrl
                        onTapped: WebLink.open(row.keyUrl)
                    }
                }
                // RunPod: GPUs, volume, limits, Advanced, then Start and the pod as it runs (RunPodRows.qml).
                Repeater {
                    model: row.runpod ? 1 : 0
                    delegate: RunPodRows {
                        provider: row.modelData
                        runpod: page.model.runpod
                        look: page.look
                        locked: page.locked
                        storageOpen: page.storageOpen[row.modelData.name] === true
                        advancedOpen: row.advancedShown
                        onStorageToggled: page.storageOpen = page.flip(page.storageOpen, row.modelData.name)
                        onPickGpus: {
                            const cloud = row.modelData.fields.find(f => f.name === "cloud")
                            const center = row.modelData.fields.find(f => f.name === "datacenter")
                            gpuPicker.openFor(row.modelData.name, cloud && cloud.value !== "" ? cloud.value : "SECURE", center ? center.value : "")
                        }
                        onPickDataCenter: volumeOnly => dcPicker.openFor(row.modelData.name, volumeOnly)
                        onShowLog: podLog.openFor(row.modelData.name)
                        onQuestionClosed: Qt.callLater(() => life.toggleChip.forceActiveFocus(Qt.TabFocusReason))
                        onAdvancedToggled: page.advancedOpen = page.flip(page.advancedOpen, row.modelData.name)
                        onEdited: (field, text) => page.edit(() => page.model.setProviderField(row.index, field, text),
                                                             field === "name" ? {from: row.modelData.name, to: text.trim()} : undefined)
                    }
                }
                // The module's own settings; the rare ones, and a cloud service's name and address, sit under Advanced.
                Repeater { model: row.plainFields; delegate: fieldRow }
                // What a paid service may cost in a month (#403): Fugue warns near the end and starts no paid job past it. The hint is the month so far.
                KitRow {
                    visible: row.modelData.paid === true
                    look: page.look
                    label: qsTr("Monthly budget (USD)")
                    hint: row.modelData.spendProblem !== "" ? row.modelData.spendProblem : row.modelData.spendLine
                    SettingsParts.Field {
                        objectName: "providerBudget-" + row.index
                        label: qsTr("Monthly budget (USD)")
                        value: row.modelData.budget
                        placeholder: qsTr("No limit")
                        onCommitted: text => page.edit(() => page.model.setProviderField(row.index, "monthly_budget_usd", text))
                    }
                }
                // A service on this computer or the network (omarchy-local-ai, a Fugue helper, a model server): ask it again, and say why it did not answer.
                KitRow {
                    look: page.look
                    visible: row.modelData.checkable === true && row.modelData.enabled
                    label: qsTr("Test")
                    hintLines: 3
                    hint: row.modelData.checkLine !== "" ? row.modelData.checkLine : qsTr("Asks it now whether it answers")
                    KitChip {
                        objectName: "providerCheck-" + row.index
                        look: page.look
                        text: qsTr("Test")
                        Accessible.name: qsTr("Test %1").arg(row.modelData.name)
                        dimmed: row.modelData.status === "checking"
                        onTapped: if (!dimmed) page.model.testProvider(row.modelData.name)
                    }
                }
                // An ssh host: connect, run describe, and say what answered (the GPU, the helper and engine build) or why not.
                KitRow {
                    look: page.look
                    visible: row.ssh
                    label: qsTr("Test")
                    hintLines: 5
                    hint: row.test ? (row.test.text ?? "") : qsTr("Connects with ssh and asks the helper what it is")
                    KitChip {
                        objectName: "providerTest-" + row.index
                        look: page.look
                        text: qsTr("Test")
                        dimmed: row.modelData.address === "" || (row.test !== null && (row.test.state === "running" || row.test.state === "installing"))
                        tip: row.modelData.address === "" ? qsTr("Set the destination first") : ""
                        onTapped: if (!dimmed) page.model.testProvider(row.modelData.name)
                    }
                }
                // After a Test that answered: one click makes this host the place AI nodes run (Settings > General > Run AI nodes on).
                KitRow {
                    look: page.look
                    visible: row.ssh && row.test !== null && row.test.state === "ok" && page.model.runOn !== row.modelData.name
                    label: qsTr("AI nodes")
                    hint: qsTr("Run the AI nodes of every workflow left on Automatic here")
                    KitChip {
                        objectName: "providerUseForAi-" + row.index
                        look: page.look
                        text: qsTr("Use %1 for AI nodes").arg(row.modelData.name)
                        tip: qsTr("Sets Run AI nodes on to this host; a workflow's own choice and a node's own setting still win")
                        onTapped: page.edit(() => page.model.set("run_on", row.modelData.name))
                    }
                }
                // After a host's Test or a failed install: one cause and one action (engine/provider_todo.h), never the stale Test's advice beside the install's own.
                KitRow {
                    objectName: "providerTodo-" + row.index
                    look: page.look
                    visible: row.modelData.todoText !== ""
                    label: qsTr("What to do")
                    hintLines: 3
                    hint: row.modelData.todoText
                    // No helper on the host: install it from here (pairing's own install, as `fugue pair --ssh` runs it), or copy the command.
                    KitChip {
                        objectName: "providerInstall-" + row.index
                        look: page.look
                        visible: row.modelData.todoCommand !== ""
                        text: qsTr("Install helper")
                        dimmed: row.hostUpdate !== null && row.hostUpdate.state === "running"
                        tip: dimmed ? qsTr("The install is running") : qsTr("Downloads this Fugue's signed helper and installs it in ~/.local/lib/fugue on the host; if it does not answer, it is removed again")
                        onTapped: if (!dimmed) page.model.hostUpdates.install(row.modelData.name)
                    }
                    KitChip {
                        objectName: "providerTestCopy-" + row.index
                        property bool copied: false
                        look: page.look
                        visible: row.modelData.todoCommand !== ""
                        glyph: copied ? "check" : "copy"
                        text: copied ? qsTr("Copied") : qsTr("Copy the command")
                        tip: row.modelData.todoCommand
                        onTapped: {
                            App.copyText(row.modelData.todoCommand)
                            copied = true
                        }
                    }
                }
                // An ssh host's model folders, as the Folders page has its extra model folders: a row that opens (KitDisclosureRow) on the
                // same list (PathsList.qml), each folder with the files the host said it holds, a remove button, and a field to add one by
                // typing its path on the host. They are the row's `models` setting. Kept open by the instance's name (`foldersOpen`).
                KitDisclosureRow {
                    id: hostFoldersRow
                    readonly property var folders: row.ssh ? row.modelData.hostFolders : []
                    objectName: "providerHostFoldersRow-" + row.index
                    visible: row.ssh
                    look: page.look
                    glyph: "folder"
                    label: qsTr("Model folders")
                    status: folders.length > 0 ? qsTr("%n folders", "", folders.length) : row.modelData.hostFoldersText !== "" ? qsTr("None") : qsTr("Not read yet")
                    statusName: "providerHostFoldersStatus-" + row.index
                    expanded: page.foldersOpen[row.modelData.name] === true
                    onExpandRequested: value => {
                        const next = Object.assign({}, page.foldersOpen)
                        next[row.modelData.name] = value
                        page.foldersOpen = next
                    }
                    PathsList {
                        host: page.host
                        key: "providerHostFolders-" + row.index
                        note: row.modelData.hostFoldersText !== "" ? row.modelData.hostFoldersText
                              : qsTr("On the host. Empty is the usual ones (ComfyUI/models, fugue-models); Test lists what it holds")
                        value: hostFoldersRow.folders.map(folder => folder.path)
                        details: hostFoldersRow.folders.map(folder => !folder.known ? qsTr("Not read yet")
                                                            : folder.files > 0 ? qsTr("%n model files", "", folder.files) : qsTr("No models found"))
                        choose: false
                        addHint: qsTr("Its path on the host; press Enter")
                        addPlaceholder: qsTr("/path/on/the/host")
                        addPath: text => { page.noteFocus(); return page.model.addHostFolder(row.index, text) }
                        removePath: index => { page.noteFocus(); return page.model.removeHostFolder(row.index, index) }
                    }
                }
                // The fetch cache of an ssh host or a RunPod pod, read-only: its room as the host's last answer said.
                KitRow {
                    look: page.look
                    visible: (row.ssh || row.runpod) && row.modelData.hostCacheText !== ""
                    label: qsTr("Fetch cache")
                    hintLines: 2
                    hint: row.modelData.hostCacheText
                }
                // A managed host whose helper is another engine build: one click installs the signed prebuilt helper of this Fugue's
                // build (a release, or helper-main), with pairing's rollback. The line is the step that runs, then how it ended.
                KitRow {
                    look: page.look
                    visible: row.hostUpdate !== null && (!!row.hostUpdate.offered || (row.hostUpdate.state ?? "") !== "")
                    label: qsTr("Helper")
                    hintLines: 3
                    hint: row.hostUpdate === null ? "" : (row.hostUpdate.state ?? "") !== "" ? (row.hostUpdate.text ?? "") : (row.hostUpdate.reason ?? "")
                    KitChip {
                        objectName: "providerUpdate-" + row.index
                        look: page.look
                        visible: row.hostUpdate !== null && !!row.hostUpdate.offered
                        text: qsTr("Update %1").arg(row.modelData.name)
                        dimmed: row.hostUpdate !== null && row.hostUpdate.state === "running"
                        tip: dimmed ? qsTr("The update is running") : qsTr("Installs this Fugue's helper build on the host; a helper that does not answer is put back")
                        onTapped: if (!dimmed) page.model.hostUpdates.update(row.modelData.name)
                    }
                }
                KitRow {
                    look: page.look
                    visible: !row.runpod && (row.advancedFields.length > 0 || row.cloud)
                    label: qsTr("Advanced")
                    target: advancedChip
                    KitChip {
                        id: advancedChip
                        objectName: "providerAdvanced-" + row.index
                        look: page.look
                        pill: true
                        glyph: row.advancedShown ? "chevron-up" : "chevron-down"
                        tip: row.advancedShown ? qsTr("Hide the advanced settings") : qsTr("Show the advanced settings")
                        current: row.advancedShown
                        function toggle() { tapped() }
                        onTapped: {
                            const next = Object.assign({}, page.advancedOpen)
                            next[row.modelData.name] = !row.advancedShown
                            page.advancedOpen = next
                        }
                    }
                }
                Repeater { model: row.cloud && !row.runpod && row.advancedShown ? 1 : 0; delegate: nameRow }
                Repeater { model: row.cloud && !row.runpod && row.advancedShown ? 1 : 0; delegate: addressRow }
                Repeater { model: row.advancedShown ? row.advancedFields : []; delegate: fieldRow }
                // The footer: the order the runs try the services in.
                KitSeparator { look: page.look }
                Item {
                    width: parent.width
                    height: 10 * page.u
                    Row {
                        anchors { left: parent.left; leftMargin: page.look.params.rowPadLeft * page.u; verticalCenter: parent.verticalCenter }
                        spacing: 2 * page.u
                        visible: page.model.providers.length > 1
                        KitChip {
                            objectName: "providerMoveUp-" + row.index
                            look: page.look
                            glyph: "arrow-up"
                            round: true
                            dimmed: row.modelData.machineFirst || page.searching || page.locked
                            tip: page.locked ? qsTr("Fix providers.json first") : page.searching ? qsTr("Clear the search to change the order")
                                 : row.modelData.machineFirst ? qsTr("Already first on %1").arg(row.modelData.machineTitle) : qsTr("Move up")
                            onTapped: if (!dimmed) page.edit(() => page.model.moveProvider(row.index, row.index - 1))
                        }
                        KitChip {
                            objectName: "providerMoveDown-" + row.index
                            look: page.look
                            glyph: "arrow-down"
                            round: true
                            dimmed: row.modelData.machineLast || page.searching || page.locked
                            tip: page.locked ? qsTr("Fix providers.json first") : page.searching ? qsTr("Clear the search to change the order")
                                 : row.modelData.machineLast ? qsTr("Already last on %1").arg(row.modelData.machineTitle) : qsTr("Move down")
                            onTapped: if (!dimmed) page.edit(() => page.model.moveProvider(row.index, row.index + 1))
                        }
                    }
                }
        }
    }

    // --- the list ------------------------------------------------------------------------------

    // One card per machine, its heading first (This computer, gx10-f5f4, RunPod, Cloud services), then its services. The engine orders the
    // list by machine as it loads it, so the cards come in the order a run tries them.
    ColumnLayout {
        id: machinesColumn
        objectName: "providerList"
        Layout.fillWidth: true
        Layout.topMargin: 3 * page.u
        spacing: 3 * page.u
        KitGroup {
            Layout.fillWidth: true
            look: page.look
            visible: page.model.providers.length === 0 || page.nothing || (page.searching && page.shownNames.length === 0)
            KitRow {
                objectName: "providerEmpty"
                look: page.look
                visible: page.model.providers.length === 0 && !page.nothing
                label: qsTr("No service yet")
                hint: qsTr("Add one below")
            }
            KitRow {
                objectName: "providerNoMatch"
                look: page.look
                visible: page.nothing || (page.searching && page.model.providers.length > 0 && page.shownNames.length === 0)
                label: page.nothing ? qsTr("Nothing matches \"%1\"").arg(page.query) : qsTr("None of your services match")
                KitChip {
                    objectName: "providerClearSearch"
                    look: page.look
                    visible: page.nothing
                    text: qsTr("Clear search")
                    onTapped: { search.text = ""; search.focusField() }
                }
            }
        }
        Repeater {
            id: machines
            model: page.machineGroups
            delegate: KitGroup {
                id: card
                required property var modelData
                required property int index
                property alias serviceRepeater: serviceRows
                readonly property bool runpod: modelData.kind === "runpod" // its heading's tray is the account every RunPod entry shares
                Layout.fillWidth: true
                look: page.look
                visible: !page.searching || card.modelData.members.some(m => page.shownNames.includes(m.name))
                Item { // the heading: the machine's name and what is true of all its services
                    id: heading
                    objectName: "providerMachine-" + card.index
                    width: parent.width
                    height: 9 * page.u
                    activeFocusOnTab: false // Tab walks the rows; a heading is reached with Up and Down from its first row, or by a click
                    Accessible.role: Accessible.Heading
                    Accessible.name: card.modelData.title
                    Accessible.description: qsTr("Alt+Up or Alt+Down moves %1 and its services").arg(card.modelData.title)
                    Component.onCompleted: if (page.keepMachine === card.modelData.id) {
                        page.keepMachine = ""
                        Qt.callLater(() => heading.forceActiveFocus(Qt.OtherFocusReason))
                    }
                    Keys.onPressed: event => {
                        if ((event.modifiers & Qt.AltModifier) && (event.key === Qt.Key_Up || event.key === Qt.Key_Down)) {
                            page.moveMachine(card, event.key === Qt.Key_Up ? -1 : 1)
                            event.accepted = true
                        } else if (card.runpod && !(event.modifiers & ~Qt.KeypadModifier) && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space)) {
                            page.accountOpen = !page.accountOpen
                            event.accepted = true
                        }
                    }
                    TapHandler { // focus only, for Alt+Up/Down: the RunPod tray opens from its chip, or Enter or Space on the heading
                        gesturePolicy: TapHandler.WithinBounds
                        onTapped: heading.forceActiveFocus(Qt.MouseFocusReason)
                    }
                    Rectangle { // the focus ring, as a row's
                        anchors { fill: parent; margins: page.u }
                        radius: Math.min(page.look.params.cornerWell * page.u, height / 2)
                        color: "transparent"
                        border.width: heading.activeFocus && FocusInput.keyboard ? 2 : 0
                        border.color: page.look.accent
                    }
                    RowLayout {
                        anchors {
                            fill: parent
                            leftMargin: page.look.params.rowPadLeft * page.u
                            rightMargin: page.look.params.rowPadRight * page.u
                        }
                        spacing: page.look.params.rowGap * page.u
                        Glyph {
                            look: page.look
                            name: card.modelData.kind === "cloud" || card.modelData.kind === "runpod" ? "cloud" : card.modelData.kind === "machine" ? "monitor" : "server"
                            color: page.look.label
                            Layout.alignment: Qt.AlignVCenter
                        }
                        Text {
                            text: card.modelData.title
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            color: page.look.text
                            font.pixelSize: Math.round(page.look.textSize * 7 / 6)
                            font.bold: true
                            Layout.alignment: Qt.AlignVCenter
                        }
                        Text {
                            Layout.fillWidth: true
                            Layout.alignment: Qt.AlignVCenter
                            text: card.modelData.meta !== "" ? "· " + card.modelData.meta : ""
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            color: page.look.label
                            font.pixelSize: page.look.labelSize
                        }
                        KitBadge { // what the pods that run cost together; nothing when none runs
                            objectName: "runpodGroupBadge"
                            look: page.look
                            visible: card.runpod && text !== ""
                            text: card.runpod ? (page.runpodGroup.badge ?? "") : ""
                            Layout.alignment: Qt.AlignVCenter
                        }
                        KitChip { // opens the account: the one key, the volumes, Add another pod
                            objectName: "runpodAccountToggle"
                            look: page.look
                            visible: card.runpod
                            pill: true
                            glyph: page.accountOpen ? "chevron-up" : "chevron-down"
                            tip: page.accountOpen ? qsTr("Hide the RunPod account") : qsTr("Show the RunPod account: its key and network volumes")
                            current: page.accountOpen
                            Accessible.name: page.accountOpen ? qsTr("Hide the RunPod account") : qsTr("Show the RunPod account")
                            Accessible.checkable: true
                            Accessible.checked: page.accountOpen
                            Layout.alignment: Qt.AlignVCenter
                            onTapped: page.accountOpen = !page.accountOpen
                        }
                        Row { // the whole machine moves, with its services: the order of the cards is the order a run tries them
                            spacing: page.u
                            visible: page.machineGroups.length > 1 && !page.searching
                            Layout.alignment: Qt.AlignVCenter
                            KitChip {
                                objectName: "providerMachineUp-" + card.index
                                look: page.look
                                glyph: "arrow-up"
                                round: true
                                dimmed: card.index === 0 || page.locked
                                tip: page.locked ? qsTr("Fix providers.json first") : card.index === 0 ? qsTr("Already first") : qsTr("Move %1 up").arg(card.modelData.title)
                                Accessible.name: qsTr("Move %1 up").arg(card.modelData.title)
                                onTapped: if (!dimmed) page.moveMachine(card, -1)
                            }
                            KitChip {
                                objectName: "providerMachineDown-" + card.index
                                look: page.look
                                glyph: "arrow-down"
                                round: true
                                dimmed: card.index >= page.machineGroups.length - 1 || page.locked
                                tip: page.locked ? qsTr("Fix providers.json first") : card.index >= page.machineGroups.length - 1 ? qsTr("Already last") : qsTr("Move %1 down").arg(card.modelData.title)
                                Accessible.name: qsTr("Move %1 down").arg(card.modelData.title)
                                onTapped: if (!dimmed) page.moveMachine(card, 1)
                            }
                        }
                    }
                }
                // The RunPod heading's tray: the account every RunPod entry shares (spec 8.12). The one key (a new one is checked against the
                // pods that run first, and Clear waits for them to stop), the network volumes the entries name, and Add another pod.
                Loader { // built for the RunPod card only, shown while it is open
                    active: card.runpod
                    visible: card.runpod && page.accountOpen
                    width: parent.width
                    sourceComponent: Column {
                        id: account
                        objectName: "runpodAccount"
                        readonly property var first: card.modelData.members[0]
                        readonly property bool held: page.runpodGroup.held === true
                        readonly property string keyUrl: WebLink.address(first.keyUrl ?? "")
                        // The network volumes the entries name: read again when the entries change, not each second, so their rows stay.
                        readonly property var volumes: { void page.model.providers; return page.model.runpod.volumes() }
                        property bool reveal: false
                        Connections { // replaceKey's answer: empty when the key was saved, else why the old one stays
                            target: page.model.runpod
                            function onKeyReplaced(problem) { page.host.apply(problem) }
                        }
                        KitRow {
                            look: page.look
                            label: qsTr("Your RunPod account")
                            hint: qsTr("Shared by every RunPod entry below. Each entry is its own pod, with its own GPU, data center, budget and idle stop, started, stopped and billed on its own.")
                            hintLines: 3
                        }
                        KitRow {
                            look: page.look
                            label: qsTr("Key")
                            hintLines: 2
                            hint: page.model.runpod.keyChecking ? qsTr("Checking the new key against the pods that run…")
                                  : account.held ? qsTr("One key for every RunPod entry. A new one is checked against the pods that run first")
                                  : account.first.keySet ? qsTr("One key for every RunPod entry. Type a new one to replace it")
                                  : qsTr("One key for every RunPod entry. Needed before any of them can start")
                            SettingsParts.Field {
                                objectName: "runpodAccountKey"
                                enabled: !page.model.runpod.keyChecking && !page.locked
                                secret: true
                                reveal: account.reveal
                                label: qsTr("RunPod key")
                                placeholder: account.first.keySet ? "••••••••••••" : qsTr("Paste your RunPod key")
                                onCommitted: text => {
                                    account.reveal = false
                                    if (text === "")
                                        return
                                    if (account.held) // a pod is ended with this key: RunPod is asked first whether it sees every pod
                                        page.model.runpod.replaceKey(text)
                                    else
                                        page.edit(() => page.model.setProviderField(account.first.row, "key", text))
                                }
                                adornment: SettingsParts.KeyEye {
                                    objectName: "runpodAccountKeyShow"
                                    shown: account.reveal
                                    onToggled: account.reveal = !account.reveal
                                }
                            }
                            KitChip {
                                objectName: "runpodAccountKeyClear"
                                look: page.look
                                visible: account.first.keySet
                                text: qsTr("Clear key")
                                dimmed: account.held || page.locked
                                tip: account.held ? qsTr("Stop every pod first: a pod is ended with this key") : page.locked ? qsTr("Fix providers.json first") : ""
                                onTapped: if (!dimmed) page.edit(() => page.model.setProviderField(account.first.row, "key", ""))
                            }
                            KitChip {
                                objectName: "runpodAccountKeyGet"
                                look: page.look
                                visible: !account.first.keySet && account.keyUrl !== ""
                                text: qsTr("Get a key")
                                tip: account.keyUrl
                                onTapped: WebLink.open(account.keyUrl)
                            }
                        }
                        Repeater { // the network volumes the entries name: kept at RunPod with no pod, billed by the month
                            model: account.volumes
                            delegate: KitRow {
                                id: volumeRow
                                required property var modelData
                                required property int index
                                objectName: "runpodAccountVolume-" + index
                                look: page.look
                                label: qsTr("Network volume %1").arg(modelData.id)
                                hintLines: 2
                                hint: qsTr("%1 · used by %2 · kept at RunPod with no pod and billed by the month: delete it in the RunPod console")
                                          .arg(modelData.dataCenter !== "" ? modelData.dataCenter : qsTr("no data center"))
                                          .arg(modelData.usedBy.join(", "))
                            }
                        }
                        KitRow {
                            look: page.look
                            label: qsTr("Another pod")
                            hint: qsTr("One entry per kind of pod you want (a GPU, a data center); the top one is tried first")
                            hintLines: 2
                            KitChip {
                                objectName: "runpodAccountAdd"
                                look: page.look
                                text: qsTr("Add another pod…")
                                enabled: !page.locked
                                tip: page.locked ? qsTr("Fix providers.json first") : qsTr("Adds a RunPod entry; adding starts nothing")
                                onTapped: page.addPreset("runpod")
                            }
                        }
                        KitSeparator { look: page.look }
                    }
                }
                Repeater {
                    id: serviceRows
                    model: card.modelData.members
                    delegate: serviceRow
                    onItemAdded: (index, item) => {
                        if (page.keep && (item as KitDisclosureRow).rowKey === page.keep.name)
                            Qt.callLater(page.restoreFocus)
                    }
                }
            }
        }
    }

    // --- adding --------------------------------------------------------------------------------

    KitGroup {
        Layout.fillWidth: true
        Layout.topMargin: 5 * page.u
        look: page.look
        visible: !page.nothing
        KitDisclosureRow {
            id: catalogue
            objectName: "providerCatalogue"
            look: page.look
            label: qsTr("Add a computer or service")
            glyph: "plus"
            status: page.searching ? qsTr("%n matches", "", page.shownPresets.length) : qsTr("%n services", "", page.presets.length)
            tray: false
            expanded: page.catalogueOpen || page.model.providers.length === 0
            onExpandRequested: value => page.catalogueOpen = value
            onStepRequested: delta => {
                if (delta < 0 && page.shownNames.length > 0)
                    page.focusName(page.shownNames[page.shownNames.length - 1])
            }

            Item { // the body: dim headings, a row per service
                id: catalogueBody
                width: parent.width
                height: catalogueColumn.height
                Column {
                    id: catalogueColumn
                    width: parent.width
                    Repeater {
                        // The goals in the table's order: another computer, a rented GPU, a cloud service, then the folded "more".
                        model: page.presets.map(p => p.group).filter((g, at, all) => all.indexOf(g) === at)
                        delegate: Column {
                            id: part
                            required property string modelData
                            readonly property var items: page.shownPresets.filter(p => p.group === modelData)
                            readonly property bool foldable: modelData === "more"
                            readonly property bool open: !foldable || page.moreWaysOpen || page.searching
                            width: parent.width
                            visible: items.length > 0
                            Text {
                                visible: !part.foldable
                                x: page.look.params.rowPadLeft * page.u
                                topPadding: 3 * page.u
                                bottomPadding: 1.5 * page.u
                                text: part.items.length > 0 ? part.items[0].groupTitle : ""
                                textFormat: Text.PlainText
                                color: page.look.label
                                font.pixelSize: page.look.labelSize
                            }
                            KitRow { // "More ways to connect": a row of its own with a Show/Hide chip, so it folds by mouse and by Tab
                                visible: part.foldable
                                look: page.look
                                label: part.items.length > 0 ? part.items[0].groupTitle : ""
                                hint: qsTr("Fugue's helper or omarchy-local-ai by address, or a model server on this computer")
                                target: page.searching ? null : moreChip
                                KitChip {
                                    id: moreChip
                                    objectName: "providerPresetMore"
                                    look: page.look
                                    visible: !page.searching
                                    text: page.moreWaysOpen ? qsTr("Hide") : qsTr("Show")
                                    function toggle() { tapped() }
                                    onTapped: page.moreWaysOpen = !page.moreWaysOpen
                                }
                            }
                            Repeater {
                                model: part.open ? part.items : []
                                delegate: KitRow {
                                    id: preset
                                    required property var modelData
                                    readonly property bool added: page.presetAdded(modelData)
                                    // RunPod: each Add is one more entry, so the row counts them instead of saying Added.
                                    readonly property int entries: modelData.type === "runpod" ? page.model.providers.filter(x => x.type === "runpod").length : 0
                                    objectName: "providerPreset-" + modelData.id
                                    look: page.look
                                    label: modelData.name
                                    hint: modelData.description
                                    hintLines: 2
                                    target: modelData.addressFirst ? null : added ? showChip : addChip
                                    KitBadge {
                                        look: page.look
                                        visible: preset.modelData.freeTier && preset.width >= 90 * page.u
                                        text: qsTr("Free tier")
                                    }
                                    KitBadge {
                                        objectName: "providerPresetAdded-" + preset.modelData.id
                                        look: page.look
                                        visible: (preset.added || preset.entries > 0) && preset.width >= 90 * page.u
                                        text: preset.entries > 0 ? qsTr("You have %n", "", preset.entries) : qsTr("Added")
                                    }
                                    // A helper by address: the address is typed here, since a helper with none is this computer's own.
                                    SettingsParts.Field {
                                        id: presetAddress
                                        objectName: "providerPresetAddress-" + preset.modelData.id
                                        visible: preset.modelData.addressFirst
                                        Layout.fillWidth: false
                                        implicitWidth: 40 * page.u
                                        label: qsTr("Address")
                                        placeholder: qsTr("http://host:port")
                                        property string typed // kept across a commit (focus leaving the field), which resets the text to `value`
                                        value: typed
                                        onCommitted: text => typed = text.trim()
                                        Connections {
                                            target: presetAddress.input
                                            function onAccepted() { addChip.tapped() } // Enter adds
                                        }
                                    }
                                    // An ssh host: the computer, typed or picked from the Tailscale network (read when the list opens).
                                    KitComboBox {
                                        id: computer
                                        objectName: "providerPresetComputer-" + preset.modelData.id
                                        readonly property var read: page.tailnet
                                        look: page.look
                                        visible: preset.modelData.type === "ssh"
                                        Layout.fillWidth: false
                                        implicitWidth: 40 * page.u
                                        label: qsTr("Computer")
                                        placeholder: qsTr("gx10 or user@host")
                                        offered: page.model.tailnetOffered
                                        rows: (read.rows ?? []).map(r => ({text: r.name, detail: r.line, dot: r.online ? "on" : "off", dim: !r.online || !r.choosable,
                                                                           enabled: r.choosable || r.added !== "", mark: r.added !== "" ? qsTr("Added: show it") : "", added: r.added,
                                                                           name: qsTr("%1, %2").arg(r.name).arg(r.line.replace(/ · /g, ", "))}))
                                        message: read.state === "loggedOut" ? qsTr("Tailscale is logged out on this computer: type a name, or log in to Tailscale to pick from your network.")
                                               : read.state === "failed" || read.state === "notInstalled" ? qsTr("Couldn't read your Tailscale network: type a name.")
                                               : read.state === "running" && rows.length === 0 ? qsTr("No other computers on your Tailscale network: type a name.") : ""
                                        detail: read.state === "failed" ? (read.detail ?? "") : ""
                                        retry: read.state === "loggedOut" ? qsTr("Try again") : ""
                                        note: (read.devices ?? 0) > 0 ? qsTr("%n phones and tablets are not listed", "", read.devices) : ""
                                        footer: qsTr("Not listed? Type its name. The list is read on this computer from tailscale status and never sent anywhere.")
                                        onOpening: page.tailnet = page.model.readTailnet()
                                        onRetried: page.tailnet = page.model.readTailnet()
                                        onChosen: row => {
                                            text = "" // what is added (or shown) is the field's last use: the next Add starts empty
                                            if (row.added !== "") { // already there: Add closes on that machine's group
                                                page.catalogueOpen = false
                                                page.show(row.added, "header")
                                            } else {
                                                page.addComputer(row.text)
                                            }
                                        }
                                        onAccepted: {
                                            const typed = text.trim()
                                            text = ""
                                            if (typed !== "")
                                                page.addComputer(typed)
                                        }
                                    }
                                    KitChip {
                                        id: showChip
                                        objectName: "providerPresetShow-" + preset.modelData.id
                                        look: page.look
                                        visible: preset.added
                                        text: qsTr("Show")
                                        function toggle() { tapped() }
                                        onTapped: page.show(page.model.providers.find(x => x.preset === preset.modelData.id).name, "providerKey-#")
                                    }
                                    KitChip {
                                        id: addChip
                                        objectName: "providerPresetAdd-" + preset.modelData.id
                                        look: page.look
                                        visible: !preset.added
                                        enabled: !page.locked
                                        text: qsTr("Add")
                                        tip: page.locked ? qsTr("Fix providers.json first") : ""
                                        function toggle() { tapped() }
                                        onTapped: {
                                            if (computer.visible && computer.text.trim() !== "")
                                                return computer.accepted()
                                            if (!preset.modelData.addressFirst)
                                                return page.addPreset(preset.modelData.id)
                                            const address = presetAddress.input.text.trim() || presetAddress.typed
                                            if (address === "") // nothing typed yet: the address is what is missing
                                                presetAddress.input.forceActiveFocus(Qt.TabFocusReason)
                                            else
                                                page.addPreset(preset.modelData.id, address)
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // RunPod's GPU picker: one for the page, opened by a RunPod row's Change…; OK writes the choice in one change.
    GpuPickerDialog {
        id: gpuPicker
        runpod: page.model.runpod
        onAccepted: (name, gpus) => {
            const at = page.model.providers.findIndex(p => p.name === name)
            if (at >= 0)
                page.edit(() => page.model.setProviderField(at, "gpus", gpus))
        }
    }

    // RunPod's data center picker: one for the page, opened by the data center row's Change…; OK writes the id in one change.
    DataCenterPickerDialog {
        id: dcPicker
        runpod: page.model.runpod
        onAccepted: (name, dataCenter) => {
            const at = page.model.providers.findIndex(p => p.name === name)
            if (at >= 0)
                page.edit(() => page.model.setProviderField(at, "datacenter", dataCenter))
        }
    }

    // The RunPod pod's log: one for the page, opened by a RunPod row's Log chip.
    PodLogDialog {
        id: podLog
        runpod: page.model.runpod
    }

    Question {
        id: removeAsk
        objectName: "providerRemoveAsk"
        readonly property var instance: page.removeRow >= 0 ? page.model.providers[page.removeRow] : null
        readonly property var choices: instance ? instance.lifecycle.trashChoices : []
        onOpened: keepButton.forceActiveFocus()
        ColumnLayout {
            anchors.fill: parent
            spacing: 3 * page.u
            Label {
                objectName: "providerRemoveText"
                textFormat: Text.PlainText
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: removeAsk.instance ? removeAsk.instance.lifecycle.question : ""
            }
            KitDialogButtons {
                ThemedButton {
                    id: keepButton
                    objectName: "providerRemoveKeep"
                    dialogRole: "cancel"
                    text: qsTr("Keep it")
                    highlighted: true
                    onClicked: removeAsk.close()
                }
                ThemedButton {
                    objectName: "providerRemoveGo"
                    dialogRole: "destructive"
                    text: removeAsk.choices.length > 0 ? removeAsk.choices[0].label : ""
                    danger: true
                    onClicked: {
                        removeAsk.close()
                        page.removeNow(page.removeRow, page.nextAfter(removeAsk.instance.name))
                    }
                }
                // A helper on a host Fugue reaches: uninstall it from there, then the entry goes as above (the uninstalled signal). The tray
                // opens on the Helper line, which says each step and how it ended.
                ThemedButton {
                    objectName: "providerRemoveUninstall"
                    visible: removeAsk.choices.length > 1
                    dialogRole: "destructive"
                    text: visible ? removeAsk.choices[1].label : ""
                    danger: true
                    onClicked: {
                        const name = removeAsk.instance.name
                        removeAsk.close()
                        page.expandedName = name
                        page.edit(() => page.model.uninstallHelper(page.removeRow))
                    }
                }
            }
        }
    }
}
