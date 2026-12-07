pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"

// The question a run waits on when the computer it runs on (Run on, spec 8.3) lacks models (download on run): the models, each with its
// size, where it downloads from and the host that gets it, then "Download and run" (the default: Enter) or "Cancel". The person's yes has
// the host fetch each file itself, the way Get ready's "Get it on <host>" does, and the same dialog then shows how far they are, with
// Cancel stopping them (no run is started). A model Fugue does not know a source for is listed as not downloadable and the run stays
// refused: only Cancel is offered, with a hint, unless the file is on this computer and the host takes uploads (#756): the row is then
// "Upload from this computer", which names the file that leaves this machine, its size, an estimated time (from the last upload's speed;
// else it says the time is measured once it starts) and, for a RunPod pod with no network volume, that the file does not stay. The same yes
// sends it after the downloads, and the same progress and Cancel apply. A host's file of the model's name and another size is a row of its own, "gx10 has a file named X
// (size). Use it?" (#814); with nothing to fetch the yes is "Use and run". Reads App.runs.downloadQuestion; the answer is App.runs.answerDownload. It is asked after
// the off-machine question (RemoteConsentQuestion) when there is one. Keys: Enter downloads (when it can), Escape cancels.
Question {
    id: ask
    objectName: "hostDownloadAsk"
    readonly property var info: App && App.runs ? App.runs.downloadQuestion : ({})
    readonly property var models: info.models || []
    readonly property bool canDownload: info.downloadable === true
    readonly property bool downloading: info.downloading === true
    // Nothing to fetch: every row is a host's own file of the model's name and another size, to use or not (#814).
    readonly property bool onlyUse: info.fetches === 0 && !(info.uploads > 0)
    readonly property bool uploading: info.progress_stage === "uploading"
    // Some rows download and some ask to use the host's own file of the name: a heading for both.
    readonly property bool someUse: models.some(m => m.same_name === true)
    readonly property real fraction: downloading && info.progress_total > 0 ? Math.min(1, info.progress_received / info.progress_total) : -1
    // The hosts that get models, for the heading: "gx10" or "gx10 and Pod".
    readonly property string hostsText: (info.hosts || []).join(", ")
    visible: models.length > 0
    closePolicy: Popup.NoAutoClose
    function sizeText(bytes) {
        if (!(bytes > 0))
            return ""
        const gb = bytes / 1e9
        return gb >= 1 ? qsTr("%1 GB").arg(gb.toFixed(1)) : qsTr("%1 MB").arg(Math.max(1, Math.round(bytes / 1e6)))
    }
    // "Always use <host>'s copy of this file" (#997): ticked on a yes keeps the host's own files for good; a no or Escape keeps nothing.
    property bool always: false
    readonly property string alwaysText: models.filter(m => m.same_name === true).length > 1 ? qsTr("Always use %1's copy of these files").arg(hostsText)
                                                                                           : qsTr("Always use %1's copy of this file").arg(hostsText)
    readonly property bool canAlways: canDownload && someUse && !downloading
    // The next question starts unticked: when it closes, and when another run's question replaces it in one change (two waiting).
    readonly property string shownRun: info.run || ""
    onShownRunChanged: always = false
    onVisibleChanged: if (!visible) always = false
    function answer(allow) {
        App.runs.answerDownload(allow, allow && always && canAlways)
    }
    // Escape is Cancel (the Question's own cancel answer presses it); while the downloads run it stops them.
    ColumnLayout {
        anchors.fill: parent
        spacing: 3 * App.theme.look.unit
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        Label {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            wrapMode: Text.Wrap
            font.bold: true
            textFormat: Text.PlainText
            text: ask.downloading && ask.uploading ? qsTr("Uploading to %1").arg(ask.hostsText)
                : ask.downloading ? qsTr("Downloading to %1").arg(ask.hostsText)
                : ask.canDownload && ask.onlyUse ? qsTr("Use the files %1 has?").arg(ask.hostsText)
                : ask.canDownload && ask.someUse ? qsTr("%1 needs these models for this run").arg(ask.hostsText)
                : ask.canDownload ? qsTr("%1 does not have these models").arg(ask.hostsText)
                : qsTr("This run cannot start: %1 does not have these models").arg(ask.hostsText)
        }
        Repeater {
            model: ask.models
            delegate: ColumnLayout {
                id: line
                required property var modelData
                required property int index
                readonly property var versions: modelData.variants || []
                readonly property var chosen: versions.length > 1 ? versions[modelData.variant] : null
                objectName: "hostDownloadModel"
                Layout.fillWidth: true
                spacing: 0
                Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignLeft
                    wrapMode: Text.WrapAnywhere
                    textFormat: Text.PlainText
                    font.bold: true
                    text: line.modelData.size > 0 ? qsTr("%1 (%2)").arg(line.modelData.model).arg(ask.sizeText(line.modelData.size)) : line.modelData.model
                }
                Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignLeft
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: line.modelData.downloadable ? ask.look.label : ask.look.error
                    text: line.modelData.downloadable ? qsTr("From %1, to %2").arg(line.modelData.source_host).arg(line.modelData.host)
                                                      : qsTr("Not on %1, and Fugue doesn't know where to download it").arg(line.modelData.host)
                    visible: line.modelData.same_name !== true && line.modelData.uploadable !== true && (line.modelData.downloadable || line.modelData.unknown_source === true)
                }
                Label {
                    // No source is known, the file is here and the host takes it (#756): what leaves this computer, how big, how long.
                    horizontalAlignment: Text.AlignLeft
                    objectName: "hostDownloadUpload"
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: ask.look.label
                    visible: line.modelData.uploadable === true
                    text: qsTr("Upload from this computer to %1. Fugue doesn't know where to download it.").arg(line.modelData.host)
                }
                Label {
                    objectName: "hostDownloadUploadFile"
                    horizontalAlignment: Text.AlignLeft
                    Layout.fillWidth: true
                    wrapMode: Text.WrapAnywhere
                    textFormat: Text.PlainText
                    color: ask.look.label
                    visible: line.modelData.uploadable === true
                    text: qsTr("This file leaves this computer: %1 (%2). Time: %3.").arg(line.modelData.upload_path).arg(ask.sizeText(line.modelData.size)).arg(line.modelData.upload_time)
                }
                Label {
                    objectName: "hostDownloadUploadKept"
                    horizontalAlignment: Text.AlignLeft
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: ask.look.error
                    visible: line.modelData.uploadable === true && line.modelData.upload_persists === 0
                    text: qsTr("%1 will not keep it after this pod ends (no network volume), so it is sent again next time.").arg(line.modelData.host)
                }
                Label {
                    // The host has a file of this name and another size (#814): asked once, in place of a download.
                    horizontalAlignment: Text.AlignLeft
                    objectName: "hostDownloadSameName"
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    visible: line.modelData.same_name === true
                    color: line.modelData.downloadable ? ask.look.label : ask.look.error
                    text: line.modelData.downloadable
                        ? qsTr("%1 has a file named %2 (%3). Use it?").arg(line.modelData.host).arg(line.modelData.host_file).arg(ask.sizeText(line.modelData.host_size))
                        : qsTr("%1 has a file named %2 (%3), and %4").arg(line.modelData.host).arg(line.modelData.host_file).arg(ask.sizeText(line.modelData.host_size)).arg(line.modelData.why)
                }
                Label {
                    // The person's own file stands in for the workflow's: the host gets the workflow's, this computer keeps its own.
                    horizontalAlignment: Text.AlignLeft
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: ask.look.label
                    visible: line.modelData.substitute !== undefined && line.modelData.substitute !== ""
                    text: qsTr("The workflow's own file; this computer uses your %1.").arg(line.modelData.substitute)
                }
                // The version to get (the same model in another quantization, from a source Fugue knows): only when there is a choice.
                KitSegmented {
                    objectName: "hostDownloadVersion"
                    visible: !ask.downloading && line.versions.length > 1
                    Layout.topMargin: ask.look.unit
                    Layout.fillWidth: true // no wider than the question
                    Layout.maximumWidth: implicitWidth
                    look: ask.look
                    options: line.versions.map(v => v.size > 0 ? qsTr("%1  %2").arg(v.label).arg(ask.sizeText(v.size)) : v.label)
                    optionNames: line.versions.map((v, i) => "hostDownloadVersion-" + i)
                    currentIndex: line.modelData.variant || 0
                    text: qsTr("Version to download")
                    onMoved: index => App.runs.chooseDownloadVariant(line.index, index)
                }
                Label {
                    objectName: "hostDownloadVersionNote"
                    horizontalAlignment: Text.AlignLeft
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    visible: !ask.downloading && line.chosen !== null && (line.chosen.recommended || !line.chosen.fits)
                    color: line.chosen && !line.chosen.fits ? ask.look.error : ask.look.label
                    text: !line.chosen ? "" : !line.chosen.fits ? qsTr("Will not fit in the memory %1 has free.").arg(line.modelData.host)
                                                              : qsTr("The largest that fits in the memory %1 has free.").arg(line.modelData.host)
                }
                Label {
                    // The licence of the version that will be downloaded (the chosen one), read before the download.
                    horizontalAlignment: Text.AlignLeft
                    objectName: "hostDownloadLicense"
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: ask.look.label
                    visible: !ask.downloading && !!line.modelData.license && line.modelData.downloadable === true
                    text: qsTr("Licence: %1").arg(line.modelData.license + (line.modelData.license_url ? " (" + line.modelData.license_url + ")" : ""))
                }
                Label {
                    // Another reason a host cannot get it (no room, no cache, a source it does not allow): the plain words of the check.
                    horizontalAlignment: Text.AlignLeft
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: ask.look.error
                    text: qsTr("Not on %1: %2").arg(line.modelData.host).arg(line.modelData.why)
                    visible: !line.modelData.downloadable && line.modelData.unknown_source !== true && line.modelData.same_name !== true
                }
            }
        }
        Label {
            visible: !ask.downloading
            horizontalAlignment: Text.AlignLeft
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            text: ask.canDownload && ask.onlyUse ? qsTr("The run reads the host's file, and its nodes say it is not the workflow's own.")
                : ask.canDownload && ask.info.uploads > 0 && ask.info.fetches > 0 ? qsTr("%1 downloads what it can itself and this computer sends the rest; the run starts when they are all there.").arg(ask.hostsText)
                : ask.canDownload && ask.info.uploads > 0 ? qsTr("This computer sends each file to %1, and the run starts when they are all there.").arg(ask.hostsText)
                : ask.canDownload && ask.someUse ? qsTr("%1 downloads the others itself, and the run starts when they are all there.").arg(ask.hostsText)
                : ask.canDownload ? qsTr("%1 downloads each file itself, and the run starts when they are all there.").arg(ask.hostsText)
                                  : qsTr("Put the missing files in the host's model folder, or choose another place to run (Run on).")
        }
        KitGroup {
            objectName: "hostDownloadAlwaysRow"
            visible: ask.canAlways
            Layout.fillWidth: true
            look: ask.look
            KitRow {
                look: ask.look
                label: ask.alwaysText
                hint: ask.models.filter(m => m.same_name === true).length > 1 || (ask.info.hosts || []).length > 1
                      ? qsTr("Not asked again for these files on these hosts. Removing a host forgets its files.")
                      : qsTr("Not asked again for this file on this host. Removing the host forgets it.")
                target: alwaysSwitch
                KitToggle {
                    id: alwaysSwitch
                    objectName: "hostDownloadAlways"
                    look: ask.look
                    text: ask.alwaysText
                    checked: ask.always
                    onToggled: value => ask.always = value
                }
            }
        }
        ColumnLayout {
            visible: ask.downloading
            Layout.fillWidth: true
            spacing: App.theme.look.unit
            Label {
                objectName: "hostDownloadStatus"
                horizontalAlignment: Text.AlignLeft
                Layout.fillWidth: true
                wrapMode: Text.WrapAnywhere
                textFormat: Text.PlainText
                text: ask.info.progress_stage === "hashing"
                    ? qsTr("Checking %1 (%2 of %3)").arg(ask.info.progress_model).arg((ask.info.progress_index || 0) + 1).arg(ask.info.progress_count || 0)
                    : ask.uploading ? qsTr("Uploading %1 (%2 of %3)").arg(ask.info.progress_model || "").arg((ask.info.progress_index || 0) + 1).arg(ask.info.progress_count || 0)
                    : qsTr("Downloading %1 (%2 of %3)").arg(ask.info.progress_model || "").arg((ask.info.progress_index || 0) + 1).arg(ask.info.progress_count || 0)
            }
            Label {
                // The bytes so far, the speed and the time left: the same words as the RunPod log's download line (download_progress.h).
                objectName: "hostDownloadSpeed"
                horizontalAlignment: Text.AlignLeft
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                visible: text !== "" && ask.info.progress_stage !== "hashing"
                text: ask.info.progress_text || ""
            }
            KitProgress {
                objectName: "hostDownloadProgress"
                look: App.theme.look
                Layout.fillWidth: true
                indeterminate: ask.fraction < 0
                value: Math.max(0, ask.fraction)
                text: ask.uploading ? qsTr("Upload progress") : qsTr("Download progress")
            }
        }
        // Download and run is the default (Enter); a question that cannot download offers only Cancel.
        KitDialogButtons {
            ThemedButton {
                id: cancelButton
                objectName: "hostDownloadCancel"
                dialogRole: "cancel"
                text: qsTr("Cancel")
                onClicked: ask.answer(false)
            }
            ThemedButton {
                id: downloadButton
                objectName: "hostDownloadYes"
                visible: ask.canDownload && !ask.downloading
                text: ask.onlyUse ? qsTr("Use and run")
                    : ask.info.uploads > 0 && ask.info.fetches === 0 ? qsTr("Upload and run")
                    : ask.info.uploads > 0 ? qsTr("Download, upload and run")
                    : qsTr("Download and run")
                highlighted: true
                onClicked: ask.answer(true)
            }
        }
    }
}
