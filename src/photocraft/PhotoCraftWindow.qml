pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"
import "../apps"

// Fugue beside PhotoCraft (#847, docs/photocraft-panel.md): a compact window that runs the companion (`fugue-photocraft`) and shows what it
// says. Everything it shows is PhotoCraftPanel's (photocraft/photocraft_panel.h): the status line, the models, the fill's words, the last
// result. This file draws that and sends what the person does: Start PhotoCraft, Get ready, Generate (Enter in the prompt), Cancel (Escape).
//
// Made by `fugue photocraft` (main.cpp, alone: closing it ends the program) and by File > PhotoCraft panel… of the full window (Main.qml,
// kept, a transient child of it as Settings is). About 90u wide (360px at text size 12), fixed in width and as tall as its parts: a window of
// a fixed width floats in sway and Hyprland with no rule, and the panel is a strip to keep beside PhotoCraft. Its title is a fixed English one,
// "Fugue PhotoCraft", for a window rule (the app id is one for every window of the program).
//
// Keys (the main window's shortcuts are not active here, as in Settings: `ownKeys`): Enter in the prompt generates, Shift+Enter is a new
// line; Escape cancels a fill that is going and otherwise does nothing, it never closes the window; Ctrl+W closes it, Ctrl+Q quits.
ApplicationWindow {
    id: win
    objectName: "photoCraftWindow"

    readonly property PhotoCraftPanel panel: App.photoCraft
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    property bool ownKeys: true // no shortcut of another window fires here (modal_guard.h)

    readonly property real availableHeight: Screen.desktopAvailableHeight > 0 ? Screen.desktopAvailableHeight : 900
    width: Math.round(90 * u)
    minimumWidth: width
    maximumWidth: width
    minimumHeight: Math.round(50 * u)
    height: Math.min(availableHeight, Math.max(minimumHeight, Math.ceil(content.implicitHeight + 2 * pad)))
    readonly property real pad: 3 * u

    title: "Fugue PhotoCraft"
    color: roundedCard ? "transparent" : App.theme.background
    font.pixelSize: App.theme.textSize
    visible: true

    Material.theme: App.theme.light ? Material.Light : Material.Dark
    Material.accent: App.theme.accent
    Material.background: App.theme.background
    Material.foreground: App.theme.foreground

    readonly property bool roundedCard: GraphicsInfo.api !== GraphicsInfo.Software && look.params.areaLayout !== "panes"
    readonly property real cardRadius: roundedCard ? Math.min(look.params.cornerCard * u, 0.25 * Math.min(width, height)) : 0

    KitOverlayMirror { window: win }
    ToolTipStyle { look: win.look; windowWidth: win.width }

    // The poll runs only while the window is on screen.
    readonly property bool shown: visible && visibility !== Window.Minimized
    onShownChanged: if (win.panel) win.panel.active = win.shown
    Component.onCompleted: {
        if (win.panel)
            win.panel.active = win.shown
        Qt.callLater(prompt.focusEdit)
    }

    readonly property string phase: win.panel ? win.panel.phase : "checking"
    readonly property bool problemPhase: phase === "unavailable" || phase === "not-running" || phase === "starting"

    Rectangle {
        anchors.fill: parent
        radius: win.cardRadius
        color: App.theme.background
    }

    FocusScope {
        id: keys
        anchors.fill: parent
        focus: true
        Keys.onEscapePressed: event => {
            // Cancel a fill that is going, and nothing else: Escape never closes this window.
            if (win.panel && win.panel.running) {
                win.panel.cancel()
                event.accepted = true
            } else {
                event.accepted = true
            }
        }
        Keys.onPressed: event => {
            if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_W) {
                win.close()
            } else if (event.modifiers === Qt.ControlModifier && event.key === Qt.Key_Q) {
                App.commands.trigger("app.quit")
            } else {
                return
            }
            event.accepted = true
        }

        ColumnLayout {
            id: content
            x: win.pad
            y: win.pad
            width: parent.width - 2 * win.pad
            spacing: 2 * win.u
            LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
            LayoutMirroring.childrenInherit: true

            // 1. The status line, or the reason there is none, and Start PhotoCraft.
            KitNotice {
                id: problem
                objectName: "photoCraftProblem"
                Layout.fillWidth: true
                visible: win.problemPhase
                look: win.look
                tone: win.phase === "unavailable" ? "attention" : "info"
                title: win.panel ? win.panel.statusLine : ""
                body: win.panel ? win.panel.statusHint : ""
                dismissible: false
                copyText: win.phase === "unavailable" && win.panel ? win.panel.statusLine : ""
                // Only while PhotoCraft can be started: an empty slot takes no room from the words.
                actions: win.panel !== null && win.panel.canStart ? startButton : null
            }
            Component {
                id: startButton
                ViewButton {
                    objectName: "photoCraftStart"
                    look: win.look
                    enabled: win.panel !== null && !win.panel.starting
                    primary: true
                    glyph: "play"
                    text: win.panel && win.panel.starting ? qsTr("Starting…") : qsTr("Start PhotoCraft")
                    tip: qsTr("Start PhotoCraft with its control channel on, for Fugue")
                    onTapped: win.panel.start()
                }
            }
            Text {
                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                objectName: "photoCraftStatus"
                Layout.fillWidth: true
                visible: !win.problemPhase
                text: win.panel ? win.panel.statusLine : ""
                color: win.look.text
                font.pixelSize: win.look.textSize
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }

            // 2. The models of the fill and Get ready.
            RowLayout {
                id: models
                objectName: "photoCraftModels"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.modelsKind !== "unknown"
                spacing: 2 * win.u
                Glyph {
                    look: win.look
                    name: win.panel && win.panel.modelsKind === "ready" ? "check" : win.panel && win.panel.modelsKind === "downloading" ? "download" : "triangle-alert"
                    color: win.panel && win.panel.modelsKind === "ready" ? win.look.label : win.panel && win.panel.modelsKind === "broken" ? win.look.error : win.look.text
                    Layout.alignment: Qt.AlignTop
                }
                Text {
                    horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                    objectName: "photoCraftModelsText"
                    Layout.fillWidth: true
                    text: win.panel ? win.panel.modelsText : ""
                    color: win.panel && win.panel.modelsKind === "broken" ? win.look.error : win.look.label
                    font.pixelSize: win.look.labelSize
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                }
                ViewButton {
                    objectName: "photoCraftGetReady"
                    look: win.look
                    compact: true
                    Layout.alignment: Qt.AlignTop
                    visible: win.panel !== null && win.panel.canGetReady
                    glyph: "download"
                    text: qsTr("Get ready")
                    tip: qsTr("Download the models Generative fill needs")
                    onTapped: win.panel.getReady()
                }
            }

            // 3. The prompt, the seed and Generate.
            Text {
                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                Layout.fillWidth: true
                text: qsTr("What to put in the selection")
                color: win.look.label
                font.pixelSize: win.look.labelSize
                textFormat: Text.PlainText
            }
            AppTextArea {
                id: prompt
                objectName: "photoCraftPrompt"
                Layout.fillWidth: true
                look: win.look
                label: qsTr("Prompt")
                minLines: 3
                enterAccepts: true
                enabled: win.panel !== null && !win.panel.running
                opacity: enabled ? 1 : 0.6
                text: win.panel ? win.panel.prompt : ""
                onEdited: value => { if (win.panel) win.panel.prompt = value }
                onAccepted: win.generate()
            }
            Text {
                horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                Layout.fillWidth: true
                text: qsTr("Seed")
                color: win.look.label
                font.pixelSize: win.look.labelSize
                textFormat: Text.PlainText
            }
            PhotoCraftSeed {
                objectName: "photoCraftSeedRow"
                Layout.fillWidth: true
                panel: win.panel
                look: win.look
            }
            RowLayout {
                id: generateRow
                Layout.fillWidth: true
                visible: win.panel !== null && !win.panel.running
                spacing: 2 * win.u
                Text {
                    horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                    objectName: "photoCraftBlocker"
                    Layout.fillWidth: true
                    visible: win.panel !== null && !win.panel.canGenerate
                    text: win.panel ? win.panel.blocker : ""
                    color: win.look.label
                    font.pixelSize: win.look.labelSize
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                }
                Item { Layout.fillWidth: true; visible: win.panel !== null && win.panel.canGenerate }
                ViewButton {
                    objectName: "photoCraftGenerate"
                    look: win.look
                    // The surface's one primary follows the state: Start PhotoCraft while PhotoCraft is not running, Generate once it can go.
                    primary: win.panel !== null && win.panel.canGenerate
                    enabled: win.panel !== null && win.panel.canGenerate
                    text: qsTr("Generate")
                    tip: win.panel && win.panel.canGenerate ? qsTr("Fill the selection in PhotoCraft (Enter)") : (win.panel ? win.panel.blocker : "")
                    onTapped: win.generate()
                }
            }

            // 4. A fill is going: the state in words, the newest preview frame, Cancel.
            RowLayout {
                id: runRow
                objectName: "photoCraftRun"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.running
                spacing: 3 * win.u
                Rectangle {
                    Layout.preferredWidth: 24 * win.u
                    Layout.preferredHeight: 24 * win.u
                    radius: win.look.params.cornerWell * win.u
                    color: "transparent"
                    KitWell { look: win.look }
                    Image {
                        objectName: "photoCraftPreview"
                        anchors { fill: parent; margins: win.u }
                        source: win.panel ? win.panel.preview : ""
                        fillMode: Image.PreserveAspectFit
                        cache: false
                        asynchronous: true
                        mirror: false
                        visible: status === Image.Ready
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 2 * win.u
                    Text {
                        horizontalAlignment: Text.AlignLeft // mirrored right to left with the window
                        objectName: "photoCraftRunWords"
                        Layout.fillWidth: true
                        text: win.panel ? win.panel.runWords : ""
                        color: win.look.text
                        font.pixelSize: win.look.textSize
                        font.features: { "tnum": 1 }
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                        Accessible.role: Accessible.StaticText
                        Accessible.name: text
                    }
                    KitProgress {
                        objectName: "photoCraftProgress"
                        Layout.fillWidth: true
                        look: win.look
                        indeterminate: win.panel !== null && win.panel.progress < 0
                        value: win.panel && win.panel.progress >= 0 ? win.panel.progress : 0
                        text: qsTr("Progress")
                    }
                    ViewButton {
                        objectName: "photoCraftCancel"
                        look: win.look
                        danger: true
                        enabled: win.panel !== null && !win.panel.cancelling
                        text: qsTr("Cancel")
                        tip: qsTr("Stop the fill and leave the picture as it was (Escape)")
                        onTapped: win.panel.cancel()
                    }
                }
            }
            KitNotice {
                objectName: "photoCraftBadLine"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.running && win.panel.problem !== ""
                look: win.look
                tone: "attention"
                title: qsTr("The companion said something Fugue cannot read.")
                body: win.panel ? win.panel.problem : ""
                dismissible: false
                copyText: win.panel ? win.panel.problem : ""
            }

            // 5. The last result.
            KitNotice {
                id: result
                objectName: "photoCraftResult"
                Layout.fillWidth: true
                visible: win.panel !== null && win.panel.resultKind !== ""
                look: win.look
                tone: win.panel ? (win.panel.resultKind === "done" ? "success" : win.panel.resultKind === "failed" ? "error" : "neutral") : "neutral"
                title: win.panel ? win.panel.resultText : ""
                dismissible: false
                copyText: win.panel && win.panel.resultKind === "failed" ? win.panel.resultText : ""
                actions: win.panel !== null && win.panel.savedTo !== "" ? showFile : null
            }
            Component {
                id: showFile
                ViewButton {
                    objectName: "photoCraftShowFile"
                    look: win.look
                    compact: true
                    glyph: "folder"
                    text: qsTr("Show file")
                    tip: win.panel ? win.panel.savedTo : ""
                    onTapped: win.panel.showSavedFile()
                }
            }

            // What Fugue's own store says (a download that failed, a notice the main window would show in its banner).
            KitNotice {
                objectName: "photoCraftNotice"
                Layout.fillWidth: true
                visible: App.workflows.notice.length > 0
                look: win.look
                tone: "neutral"
                title: App.workflows.notice
                copyText: App.workflows.notice
                onDismissed: App.workflows.dismissNotice()
            }
        }
    }

    function generate() {
        if (win.panel && win.panel.canGenerate)
            win.panel.generate()
    }
    // The prompt has the keyboard when the window comes up.
    onVisibleChanged: if (visible) Qt.callLater(prompt.focusEdit)
}
