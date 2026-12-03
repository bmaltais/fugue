pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../menu"
import "../canvas"
import "../kit"
import "../settings"

// Everything the workflows show besides the tabs (spec 11): the file pickers (the desktop
// portal, Qt's own dialog when it is not there), the save/discard/cancel question, the trust question, the offer
// to recover, the banner for what went wrong, and the drop area for files. Reads
// App.workflows and App.theme. Styled from theme.look (docs/canvas-look.md):
// dialogs are level 3 surfaces over the scrim, notices sit on the popup fill.
Item {
    id: root

    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    readonly property CanvasLook look: App.theme.look
    // The canvas, to turn a drop point into world coordinates.
    property FugueCanvas canvasView
    // Puts the Graph on screen when it is not (Main.qml), then calls `then(brought)`.
    property var bringGraph: then => then(false)
    property real noticeInset: 0 // the bar at the window's start edge (the right in a right-to-left window), which the notice keeps clear of
    property alias closeQuestion: closeAsk
    property alias trustQuestion: trustAsk
    property alias recoveryQuestion: recoverAsk

    // The pickers ask the desktop portal (FilePicker, src/menu/FilePicker.qml: org.freedesktop.portal.FileChooser).
    // Qt's FileDialog is not native here: Omarchy's platform theme (qtengine) has no file dialog, so it
    // would always show Qt's own. That one is the fallback, where the portal is not running or fails.
    FilePicker {
        id: openDialog
        objectName: "openDialog"
        title: qsTr("Open a workflow")
        fileMode: PortalFileDialog.OpenFiles
        currentFolder: App.workflows.suggestedFolder
        nameFilters: [qsTr("Fugue workflows, packages, apps and images with one (*.fugue *.fuguepack *.fugueapp *.png *.webp)"), qsTr("All files (*)")]
        onAccepted: App.workflows.openUrls(selectedFiles)
    }

    FilePicker {
        id: saveDialog
        objectName: "saveDialog"
        title: qsTr("Save the workflow")
        fileMode: PortalFileDialog.SaveFile
        currentFolder: App.workflows.suggestedFolder
        defaultSuffix: "fugue"
        nameFilters: [qsTr("Fugue workflows (*.fugue)")]
        onAccepted: App.workflows.saveAs(selectedFile.toString())
        onRejected: App.workflows.cancelPendingClose()
    }

    // File > Export for sharing (#91): where the .fuguepack goes; its preview is the last picture made.
    FilePicker {
        id: exportDialog
        objectName: "exportDialog"
        title: qsTr("Export for sharing")
        fileMode: PortalFileDialog.SaveFile
        currentFolder: App.workflows.suggestedFolder
        defaultSuffix: "fuguepack"
        nameFilters: [qsTr("Fugue packages (*.fuguepack)")]
        onAccepted: App.workflows.exportShare(selectedFile.toString(), App.runs ? App.runs.lastPicture() : "")
    }

    FilePicker {
        id: compiledDialog
        objectName: "compiledDialog"
        title: qsTr("Export the compiled graph")
        fileMode: PortalFileDialog.SaveFile
        currentFolder: App.workflows.suggestedFolder
        defaultSuffix: "json"
        nameFilters: [qsTr("JSON (*.json)")]
        onAccepted: App.workflows.exportCompiled(selectedFile.toString())
    }

    Connections {
        target: App.workflows
        function onOpenDialogRequested() { openDialog.open() }
        function onExportShareRequested() {
            // An app is shared as a bundle (#394), anything else as a package.
            const app = App.workflows.shareSuffix() === "fugueapp"
            exportDialog.defaultSuffix = app ? "fugueapp" : "fuguepack"
            exportDialog.nameFilters = app ? [qsTr("Fugue apps (*.fugueapp)")] : [qsTr("Fugue packages (*.fuguepack)")]
            exportDialog.open()
        }
        function onExportCompiledRequested() { compiledDialog.open() }
        function onSaveAsRequested() { saveDialog.open() }
        function onCloseAllConfirmationRequested(unsavedTabs) {
            closeAllAsk.unsavedTabs = unsavedTabs
            closeAllAsk.open()
        }
        function onCloseConfirmationRequested(index, title) {
            closeAsk.index = index
            closeAsk.title = title
            closeAsk.open()
        }
    }

    // Files dropped on the window: a .fugue or an output with its workflow embedded opens; an
    // image goes into a Load Image node, the one under the pointer when there is one. It lies under the body, whose own drops
    // (the App page's pictures, a Canvas area's) come first.
    DropArea {
        id: dropArea
        objectName: "windowDropArea"
        parent: root.parent
        anchors.fill: parent
        z: -1
        keys: ["text/uri-list"]
        onDropped: (drop) => {
            if (!drop.hasUrls)
                return
            const urls = drop.urls.map(url => url.toString()) // a copy: the drop is gone when the Graph has to be brought first
            const view = root.canvasView
            const at = view ? view.mapFromItem(dropArea, drop.x, drop.y) : Qt.point(0, 0)
            // Only the Graph that is seen under the pointer is aimed at; else no node is, and what is added goes to the middle of its view.
            const aimed = view !== null && App.windowView.graphOnScreen && view.contains(at)
            const add = () => {
                const w = !view ? at : aimed ? view.toWorld(at.x, at.y) : view.toWorld(view.width / 2, view.height / 2)
                App.workflows.dropUrls(urls, w.x, w.y, aimed)
            }
            // A picture becomes a node, so the Graph is shown first; a workflow only opens, as it would anyway.
            if (App.workflows.dropNeedsGraph(urls))
                root.bringGraph(add)
            else
                add()
        }
    }

    // What went wrong, or what the opened workflow lacks, with its Get ready… button (#379); a template opened with the person's files
    // in place of its models, one line per file with Undo (#616); and the models downloading. One KitNotice (docs/canvas-look.md 20.23).
    KitNotice {
        id: notice
        objectName: "workflowNotice"
        readonly property var downloads: App.workflows.downloads
        readonly property bool swapped: App.workflows.noticeLines.length > 0
        visible: App.workflows.notice.length > 0 || downloads.busy
        look: root.look
        // A swap is the attention tone (Fugue changed the workflow's models on its own; the files differ, Undo is there while nothing
        // else changed); what a workflow lacks and its downloads are Get ready's, info; a failure is an error's words but no error tone
        // here, because the same line also says plain things ("Exported ...").
        tone: swapped ? "attention" : App.workflows.getReadyOffer || downloads.busy ? "info" : "neutral"
        title: swapped ? App.workflows.noticeTitle : App.workflows.notice
        lines: App.workflows.noticeLines
        copyText: App.workflows.notice
        copyName: "noticeCopy"
        dismissible: App.workflows.notice.length > 0
        returnFocus: root.canvasView
        announceChanges: !App.workflows.readingNotice // "Reading your file… 42%" is said once, not at every percent
        onDismissed: App.workflows.dismissNotice()
        // By x: the bar mirrors with the layout, and the notice keeps clear of it on the side it is.
        x: (root.rightToLeft ? 0 : root.noticeInset) + 2 * root.look.unit
        width: root.width - root.noticeInset - 4 * root.look.unit
        anchors { bottom: parent.bottom; bottomMargin: 2 * root.look.unit }
        actions: Component {
            RowLayout {
                spacing: 2 * root.look.unit
                // One button for everything the workflow lacks (#379): packs, their trust and environments, and models,
                // asked once on the sheet, with where models go.
                ThemedButton {
                    objectName: "getReady"
                    visible: App.workflows.getReadyOffer
                    highlighted: true
                    text: qsTr("Get ready…")
                    onClicked: App.workflows.readiness.show()
                }
                // A template opened with the person's files in place of its models: Undo puts its own models back, all of them.
                ThemedButton {
                    objectName: "noticeUndo"
                    visible: App.workflows.noticeUndoable
                    text: qsTr("Undo")
                    onClicked: App.workflows.undoNotice()
                }
            }
        }
        extra: notice.downloads.busy ? downloadRow : null
        Component {
            id: downloadRow
            RowLayout {
                objectName: "downloadProgress"
                spacing: 8
                Label {
                    textFormat: Text.PlainText
                    color: root.look.text
                    text: qsTr("Downloading %1").arg(notice.downloads.label)
                    elide: Text.ElideMiddle
                    Layout.maximumWidth: notice.width / 2
                }
                KitProgress {
                    objectName: "downloadProgressBar"
                    look: root.look
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    indeterminate: notice.downloads.fraction < 0
                    value: Math.max(0, notice.downloads.fraction)
                    text: qsTr("Download progress")
                }
                Label {
                    textFormat: Text.PlainText
                    color: root.look.label
                    text: notice.downloads.progressText
                }
                ThemedButton {
                    objectName: "downloadCancel"
                    danger: true
                    Layout.leftMargin: 8 // Destructive: twice the row's gap before it
                    text: qsTr("Cancel")
                    onClicked: notice.downloads.cancel()
                }
            }
        }
    }


    Question {
        id: closeAsk
        objectName: "closeAsk"
        property int index: -1
        property string title: ""
        onOpened: closeSave.forceActiveFocus() // Enter takes the primary
        ColumnLayout {
            anchors.fill: parent
            spacing: 4 * root.look.unit
            LayoutMirroring.enabled: root.rightToLeft
            LayoutMirroring.childrenInherit: true
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: qsTr("Save the changes to %1 before closing?").arg(closeAsk.title)
            }
            // GNOME's save question: Cancel, Discard (the danger tint, its own chunk), then Save (the primary, focused) at the end.
            KitDialogButtons {
                ThemedButton { objectName: "closeCancel"; dialogRole: "cancel"; text: qsTr("Cancel"); onClicked: closeAsk.close() }
                ThemedButton {
                    objectName: "closeDiscard"
                    dialogRole: "destructive"
                    text: qsTr("Discard")
                    danger: true
                    onClicked: { closeAsk.close(); App.workflows.discardAndClose(closeAsk.index) }
                }
                ThemedButton {
                    id: closeSave
                    objectName: "closeSave"
                    text: qsTr("Save")
                    highlighted: true
                    onClicked: { closeAsk.close(); App.workflows.saveAndClose(closeAsk.index) }
                }
            }
        }
    }

    // Close all workflows with some unsaved: asked once, as Quit asks (CommandUi.qml). Cancel is the safe answer, highlighted and focused (D8),
    // then Discard and close all in the danger tint.
    Question {
        id: closeAllAsk
        objectName: "closeAllAsk"
        property int unsavedTabs: 0
        onOpened: closeAllKeep.forceActiveFocus()
        ColumnLayout {
            anchors.fill: parent
            spacing: 4 * root.look.unit
            LayoutMirroring.enabled: root.rightToLeft
            LayoutMirroring.childrenInherit: true
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: qsTr("%n workflows have unsaved changes. Close all workflows anyway?", "", closeAllAsk.unsavedTabs)
            }
            KitDialogButtons {
                ThemedButton {
                    id: closeAllKeep
                    objectName: "closeAllKeep"
                    dialogRole: "cancel"
                    text: qsTr("Cancel")
                    highlighted: true
                    onClicked: closeAllAsk.close()
                }
                ThemedButton {
                    objectName: "closeAllDiscard"
                    dialogRole: "destructive"
                    text: qsTr("Discard and close all")
                    danger: true
                    onClicked: { closeAllAsk.close(); App.workflows.discardAndCloseAll() }
                }
            }
        }
    }

    // The sheet asks about packs it installs together with everything else (#379), so this waits for it.
    // Made the first time it opens, and kept: the window keeps few items (#5).
    property var getReadySheet: null
    Component {
        id: getReadyComponent
        GetReadySheet {}
    }
    Connections {
        target: App.workflows.readiness
        function onChanged() {
            if (App.workflows.readiness.open && !root.getReadySheet)
                root.getReadySheet = getReadyComponent.createObject(root)
        }
    }

    // The model folder setup (#619): made the first time it opens, at the first run or from Settings > Folders, and kept.
    property var modelSetupSheet: null
    Component {
        id: modelSetupComponent
        ModelSetupSheet {}
    }
    Connections {
        target: App.settings ? App.settings.modelSetup : null
        function onChanged() {
            if (App.settings.modelSetup.open && App.settings.modelSetup.where === "" && !root.modelSetupSheet)
                root.modelSetupSheet = modelSetupComponent.createObject(root)
        }
    }

    Question {
        id: trustAsk
        objectName: "trustAsk"
        visible: App.workflows.pendingTrust.length > 0 && !App.workflows.getReadyOffer && !App.workflows.readiness.open
        closePolicy: Popup.NoAutoClose
        ColumnLayout {
            anchors.fill: parent
            spacing: 3 * root.look.unit
            LayoutMirroring.enabled: root.rightToLeft
            LayoutMirroring.childrenInherit: true
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                font.bold: true
                text: qsTr("This workflow uses nodes from packs you have not allowed")
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: qsTr("A command node is a program. A pack's programs run in a sandbox, with only what the pack declares. Nothing from these packs runs until you allow it.")
            }
            Repeater {
                model: App.workflows.pendingTrust
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    horizontalAlignment: Text.AlignLeft
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    text: modelData.id + (modelData.version ? " " + modelData.version : "")
                          + (modelData.source ? "\n" + modelData.source : "")
                          + "\n" + modelData.types.join(", ")
                          + (modelData.needs && modelData.needs.length > 0 ? "\n" + modelData.needs.join("\n") : "")
                          + (modelData.secrets.length > 0 ? "\n" + qsTr("Reads secrets: %1").arg(modelData.secrets.join(", ")) : "")
                }
            }
            // Not now is the default, highlighted and focused: Allow lets a pack's programs run, so it takes a deliberate
            // press, never a stray Enter (D8).
            KitDialogButtons {
                ThemedButton {
                    objectName: "trustLater"
                    dialogRole: "cancel"
                    text: qsTr("Not now")
                    highlighted: true
                    onClicked: App.workflows.dismissPendingTrust()
                }
                ThemedButton {
                    objectName: "trustAllow"
                    text: qsTr("Allow")
                    onClicked: App.workflows.allowPendingTrust()
                }
            }
        }
    }

    Question {
        id: recoverAsk
        objectName: "recoverAsk"
        visible: App.workflows.recoverable.length > 0
        closePolicy: Popup.NoAutoClose
        ColumnLayout {
            anchors.fill: parent
            spacing: 3 * root.look.unit
            LayoutMirroring.enabled: root.rightToLeft
            LayoutMirroring.childrenInherit: true
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                font.bold: true
                text: qsTr("Fugue closed with unsaved work. Recover it?")
            }
            Repeater {
                model: App.workflows.recoverable
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    horizontalAlignment: Text.AlignLeft
                    Layout.fillWidth: true
                    elide: Text.ElideMiddle
                    text: modelData.title + (modelData.path ? "  " + modelData.path : "")
                }
            }
            // No cancel: the question waits for one of the two (Escape does nothing). Discard is its own chunk before Recover.
            KitDialogButtons {
                ThemedButton {
                    objectName: "recoverDiscard"
                    dialogRole: "destructive"
                    text: qsTr("Discard")
                    danger: true
                    onClicked: App.workflows.discardRecovery()
                }
                ThemedButton {
                    objectName: "recoverOpen"
                    text: qsTr("Recover")
                    highlighted: true
                    onClicked: App.workflows.recover()
                }
            }
        }
    }
}
