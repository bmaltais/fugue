pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../menu"
import "../canvas"
import "../canvas/widgets"
import "../kit"
import "../run"
import "../kit/KitKeys.js" as KitKeys

// The "Get ready" sheet (spec 6.6, 8.9, 11.10; #379, #464): what the shown workflow needs (packs to install and trust, their
// environments, the missing models) as one list and one yes, then a row of progress each. The list, the checks and the work
// are App.workflows.readiness (C++, workflow/readiness_sheet.h, the same plan the CLI's `prepare` shows); this only shows it.
// Nothing happens until "Install".
//
// In the Drift kit (docs/canvas-look.md 20): a Moss KitPanel (Get ready and downloads), a KitHero with the one-line headline, the
// packs, environments and models as KitGroups of rows, where the models go as a row of its own, Install the one primary pill (a
// KitChip primary) and Cancel a raised chip. A model with a file of the same weights on disk has a segmented choice, "Use my file |
// Download <size>", on "Use my file" at first; the headline, the totals and the Destination follow the choices, and nothing happens
// before the yes. The primary reads Install while anything installs or downloads, and "Use my file" when only the person's files are left.
// Keys: opening focuses the primary (Cancel when there is nothing to do), Tab and Shift+Tab walk the rows (those with more to show),
// each choice (one stop; Left and Right choose), Change model folder and the buttons, Enter runs the primary (also from a choice; a
// focused row or button takes its own Enter first), Escape cancels (stops a run), and the focus goes back to what had it before.
Popup {
    id: sheet
    objectName: "getReadySheet"
    property var sheetModel: App.workflows.readiness // not readonly: the picture tests give it a made-up plan
    readonly property var view: sheetModel.view
    readonly property string phase: sheetModel.phase
    readonly property CanvasLook look: App.theme.look
    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    // What the run would cost on its paid services (#403): the run toolbar's figure, from the same check (CanvasRuns::runCostView). Empty with none.
    readonly property var runCost: App.runs ? App.runs.runCost : ({})
    // Whether the row says it. Not while the App view runs the workflow (its Run, here or in the app window): the form's values are bound into a copy
    // that the check never sees (a Count of 4 or a bigger size costs more than the figure), and a figure below the bill is worse than none.
    // Its own property: a row that is hidden would hide the group that waits on it.
    readonly property bool showsCost: !(App.appView && App.appView.shown) && (runCost.text ?? "") !== ""
    visible: sheetModel.open
    closePolicy: Popup.NoAutoClose
    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 0
    width: Math.min((Overlay.overlay ? Overlay.overlay.width : 680) - 12 * look.unit, 680)
    exit: null
    Overlay.modal: Rectangle { color: App.theme.look.scrim }
    background: Item {
        Shadow { target: box; level: 3; look: sheet.look }
        Item { id: box; anchors.fill: parent }
    }
    // What had the focus before: the sheet gives it back when it goes.
    property Item opener: null
    onAboutToShow: opener = parent ? parent.Window.activeFocusItem : null
    onOpened: focusDefault()
    onClosed: if (opener) opener.forceActiveFocus()
    // The default control: Install while there is something to do, else the one answer that is left.
    readonly property Item defaultControl: [install, cancel, close].find(c => c.visible && c.enabled) ?? null
    function focusDefault() {
        if (defaultControl)
            defaultControl.forceActiveFocus()
    }
    // The plan can arrive (or the phase change) after the sheet opened, so the default control is another one by then: the focus
    // follows it unless the person put it on a row or the other button themselves, so Enter and Space work with no Tab first.
    onDefaultControlChanged: if (opened) Qt.callLater(refocus)
    function refocus() {
        if (!opened)
            return
        let item = parent ? parent.Window.activeFocusItem : null
        const lost = item === null || item === card || item === cancel || item === close
        while (item && item !== card)
            item = item.parent
        if (lost || !item)
            focusDefault()
    }
    // Rows opened for their detail, by "pack:<id>" or "model:<name>".
    property var expanded: ({})
    function toggle(key) {
        const copy = Object.assign({}, expanded)
        copy[key] = !copy[key]
        expanded = copy
    }
    function stateText(state) {
        return state === "done" ? qsTr("Done") : state === "running" ? qsTr("Working…") : state === "failed" ? qsTr("Failed")
             : state === "skipped" ? qsTr("Not done") : ""
    }

    FilePicker {
        id: destinationPicker
        objectName: "getReadyFolderDialog"
        title: qsTr("Pick a folder for models")
        fileMode: PortalFileDialog.Directory
        onAccepted: sheet.sheetModel.pickDestination(selectedFolder)
    }
    // The model folders to download to: the ones found (the chosen one checked), then picking one or finding more. A WidgetMenu
    // (modal list: arrows move, Enter picks, Escape closes); a value is an absolute folder path, or "pick" or "find" for the actions.
    WidgetMenu {
        id: destinationMenu
        objectName: "getReadyDestinations"
        look: sheet.look
        parent: Overlay.overlay
        anchorWidth: change.width
        elide: Text.ElideMiddle // a folder path keeps its end
        entries: (sheet.view.destinations || []).map(d => ({text: d.title, value: d.path, checked: d.path === sheet.view.destination}))
                 .concat([{separator: true, enabled: false},
                          {text: qsTr("Pick a folder…"), value: "pick"},
                          {text: qsTr("Find model folders…"), value: "find"}])
        onPicked: v => {
            if (v === "pick")
                destinationPicker.open()
            else if (v === "find")
                App.settings.modelSetup.show(false)
            else
                sheet.sheetModel.changeDestination(v)
        }
    }

    contentItem: KitPanel {
        id: card
        objectName: "getReadyCard"
        look: sheet.look
        tone: "moss"
        clip: true
        implicitHeight: body.implicitHeight + 2
        focus: true
        // Tab walks the sheet's controls: it is also the window's "Add a node by search" key.
        Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab
        // The keys nothing under the focus took: Enter is the default (Install), Escape cancels.
        Keys.onEscapePressed: event => { if (sheet.phase === "finished") sheet.sheetModel.close(); else sheet.sheetModel.cancel(); event.accepted = true }
        Keys.onReturnPressed: event => KitKeys.press(event, () => { if (install.visible && install.enabled) sheet.sheetModel.start(); else if (sheet.phase === "finished") sheet.sheetModel.close() })
        Keys.onEnterPressed: event => KitKeys.press(event, () => { if (install.visible && install.enabled) sheet.sheetModel.start() })

        ColumnLayout {
            id: body
            anchors { fill: parent; margins: 1 }
            spacing: 0
            LayoutMirroring.enabled: sheet.rightToLeft
            LayoutMirroring.childrenInherit: true

            KitHero {
                id: hero
                objectName: "getReadyTitle"
                Layout.fillWidth: true
                look: sheet.look
                tone: card.tone
                title: qsTr("Get ready")
                subtitle: sheet.view.headline
            }

            // What it takes, in groups. It scrolls (up and down only) when it is taller than the window can spare; a row that is
            // too long is cut at its end, with the whole line as its tooltip, so there is no sideways bar.
            Flickable {
                id: list
                objectName: "getReadyList"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(rows.implicitHeight + 2 * sheet.look.unit, 0.45 * (Overlay.overlay ? Overlay.overlay.height : 800))
                clip: true
                contentWidth: width
                contentHeight: rows.implicitHeight + 2 * sheet.look.unit
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: FugueScrollBar { look: sheet.look }

                Column {
                    id: rows
                    anchors.left: parent.left // anchors, not x: right to left the bar is at the left and the rows start at the right
                    anchors.leftMargin: 4 * sheet.look.unit
                    width: list.width - 8 * sheet.look.unit - (list.ScrollBar.vertical as FugueScrollBar).breadth

                    // Where the workflow runs (#405): the models are counted by it, each on the targets its nodes go to. Under it, in the same group,
                    // what the run will cost when a paid service is in it (#403): the toolbar's figure, here before the yes; it follows the choice above.
                    KitGroup {
                        look: sheet.look
                        visible: sheet.phase === "review" && (App.runOn !== null || sheet.showsCost)
                        KitRow {
                            objectName: "getReadyRunOn"
                            look: sheet.look
                            visible: App.runOn !== null
                            label: qsTr("Default for AI nodes")
                            hint: qsTr("Each model is needed on every target its nodes run on.")
                            RunOnChoice {
                                bare: true
                                look: sheet.look
                                entries: App.runOn ? App.runOn.workflowEntries : []
                                valueText: App.runOn ? App.runOn.workflowText : ""
                                targetState: App.runOn ? App.runOn.workflowState : "unknown"
                                following: App.runOn ? App.runOn.following : false
                                onAboutToOpen: App.runOn.refresh()
                                onPicked: value => App.runOn.setWorkflow(value)
                            }
                        }
                        GetReadyRow {
                            id: costRow
                            objectName: "getReadyCost"
                            look: sheet.look
                            visible: sheet.showsCost
                            glyph: "info" // not a cloud: a paid module that runs on this computer is in the figure too
                            title: qsTr("Cost of the run")
                            trailing: sheet.runCost.text ?? ""
                            more: sheet.runCost.tip ?? ""
                            open: sheet.expanded["cost"] === true
                            onToggled: sheet.toggle("cost")
                        }
                    }

                    KitSection {
                        look: sheet.look
                        visible: sheet.view.packs.length > 0
                        text: qsTr("Packs")
                        topPadding: 3 * sheet.look.unit
                    }
                    KitGroup {
                        look: sheet.look
                        visible: sheet.view.packs.length > 0
                        Repeater {
                            model: sheet.view.packs
                            GetReadyRow {
                                id: packRow
                                required property var modelData
                                readonly property string key: "pack:" + modelData.id
                                objectName: "getReadyPack-" + modelData.id
                                look: sheet.look
                                glyph: "boxes"
                                title: modelData.name + " " + modelData.version
                                subtitle: modelData.pending ? modelData.summary
                                          : (modelData.install ? qsTr("Install and trust") : qsTr("Trust"))
                                            + (modelData.source !== "" ? " · " + qsTr("from %1").arg(modelData.source) : "")
                                more: modelData.pending ? ""
                                      : qsTr("Runs as: %1").arg(modelData.runtime) + "\n" + qsTr("Declares: %1").arg(modelData.permissions)
                                        + (modelData.secrets !== "" ? "\n" + qsTr("Reads secrets: %1").arg(modelData.secrets) : "")
                                open: sheet.expanded[key] === true
                                stateText: sheet.stateText(modelData.state)
                                failed: modelData.state === "failed"
                                error: failed ? modelData.detail : ""
                                onToggled: sheet.toggle(key)
                            }
                        }
                    }

                    // A pack's environment is part of its row's work, so it shows the same state.
                    KitSection {
                        look: sheet.look
                        visible: envs.count > 0
                        text: qsTr("Environments")
                    }
                    KitGroup {
                        look: sheet.look
                        visible: envs.count > 0
                        Repeater {
                            id: envs
                            model: sheet.view.packs.filter(p => p.setup !== "")
                            GetReadyRow {
                                id: envRow
                                required property var modelData
                                readonly property string key: "env:" + modelData.id
                                objectName: "getReadyEnvironment-" + modelData.id
                                look: sheet.look
                                glyph: "settings"
                                title: qsTr("Environment for %1").arg(modelData.name)
                                trailing: modelData.setupSize
                                subtitle: qsTr("runs %1").arg(modelData.setup)
                                more: [modelData.setupNote].concat(modelData.setupLines || []).filter(t => t !== "").join("\n")
                                open: sheet.expanded[key] === true
                                stateText: sheet.stateText(modelData.state)
                                failed: modelData.state === "failed"
                                onToggled: sheet.toggle(key)
                            }
                        }
                    }

                    KitSection {
                        look: sheet.look
                        visible: sheet.view.models.length > 0
                        text: qsTr("Models")
                    }
                    KitGroup {
                        look: sheet.look
                        visible: sheet.view.models.length > 0
                        Repeater {
                            model: sheet.view.models
                            GetReadyRow {
                                id: modelRow
                                required property var modelData
                                readonly property string key: "model:" + modelData.name
                                readonly property bool hasHostOffer: modelData.fetchOffers !== undefined && modelData.fetchOffers.length > 0
                                objectName: "getReadyModel-" + modelData.name
                                look: sheet.look
                                glyph: modelData.choice === "disk" ? "check" : hasHostOffer && modelData.fetchOn !== "" ? "server" : "download"
                                title: modelData.name
                                trailing: modelData.choice === "disk" ? qsTr("on disk") : hasHostOffer && modelData.fetchOn !== "" ? qsTr("on %1").arg(modelData.fetchOn) : modelData.partial === true && modelData.partialText !== "" ? modelData.partialText : modelData.size
                                subtitle: [modelData.license, modelData.typeFrom].filter(t => t !== "").join(" · ")
                                more: qsTr("From: %1").arg(modelData.host) + "\n"
                                      + (modelData.license !== "" ? qsTr("Licence: %1").arg(modelData.license) + "\n" : "")
                                      + qsTr("Into: %1").arg(modelData.folder)
                                open: sheet.expanded[key] === true
                                running: modelData.state === "running" || modelData.state === "reading"
                                fraction: modelData.fraction
                                stateText: modelData.state === "reading" ? qsTr("Reading your file…") + (modelData.fraction >= 0 ? " " + Math.round(modelData.fraction * 100) + "%" : "")
                                           : modelData.state === "running" && modelData.fraction >= 0 ? Math.round(modelData.fraction * 100) + "%"
                                           : modelData.paused === true ? qsTr("Paused")
                                           : sheet.stateText(modelData.state)
                                failed: modelData.state === "failed" || modelData.error !== ""
                                error: failed ? modelData.detail : ""
                                onToggled: sheet.toggle(key)
                                choice: modelData.choice
                                useLine: modelData.use && modelData.use.file ? qsTr("You have %1 (%2).").arg(modelData.use.file).arg(modelData.use.same) : ""
                                downloadText: modelData.sizeKnown ? qsTr("Download %1").arg(modelData.size) : qsTr("Download")
                                choiceLocked: sheet.view.busy === true
                                onChoiceMoved: useDisk => sheet.sheetModel.setChoice(modelData.hash, useDisk)
                                hostNames: hasHostOffer ? modelData.fetchOffers.map(offer => offer.host) : []
                                hostChosen: hasHostOffer ? modelData.fetchOn : ""
                                hostLine: hasHostOffer ? (modelData.fetchOffers.find(offer => offer.host === modelData.fetchOn) || modelData.fetchOffers[0]).line : ""
                                hostPinned: hasHostOffer && modelData.fetchPinned === true
                                hostRequired: hasHostOffer && modelData.hostOnly === true
                                hostLocked: sheet.view.busy === true || sheet.sheetModel.phase !== "review"
                                onHostMoved: host => sheet.sheetModel.setFetchHost(modelData.hash, host)
                                canDeletePartial: modelData.partial === true && !running
                                deleteTip: qsTr("Delete the partial download (%1)").arg(modelData.partialSize)
                                onDeletePartialRequested: sheet.sheetModel.deletePartial(modelData.hash)
                            }
                        }
                    }
                    // Models only another branch of a Switch needs (#594): they block nothing, so each waits for its own "Download".
                    KitSection {
                        look: sheet.look
                        visible: sheet.view.optionalModels.length > 0
                        text: qsTr("Only if another branch is chosen")
                    }
                    KitGroup {
                        look: sheet.look
                        visible: sheet.view.optionalModels.length > 0
                        Repeater {
                            model: sheet.view.optionalModels
                            GetReadyRow {
                                required property var modelData
                                readonly property string key: "optional:" + modelData.name
                                objectName: "getReadyOptional-" + modelData.name
                                look: sheet.look
                                glyph: modelData.on ? "download" : "box"
                                title: modelData.name
                                trailing: modelData.size
                                subtitle: modelData.license
                                more: qsTr("From: %1").arg(modelData.host) + "\n" + qsTr("Into: %1").arg(modelData.folder)
                                open: sheet.expanded[key] === true
                                running: modelData.state === "running"
                                fraction: modelData.fraction
                                stateText: modelData.state === "running" && modelData.fraction >= 0 ? Math.round(modelData.fraction * 100) + "%"
                                           : modelData.on ? sheet.stateText(modelData.state) : ""
                                failed: modelData.state === "failed"
                                error: failed ? modelData.detail : ""
                                onToggled: sheet.toggle(key)
                                choice: modelData.on ? "download" : "disk"
                                useLine: qsTr("Used only if a Switch takes its other branch.")
                                firstText: qsTr("Not now")
                                choiceName: qsTr("Download or not now: %1").arg(modelData.name)
                                downloadText: modelData.sizeKnown ? qsTr("Download %1").arg(modelData.size) : qsTr("Download")
                                choiceLocked: sheet.phase !== "review"
                                onChoiceMoved: first => sheet.sheetModel.setOptional(modelData.hash, !first)
                            }
                        }
                    }
                }
            }

            // Where models go (8.9), a group of its own that stays in view: the folder, the room in it against the download, and the way
            // to change it right beside them.
            Column {
                Layout.fillWidth: true
                Layout.leftMargin: 4 * sheet.look.unit
                Layout.rightMargin: 4 * sheet.look.unit
                visible: sheet.view.hasDownloads
            KitSection {
                look: sheet.look
                visible: sheet.view.hasDownloads
                text: qsTr("Destination")
            }
            KitGroup {
                look: sheet.look
                visible: sheet.view.hasDownloads
                KitRow {
                    id: destination
                    objectName: "getReadyDestination"
                    look: sheet.look
                    label: qsTr("Download models to")
                    hint: [sheet.view.destinationTitle, sheet.view.freeText,
                           sheet.view.sizeText !== "" ? qsTr("needs %1").arg(sheet.view.sizeText) : ""].filter(t => t !== "").join(" · ")
                    HoverHandler { id: destinationHover }
                    ToolTip.visible: destinationHover.hovered && sheet.view.destination !== ""
                    ToolTip.delay: sheet.look.tooltipDelay
                    ToolTip.text: sheet.view.destination
                    KitChip {
                        id: change
                        objectName: "getReadyChange"
                        look: sheet.look
                        visible: sheet.phase === "review"
                        text: qsTr("Change model folder…")
                        onTapped: {
                            const at = change.mapToItem(Overlay.overlay, 0, change.height)
                            destinationMenu.wantX = at.x
                            destinationMenu.wantY = at.y
                            destinationMenu.anchorHeight = change.height
                            destinationMenu.open()
                        }
                    }
                }
            }
            }

            // What is wrong, what happened, the pack's question and the warning: quiet lines above the answers.
            ColumnLayout {
                Layout.fillWidth: true
                Layout.leftMargin: 6 * sheet.look.unit
                Layout.rightMargin: 6 * sheet.look.unit
                Layout.topMargin: sheet.look.unit
                spacing: 2 * sheet.look.unit
                Text {
                    textFormat: Text.PlainText
                    objectName: "getReadyLowSpace"
                    visible: sheet.view.hasDownloads && sheet.view.lowSpace
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    color: sheet.look.error
                    font.pixelSize: sheet.look.textSize
                    text: qsTr("There is not enough free space in that folder for the download. Change it to another folder before you go on.")
                }
                Repeater {
                    model: sheet.view.problems
                    Text {
                        textFormat: Text.PlainText
                        required property string modelData
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        color: sheet.look.label
                        font.pixelSize: sheet.look.labelSize
                        text: modelData
                    }
                }
                // A pack fetched after the yes declares access the list could not show: asked once, for that row alone.
                ColumnLayout {
                    objectName: "getReadyQuestion"
                    visible: sheet.view.question.text !== undefined
                    Layout.fillWidth: true
                    Text {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        color: sheet.look.text
                        font.bold: true
                        font.pixelSize: sheet.look.textSize
                        text: sheet.view.question.text ?? ""
                    }
                    RowLayout {
                        spacing: 2 * sheet.look.unit
                        KitChip {
                            objectName: "getReadySkip"
                            look: sheet.look
                            text: qsTr("Skip")
                            onTapped: sheet.sheetModel.answer(false)
                        }
                        KitChip {
                            objectName: "getReadyAllow"
                            look: sheet.look
                            text: qsTr("Allow")
                            onTapped: sheet.sheetModel.answer(true)
                        }
                    }
                }
                RowLayout {
                    Layout.fillWidth: true
                    visible: sheet.view.message !== ""
                    spacing: sheet.look.unit
                    Text {
                        textFormat: Text.PlainText
                        id: readyMessage
                        objectName: "getReadyMessage"
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        color: sheet.view.ok || sheet.view.stopped ? sheet.look.text : sheet.look.error
                        font.pixelSize: sheet.look.textSize
                        text: sheet.view.message + (sheet.phase !== "finished" || sheet.view.ok || sheet.view.stopped || sheet.view.retry.length === 0 ? "" : " " + qsTr("Not done: %1. Try again; it lists only what is left.").arg(sheet.view.retry.join(", ")))
                    }
                    KitCopyButton {
                        objectName: "getReadyMessageCopy"
                        visible: !sheet.view.ok && !sheet.view.stopped // only a message that is an error
                        look: sheet.look
                        Layout.alignment: Qt.AlignTop
                        copyText: readyMessage.text
                    }
                }
                // The pack warning, a quiet note by the yes it is about.
                RowLayout {
                    objectName: "getReadyWarning"
                    visible: sheet.view.packs.length > 0
                    Layout.fillWidth: true
                    spacing: 2 * sheet.look.unit
                    Glyph {
                        look: sheet.look
                        name: "triangle-alert"
                        color: sheet.look.label
                        Layout.alignment: Qt.AlignTop
                    }
                    Text {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        color: sheet.look.label
                        font.pixelSize: sheet.look.labelSize
                        text: qsTr("A pack's nodes run in a sandbox, with only what each pack declares below. Nothing is installed, trusted, set up or downloaded until you say yes here.")
                    }
                }
            }

            // The answers (KitDialogButtons): Cancel (Stop while it runs) or Close first, the one primary last at the end (D9).
            KitDialogButtons {
                Layout.margins: 4 * sheet.look.unit
                KitChip {
                    id: cancel
                    objectName: "getReadyCancel"
                    dialogRole: "cancel"
                    look: sheet.look
                    bordered: true
                    visible: sheet.phase !== "finished"
                    text: sheet.phase === "running" ? qsTr("Stop") : qsTr("Cancel")
                    onTapped: sheet.sheetModel.cancel()
                }
                KitChip {
                    id: close
                    objectName: "getReadyClose"
                    dialogRole: "cancel"
                    look: sheet.look
                    bordered: true
                    visible: sheet.phase === "finished"
                    text: qsTr("Close")
                    onTapped: sheet.sheetModel.close()
                }
                KitChip {
                    objectName: "getReadyAgain"
                    look: sheet.look
                    bordered: true
                    visible: sheet.phase === "finished" && !sheet.view.ok
                    text: sheet.view.resumes === true ? qsTr("Resume") : qsTr("Try again")
                    onTapped: sheet.sheetModel.show()
                }
                KitChip {
                    id: install
                    objectName: "getReadyAll"
                    look: sheet.look
                    primary: true
                    visible: sheet.phase === "review" && !sheet.view.empty
                    enabled: !sheet.view.lowSpace
                    text: sheet.view.primary ?? qsTr("Install")
                    onTapped: sheet.sheetModel.start()
                }
            }
        }
    }
}
