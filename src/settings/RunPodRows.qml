pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit"

// The RunPod rows of a provider's tray (spec 8.12; docs/ui-ergonomics.md 2026-11-28 and 2026-11-29), under the card's Key: one setup
// read top to bottom that ends in its action. The GPUs as one line (the choice in order, its VRAM and price range) with Change…, which
// opens the picker (GpuPickerDialog.qml, on the page); the catalog loads by itself once there is a key, and a first GPU is chosen, so
// key and Start is the whole setup. Then a network volume folded away, the budget and the idle stop with their defaults shown as
// values, the rare settings under Advanced, and last Start with one line of what it starts. Start asks first, right there, with every
// GPU and its price, because it spends money; while a pod starts or runs the same place shows it, with what it costs, and Stop. Tab
// follows the rows top to bottom; Escape takes the question back.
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
    signal pickGpus() // Change…: the page opens the picker for this instance
    signal pickDataCenter(bool volumeOnly) // the data center's Change…, or Create with none: the page opens the picker (DataCenterPickerDialog.qml)
    signal showLog() // Log: the page opens the pod's log (PodLogDialog.qml)

    readonly property string podName: provider.name
    readonly property var podStatus: readStatus()
    readonly property bool up: podStatus.up === true
    readonly property bool busy: podStatus.busy === true
    readonly property bool held: provider.podHeld === true // a pod is recorded: the name waits until it is stopped
    readonly property bool confirming: runpod.questionFor === podName && !up
    readonly property var chosen: chosenGpus()
    readonly property bool needsKey: !provider.keySet
    readonly property bool needsGpu: chosen.length === 0
    readonly property string gpuLine: { void rows.provider; void rows.runpod.gpus; return rows.runpod.gpuSummary(rows.podName) }
    // Why Change… cannot open now; empty when it can.
    readonly property string gpuRefusal: needsKey ? qsTr("Paste your RunPod key first")
                                         : runpod.gpusState === "loading" ? qsTr("Asking RunPod for its GPUs and prices…")
                                         : runpod.gpus.length === 0 ? qsTr("RunPod's list did not come; try the refresh")
                                         : up || held ? qsTr("Stop the pod to change its GPUs")
                                         : confirming ? qsTr("Answer the question below first") : ""
    readonly property bool hasVolume: fieldValue("volume_id") !== ""
    readonly property bool dcLocked: hasVolume && fieldValue("datacenter") !== "" // a volume lives in one data center: the pod starts there
    readonly property string dcLine: { void rows.provider; void rows.runpod.dataCentersState; void rows.runpod.gpus; return rows.runpod.dataCenterLine(rows.podName) }
    readonly property string dcProblem: { void rows.provider; void rows.runpod.dataCentersState; void rows.runpod.gpus; return rows.runpod.dataCenterProblem(rows.podName) }
    readonly property string dcRefusal: needsKey ? qsTr("Paste your RunPod key first")
                                        : dcLocked ? qsTr("Fixed by the network volume; remove the volume to choose another")
                                        : runpod.dataCentersState === "loading" ? qsTr("Asking RunPod for its data centers…")
                                        : runpod.dataCenterCount === 0 ? qsTr("RunPod's list did not come; try the refresh")
                                        : up || held ? qsTr("Stop the pod to change its data center")
                                        : confirming ? qsTr("Answer the question below first") : ""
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

    // --- the GPUs: one line, and Change… opens the picker (GpuPickerDialog.qml on the page) ---------

    KitRow {
        objectName: "runpodGpus"
        look: rows.look
        label: qsTr("GPU")
        hint: rows.needsKey ? qsTr("Chosen from RunPod's list once the key is in")
              : rows.runpod.gpusState === "loading" ? qsTr("Asking RunPod for its GPUs and prices…")
              : rows.runpod.gpusState === "failed" ? rows.runpod.message
              : rows.gpuLine !== "" ? rows.gpuLine : qsTr("None chosen yet")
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
        KitChip {
            objectName: "runpodGpusChange"
            look: rows.look
            text: qsTr("Change…")
            dimmed: rows.gpuRefusal !== ""
            tip: rows.gpuRefusal !== "" ? rows.gpuRefusal : qsTr("Choose the GPUs to try, in order, from RunPod's list")
            onTapped: if (!dimmed) rows.pickGpus()
        }
    }

    // --- the data center: Any, or one RunPod lists, with the stock of the chosen GPUs there --------------

    KitRow {
        objectName: "runpodDataCenterRow"
        look: rows.look
        label: qsTr("Data center")
        hint: rows.needsKey ? qsTr("Any, or one chosen from RunPod's list once the key is in")
              : rows.dcLocked ? qsTr("%1 · fixed by the network volume").arg(rows.dcLine)
              : rows.dcLine
        hintLines: 2
        KitChip {
            objectName: "runpodDataCenterChange"
            look: rows.look
            text: rows.dcLocked ? qsTr("Fixed") : qsTr("Change…")
            glyph: rows.dcLocked ? "lock" : ""
            dimmed: rows.dcRefusal !== ""
            tip: rows.dcRefusal !== "" ? rows.dcRefusal : qsTr("Choose where the pod starts, with the stock of your GPUs in each")
            onTapped: if (!dimmed) rows.pickDataCenter(rows.hasVolume)
        }
    }
    KitRow {
        objectName: "runpodDataCenterProblem"
        look: rows.look
        visible: rows.dcProblem !== ""
        label: qsTr("Data center")
        hint: rows.dcProblem
        hintLines: 2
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
        label: qsTr("Make a volume")
        hint: qsTr("At RunPod, in the data center chosen above (not Any): %1 GB is about %2 each month, whether or not a pod runs.").arg(rows.volumeGb).arg(rows.volumeMonthly)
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
            dimmed: rows.needsKey || rows.hasVolume || rows.runpod.volumeBusy || rows.runpod.dataCentersState === "loading"
            tip: rows.needsKey ? qsTr("Paste your RunPod key first") : rows.hasVolume ? qsTr("A volume is set already")
                 : rows.fieldValue("datacenter") === "" ? qsTr("Choose the volume's data center first (not Any)")
                 : !rows.runpod.dataCenterHoldsVolumes(rows.podName) ? qsTr("This data center holds no volumes: choose another")
                 : qsTr("Make the volume at RunPod")
            onTapped: {
                if (dimmed)
                    return
                if (rows.fieldValue("datacenter") === "" || !rows.runpod.dataCenterHoldsVolumes(rows.podName)) {
                    rows.pickDataCenter(true) // a volume needs a real data center that holds volumes: the picker has no Any and lists only those
                    return
                }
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
            objectName: "runpodLog"
            look: rows.look
            visible: rows.up
            bordered: true
            text: qsTr("Log")
            tip: qsTr("Watch the pod boot: what Fugue and RunPod say, live")
            onTapped: rows.showLog()
        }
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
