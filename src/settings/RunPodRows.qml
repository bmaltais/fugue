pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit"
import "../canvas"

// The RunPod rows of a provider card (spec 8.12): the pod's state and what it costs so far with Start, Stop and
// Terminate; the GPU types with their VRAM and price, tapped in the order they are to be tried; and a network volume to make. The key and
// the plain settings are the card's own rows. Start asks first, with the price and what RunPod needs, because it spends money.
Column {
    id: rows
    required property var provider    // the card's entry of SettingsModel.providers
    required property RunPodModel runpod
    required property CanvasLook look
    property bool locked: false
    property int volumeGb: 100
    property bool confirming: false
    property bool confirmVolume: false
    readonly property string volumeMonthly: "$" + (volumeGb * 0.07).toFixed(2)
    signal edited(string field, string value)

    readonly property string podName: provider.name
    readonly property var podStatus: readStatus()
    readonly property var chosen: chosenGpus()
    readonly property bool needsKey: !provider.keySet
    readonly property bool needsGpu: chosen.length === 0
    readonly property real u: look.unit
    readonly property string dataCenterText: fieldValue("datacenter") !== "" ? fieldValue("datacenter") : qsTr("the data center above")
    width: parent ? parent.width : implicitWidth

    function readStatus() {
        const second = runpod.tick // the tick makes it read again each second
        return second >= 0 ? runpod.status(podName) : ({})
    }
    function chosenGpus() {
        const field = provider.fields.find(f => f.name === "gpus")
        return (field ? field.value : "").split(",").map(s => s.trim()).filter(s => s !== "")
    }
    function fieldValue(name) {
        const field = provider.fields.find(f => f.name === name)
        return field ? field.value : ""
    }
    function toggleGpu(id) {
        const next = chosen.includes(id) ? chosen.filter(g => g !== id) : chosen.concat([id])
        edited("gpus", next.join(","))
    }

    KitRow {
        look: rows.look
        objectName: "runpodStatus"
        label: qsTr("Pod")
        hint: rows.podStatus.line ?? ""
        hintLines: 2
        KitChip {
            objectName: "runpodStart"
            look: rows.look
            visible: !rows.podStatus.up
            text: qsTr("Start")
            dimmed: rows.locked || rows.needsKey || rows.needsGpu || rows.podStatus.busy === true
            tip: rows.needsKey ? qsTr("Paste your RunPod key first") : rows.needsGpu ? qsTr("Choose a GPU first")
                 : qsTr("Rent the GPU and start the helper on it")
            onTapped: if (!dimmed) {
                rows.confirming = true
                rows.runpod.prepareStart(rows.podName)
            }
        }
        KitChip {
            objectName: "runpodStop"
            look: rows.look
            visible: rows.podStatus.up === true
            text: qsTr("Stop")
            tip: qsTr("End the pod and stop the billing; the volume stays")
            onTapped: rows.runpod.stop(rows.podName)
        }
        KitChip {
            objectName: "runpodTerminate"
            look: rows.look
            visible: rows.podStatus.up === true
            danger: true
            text: qsTr("Terminate")
            tip: qsTr("End the pod now, whatever it is doing")
            onTapped: rows.runpod.terminate(rows.podName)
        }
    }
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
        visible: rows.podStatus.cleanup === true && !rows.podStatus.up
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
        objectName: "runpodConfirm"
        look: rows.look
        visible: rows.confirming && !rows.podStatus.up
        label: qsTr("Start the pod?")
        hint: rows.runpod.startState === "loading" ? qsTr("Asking RunPod for the prices…") : rows.runpod.startQuestion
        hintLines: 8
        KitChip {
            objectName: "runpodConfirmCancel"
            look: rows.look
            bordered: true
            text: qsTr("Cancel")
            onTapped: {
                rows.confirming = false
                rows.runpod.cancelStart()
            }
        }
        KitChip {
            objectName: "runpodConfirmStart"
            look: rows.look
            primary: true
            text: qsTr("Start")
            dimmed: rows.runpod.startState !== "ready"
            onTapped: if (!dimmed) {
                rows.confirming = false
                rows.runpod.start(rows.podName)
            }
        }
    }
    KitRow {
        objectName: "runpodMessage"
        look: rows.look
        visible: rows.runpod.message !== ""
        label: qsTr("RunPod")
        hint: rows.runpod.message
        hintLines: 3
    }
    KitRow {
        look: rows.look
        label: qsTr("GPUs")
        hint: rows.chosen.length > 0 ? qsTr("Tried in this order: %1").arg(rows.chosen.join(", ")) : qsTr("Show the prices, then tap the ones to try, best first")
        hintLines: 2
        KitChip {
            objectName: "runpodGpusLoad"
            look: rows.look
            text: rows.runpod.gpusState === "loading" ? qsTr("Loading…") : rows.runpod.gpus.length > 0 ? qsTr("Reload") : qsTr("Show prices")
            dimmed: rows.needsKey || rows.runpod.gpusState === "loading"
            tip: rows.needsKey ? qsTr("Paste your RunPod key first") : qsTr("Ask RunPod which GPUs it has and what they cost")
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
            y: 1.5 * rows.u
            width: parent.width - (rows.look.params.rowPadLeft + rows.look.params.rowPadRight) * rows.u
            spacing: 1.5 * rows.u
            Repeater {
                model: rows.runpod.gpus
                delegate: KitChip {
                    id: gpu
                    required property var modelData
                    required property int index
                    objectName: "runpodGpu-" + index
                    look: rows.look
                    dimmed: rows.confirming // the question names this list: it stays as it was shown
                    current: rows.chosen.includes(modelData.id)
                    text: qsTr("%1 · %2 GB · %3").arg(modelData.name).arg(modelData.memoryGb).arg(modelData.priceText)
                    tip: modelData.availability !== "" ? qsTr("Availability: %1").arg(modelData.availability.toLowerCase()) : modelData.id
                    onTapped: if (!dimmed) rows.toggleGpu(modelData.id)
                }
            }
        }
    }
    KitRow {
        look: rows.look
        label: qsTr("Make a network volume")
        hint: qsTr("Keeps your models between pods, in %1. About $0.07 per GB each month, whether or not a pod runs.").arg(rows.dataCenterText)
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
            tip: rows.needsKey ? qsTr("Paste your RunPod key first") : rows.fieldValue("datacenter") === "" ? qsTr("Fill in the volume's data center first")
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
}
