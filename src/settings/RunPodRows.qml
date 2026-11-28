pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit"

// The RunPod rows of a provider's tray (spec 8.12; docs/ui-ergonomics.md 2026-11-28), under the card's Key: one setup read top to
// bottom that ends in its action. The GPUs (the catalog loads by itself once there is a key, and a first GPU is chosen, so key and
// Start is the whole setup), a network volume folded away, the budget and the idle stop with their defaults shown as values, the
// rare settings under Advanced, and last Start with one line of what it starts. Start asks first, right there, with every GPU and its
// price, because it spends money; while a pod starts or runs the same place shows it, with what it costs, and Stop. Tab follows the
// rows top to bottom; Escape takes the question back.
Column {
    id: rows
    required property var provider    // the card's entry of SettingsModel.providers
    required property RunPodModel runpod
    required property CanvasLook look
    property bool locked: false
    property bool storageOpen: false   // the page keeps both by the instance's name: the rows are made again on every change
    property bool advancedOpen: false
    property int volumeGb: 100
    property bool confirmVolume: false
    readonly property string volumeMonthly: "$" + (volumeGb * 0.07).toFixed(2)
    signal edited(string field, string value)
    signal storageToggled()
    signal advancedToggled()

    readonly property string podName: provider.name
    readonly property var podStatus: readStatus()
    readonly property bool up: podStatus.up === true
    readonly property bool busy: podStatus.busy === true
    readonly property bool held: provider.podHeld === true // a pod is recorded: the name waits until it is stopped
    readonly property bool confirming: runpod.questionFor === podName && !up
    readonly property var chosen: chosenGpus()
    readonly property bool needsKey: !provider.keySet
    readonly property bool needsGpu: chosen.length === 0
    readonly property string summary: { void rows.provider; void rows.runpod.gpus; return rows.runpod.startSummary(rows.podName) }
    // What Start still needs, said where Start is; empty when it can start.
    readonly property string missing: locked ? qsTr("Fix providers.json first")
                                      : needsKey ? qsTr("Paste your RunPod key above first")
                                      : runpod.gpusState === "loading" && needsGpu ? qsTr("Asking RunPod for its GPUs and prices…")
                                      : needsGpu ? qsTr("Choose a GPU above first")
                                      : busy ? qsTr("Busy with the last start or stop…") : ""
    readonly property real u: look.unit
    width: parent ? parent.width : implicitWidth

    function readStatus() {
        const second = runpod.tick // the tick makes it read again each second
        return second >= 0 ? runpod.status(podName) : ({})
    }
    function field(name) { return provider.fields.find(f => f.name === name) ?? ({label: name, hint: "", value: "", defaultValue: ""}) }
    function fieldValue(name) { return field(name).value ?? "" }
    // What the setting is: its value, else the default it stands for.
    function shown(name) {
        const f = field(name)
        return (f.value ?? "") !== "" ? f.value : (f.defaultValue ?? "")
    }
    function chosenGpus() { return fieldValue("gpus").split(",").map(s => s.trim()).filter(s => s !== "") }
    function toggleGpu(id) {
        const next = chosen.includes(id) ? chosen.filter(g => g !== id) : chosen.concat([id])
        edited("gpus", next.join(","))
    }
    function askToStart() {
        if (!startChip.dimmed)
            runpod.prepareStart(podName)
    }
    function cancelStart() {
        runpod.cancelStart()
        Qt.callLater(() => startChip.forceActiveFocus(Qt.TabFocusReason))
    }
    // The question opens with the focus on Cancel: Enter twice never spends money (docs/ui-ergonomics.md 2026-11-28).
    onConfirmingChanged: if (confirming) Qt.callLater(() => confirmCancel.forceActiveFocus(Qt.TabFocusReason))
    // The GPUs load by themselves as soon as there is a key (and again for another key or cloud); the rows are made again on each change.
    Component.onCompleted: if (!needsKey) runpod.ensureGpus(podName)

    // --- the GPUs -----------------------------------------------------------------------------

    KitRow {
        objectName: "runpodGpus"
        look: rows.look
        label: qsTr("GPU")
        hint: rows.needsKey ? qsTr("Shown with their prices once the key is in")
              : rows.runpod.gpusState === "loading" ? qsTr("Asking RunPod for its GPUs and prices…")
              : rows.runpod.gpusState === "failed" ? rows.runpod.message
              : rows.up ? qsTr("A change is for the next start")
              : rows.chosen.length > 1 ? qsTr("Tried in this order until one is free; tap one to add it or take it out")
              : qsTr("Tap others to have them tried, in that order, when this one is taken")
        hintLines: 2
        KitChip {
            objectName: "runpodGpusLoad"
            look: rows.look
            round: true
            glyph: "refresh-cw"
            dimmed: rows.needsKey || rows.runpod.gpusState === "loading"
            tip: rows.needsKey ? qsTr("Paste your RunPod key first") : qsTr("Ask RunPod again for its GPUs and prices")
            onTapped: if (!dimmed) rows.runpod.loadGpus(rows.podName)
        }
    }
    Item {
        visible: rows.runpod.gpus.length > 0
        width: parent.width
        height: visible ? flow.height + 3 * rows.u : 0
        Flow {
            id: flow
            x: rows.look.params.rowPadLeft * rows.u
            y: 0.5 * rows.u
            width: parent.width - (rows.look.params.rowPadLeft + rows.look.params.rowPadRight) * rows.u
            spacing: 1.5 * rows.u
            Repeater {
                model: rows.runpod.gpus
                delegate: KitChip {
                    required property var modelData
                    required property int index
                    readonly property int place: rows.chosen.indexOf(modelData.id)
                    objectName: "runpodGpu-" + index
                    look: rows.look
                    dimmed: rows.confirming // the question names this list: it stays as it was shown
                    success: place >= 0
                    mark: place >= 0 ? String(place + 1) : ""
                    text: qsTr("%1 · %2 GB · %3").arg(modelData.name).arg(modelData.memoryGb).arg(modelData.priceText)
                    tip: rows.confirming ? qsTr("Answer the question below first")
                         : modelData.availability !== "" ? qsTr("Availability: %1").arg(modelData.availability.toLowerCase()) : modelData.id
                    Accessible.checkable: true
                    Accessible.checked: place >= 0
                    Accessible.name: place >= 0 ? qsTr("%1, choice %2").arg(text).arg(place + 1) : text
                    onTapped: if (!dimmed) rows.toggleGpu(modelData.id)
                }
            }
        }
    }

    // --- storage, folded ------------------------------------------------------------------------

    KitRow {
        look: rows.look
        label: qsTr("Keep models between pods (optional)")
        hint: rows.fieldValue("volume_id") !== ""
              ? qsTr("Network volume %1 in %2").arg(rows.fieldValue("volume_id")).arg(rows.fieldValue("datacenter") || qsTr("no data center"))
              : qsTr("A network volume, about $0.07 per GB each month. Without one, each pod downloads its models again.")
        hintLines: 2
        target: storageChip
        KitChip {
            id: storageChip
            objectName: "runpodStorage"
            look: rows.look
            pill: true
            glyph: rows.storageOpen ? "chevron-up" : "chevron-down"
            tip: rows.storageOpen ? qsTr("Hide the network volume") : qsTr("Show the network volume")
            current: rows.storageOpen
            Accessible.name: qsTr("Keep models between pods")
            Accessible.checkable: true
            Accessible.checked: rows.storageOpen
            function toggle() { tapped() }
            onTapped: rows.storageToggled()
        }
    }
    KitRow {
        visible: rows.storageOpen
        look: rows.look
        label: rows.field("volume_id").label
        hint: rows.field("volume_id").hint
        SettingsParts.Field {
            objectName: "runpodVolumeId"
            label: rows.field("volume_id").label
            value: rows.fieldValue("volume_id")
            placeholder: qsTr("None")
            onCommitted: text => rows.edited("volume_id", text)
        }
    }
    KitRow {
        visible: rows.storageOpen
        look: rows.look
        label: rows.field("datacenter").label
        hint: rows.field("datacenter").hint
        hintLines: 2
        SettingsParts.Field {
            objectName: "runpodDataCenter"
            label: rows.field("datacenter").label
            value: rows.fieldValue("datacenter")
            placeholder: "EU-RO-1" // an id, not words
            onCommitted: text => rows.edited("datacenter", text)
        }
    }
    KitRow {
        visible: rows.storageOpen
        look: rows.look
        label: qsTr("Make a volume")
        hint: qsTr("At RunPod, in the data center above: %1 GB is about %2 each month, whether or not a pod runs.").arg(rows.volumeGb).arg(rows.volumeMonthly)
        hintLines: 2
        SettingsParts.Field {
            objectName: "runpodVolumeSize"
            width: 14 * rows.u
            label: qsTr("Volume size in GB")
            value: String(rows.volumeGb)
            onCommitted: text => rows.volumeGb = parseInt(text) > 0 ? parseInt(text) : rows.volumeGb
        }
        KitChip {
            objectName: "runpodVolumeCreate"
            look: rows.look
            text: rows.confirmVolume ? qsTr("Yes, create for %1 a month").arg(rows.volumeMonthly) : qsTr("Create")
            dimmed: rows.needsKey || rows.fieldValue("datacenter") === "" || rows.fieldValue("volume_id") !== "" || rows.runpod.volumeBusy
            tip: rows.needsKey ? qsTr("Paste your RunPod key first") : rows.fieldValue("datacenter") === "" ? qsTr("Fill in the data center first")
                 : rows.fieldValue("volume_id") !== "" ? qsTr("A volume is set already") : qsTr("Make the volume at RunPod")
            onTapped: {
                if (dimmed)
                    return
                if (!rows.confirmVolume) {
                    rows.confirmVolume = true // the first tap names the price; the second makes the volume
                    return
                }
                rows.confirmVolume = false
                rows.runpod.createVolume(rows.podName, rows.volumeGb, rows.fieldValue("datacenter"))
            }
        }
    }

    // --- limits, with their defaults as values ----------------------------------------------------

    KitRow {
        look: rows.look
        label: rows.field("budget_usd").label
        hint: rows.field("budget_usd").hint
        hintLines: 2
        SettingsParts.Field {
            objectName: "runpodBudget"
            width: 14 * rows.u
            label: rows.field("budget_usd").label
            value: rows.shown("budget_usd")
            onCommitted: text => rows.edited("budget_usd", text)
        }
    }
    KitRow {
        look: rows.look
        label: rows.field("idle_minutes").label
        hint: rows.field("idle_minutes").hint
        hintLines: 2
        SettingsParts.Field {
            objectName: "runpodIdle"
            width: 14 * rows.u
            label: rows.field("idle_minutes").label
            value: rows.shown("idle_minutes")
            onCommitted: text => rows.edited("idle_minutes", text)
        }
    }

    // --- advanced, folded -------------------------------------------------------------------------

    KitRow {
        look: rows.look
        label: qsTr("Advanced")
        hint: rows.advancedOpen ? "" : qsTr("Cloud, image, disk and name")
        target: advancedChip
        KitChip {
            id: advancedChip
            objectName: "runpodAdvanced"
            look: rows.look
            pill: true
            glyph: rows.advancedOpen ? "chevron-up" : "chevron-down"
            tip: rows.advancedOpen ? qsTr("Hide the advanced settings") : qsTr("Show the advanced settings")
            current: rows.advancedOpen
            Accessible.name: qsTr("Advanced")
            Accessible.checkable: true
            Accessible.checked: rows.advancedOpen
            function toggle() { tapped() }
            onTapped: rows.advancedToggled()
        }
    }
    KitRow {
        visible: rows.advancedOpen
        look: rows.look
        label: rows.field("cloud").label
        hint: rows.field("cloud").hint
        hintLines: 2
        KitSegmented {
            objectName: "runpodCloud"
            look: rows.look
            text: rows.field("cloud").label
            options: [qsTr("Secure"), qsTr("Community")]
            optionNames: ["runpodCloudSecure", "runpodCloudCommunity"]
            currentIndex: rows.shown("cloud") === "COMMUNITY" ? 1 : 0
            onMoved: index => rows.edited("cloud", index === 1 ? "COMMUNITY" : "SECURE")
        }
    }
    KitRow {
        visible: rows.advancedOpen
        look: rows.look
        label: rows.field("image").label
        hint: rows.field("image").hint
        SettingsParts.Field {
            objectName: "runpodImage"
            label: rows.field("image").label
            value: rows.shown("image")
            onCommitted: text => rows.edited("image", text)
        }
    }
    KitRow {
        visible: rows.advancedOpen
        look: rows.look
        label: rows.field("container_disk_gb").label
        hint: rows.field("container_disk_gb").hint
        SettingsParts.Field {
            objectName: "runpodDisk"
            width: 14 * rows.u
            label: rows.field("container_disk_gb").label
            value: rows.shown("container_disk_gb")
            onCommitted: text => rows.edited("container_disk_gb", text)
        }
    }
    KitRow {
        visible: rows.advancedOpen
        look: rows.look
        label: qsTr("Name")
        hint: rows.held ? qsTr("Stop the pod to rename it") : qsTr("What runs and the CLI call this service")
        SettingsParts.Field {
            objectName: "runpodName"
            enabled: !rows.held
            label: qsTr("Name")
            value: rows.podName
            onCommitted: text => rows.edited("name", text)
        }
    }

    // --- the action: Start, its question, then the pod as it runs ----------------------------------

    KitRow {
        objectName: "runpodProblem"
        look: rows.look
        visible: (rows.podStatus.problem ?? "") !== ""
        label: qsTr("RunPod state file")
        hint: rows.podStatus.problem ?? ""
        hintLines: 3
    }
    KitRow {
        objectName: "runpodCleanup"
        look: rows.look
        visible: rows.podStatus.cleanup === true && !rows.up
        label: qsTr("An earlier start was not finished")
        hint: qsTr("A pod it made may still be billing. Cleaning up ends every pod of that start.")
        hintLines: 2
        KitChip {
            objectName: "runpodCleanupButton"
            look: rows.look
            text: qsTr("Clean up")
            onTapped: rows.runpod.cleanUp(rows.podName)
        }
    }
    KitRow {
        objectName: "runpodMessage"
        look: rows.look
        visible: rows.runpod.message !== "" && !rows.up && !rows.busy && rows.runpod.gpusState !== "failed"
        label: qsTr("RunPod said")
        hint: rows.runpod.message
        hintLines: 3
    }
    KitRow {
        objectName: "runpodStartRow"
        look: rows.look
        visible: !rows.up && !rows.confirming
        label: qsTr("Start the pod")
        hint: (rows.missing !== "" ? rows.missing : rows.summary) + (rows.podStatus.ended === true ? "\n" + rows.podStatus.line : "")
        hintLines: 3
        KitChip {
            id: startChip
            objectName: "runpodStart"
            look: rows.look
            primary: true
            glyph: "play"
            text: qsTr("Start")
            dimmed: rows.missing !== ""
            tip: rows.missing !== "" ? rows.missing : qsTr("Asks first, with the price")
            onTapped: rows.askToStart()
        }
    }
    KitRow {
        objectName: "runpodConfirm"
        look: rows.look
        visible: rows.confirming
        label: qsTr("Start the pod?")
        hint: rows.runpod.startState === "loading" ? qsTr("Asking RunPod for the prices…") : rows.runpod.startQuestion
        hintLines: 12
        Keys.onEscapePressed: event => {
            event.accepted = true
            rows.cancelStart()
        }
        KitChip {
            id: confirmCancel
            objectName: "runpodConfirmCancel"
            look: rows.look
            bordered: true
            text: qsTr("Cancel")
            onTapped: rows.cancelStart()
        }
        KitChip {
            objectName: "runpodConfirmStart"
            look: rows.look
            primary: true
            text: qsTr("Start")
            dimmed: rows.runpod.startState !== "ready"
            tip: rows.runpod.startState === "failed" ? qsTr("This start is refused; change the settings above") : ""
            onTapped: if (!dimmed) rows.runpod.start(rows.podName)
        }
    }
    KitRow {
        objectName: "runpodStatus"
        look: rows.look
        visible: rows.up || (rows.busy && !rows.confirming)
        label: rows.podStatus.state === "ready" ? qsTr("Pod running") : qsTr("Starting the pod")
        hint: rows.up ? (rows.podStatus.line ?? "") : rows.runpod.message
        hintLines: 3
        KitChip {
            objectName: "runpodStop"
            look: rows.look
            visible: rows.up
            bordered: true
            text: qsTr("Stop")
            tip: qsTr("End the pod and its billing; a network volume is kept")
            onTapped: rows.runpod.stop(rows.podName)
        }
    }
    Item {
        visible: rows.up || (rows.busy && !rows.confirming)
        width: parent.width
        height: visible ? 4 * rows.u : 0
        KitProgress {
            objectName: "runpodProgress"
            look: rows.look
            x: rows.look.params.rowPadLeft * rows.u
            width: parent.width - (rows.look.params.rowPadLeft + rows.look.params.rowPadRight) * rows.u
            anchors.verticalCenter: parent.verticalCenter
            // Starting: under way. Running with a budget: what it has cost so far of it. Running with none: nothing to measure.
            visible: rows.podStatus.state !== "ready" || (rows.podStatus.budget ?? 0) > 0
            indeterminate: rows.podStatus.state !== "ready"
            to: rows.podStatus.budget ?? 0
            value: rows.podStatus.cost ?? 0
            text: rows.podStatus.state === "ready" ? qsTr("Cost so far of the budget") : qsTr("Starting the pod")
        }
    }
}
