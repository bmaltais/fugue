pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"

// The RunPod pod's log (spec 8.12; docs/ui-ergonomics.md 2026-11-29 "RunPod log"): what Fugue and RunPod say while the pod boots, so a
// slow start can be watched. Everything is RunPodModel (logLines, logState, logProblem); opening it starts the pod's stream and closing it
// ends it, so nothing is read while nobody looks. A Slate KitPanel like the GPU picker (GpuPickerDialog.qml), modal, one list in a recessed
// well: a dim time and source then the line, in a monospace face, as plain text (a pod's line is never markup). It follows the end of the
// log until the person scrolls up; "Back to the end" (or End) follows again. Copy all puts every line on the clipboard as text. Keys: the
// focus starts in the list; Up, Down, PageUp, PageDown, Home and End scroll it; Tab reaches Copy all and Close; Escape closes.
Popup {
    id: dialog
    objectName: "podLogDialog"
    required property RunPodModel runpod
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    readonly property RunPodLogModel lines: runpod.logLines
    readonly property string state: runpod.logState
    property string instanceName
    property bool following: true // the view stays at the end as lines arrive, until the person scrolls up

    closePolicy: Popup.NoAutoClose
    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 0
    width: Math.min((Overlay.overlay ? Overlay.overlay.width : 1040) - 12 * u, 190 * u)
    exit: null
    Overlay.modal: Rectangle { color: App.theme.look.scrim }
    background: Item {
        Shadow { target: box; level: 3; look: dialog.look }
        Item { id: box; anchors.fill: parent }
    }

    property Item opener: null
    function openFor(name) {
        instanceName = name
        following = true
        runpod.openLog(name)
        open()
    }
    onAboutToShow: opener = parent ? parent.Window.activeFocusItem : null
    onOpened: list.forceActiveFocus(Qt.TabFocusReason)
    onClosed: {
        runpod.closeLog()
        if (opener)
            opener.forceActiveFocus()
    }

    // What the state means, as one sentence.
    // The pod says nothing while it pulls the image, so a stream with no line yet says that is normal.
    readonly property string quietText: qsTr("Waiting for the pod's first line. RunPod says nothing while it pulls the image, which can take minutes; that is normal.")
    readonly property string stateText: state === "pending" ? qsTr("Waiting for RunPod to create the pod…")
                                      : state === "connecting" ? (lines.podCount === 0 ? quietText : qsTr("Connecting to the pod's log…"))
                                      : state === "streaming" ? (lines.podCount === 0 ? quietText : qsTr("Reading the pod's log live."))
                                      : state === "waiting" ? runpod.logProblem
                                      : state === "refused" ? runpod.logProblem
                                      : state === "ended" ? qsTr("The pod has ended; this is what was read.") : ""
    // What the empty pane says instead of nothing.
    readonly property string emptyText: state === "refused" || state === "waiting" ? runpod.logProblem
                                      : state === "ended" ? qsTr("The pod has ended, and no line came.")
                                      : state === "pending" ? qsTr("Waiting for RunPod to give the pod. Its first line comes after that.")
                                      : quietText

    function sourceName(source) {
        return source === "fugue" ? qsTr("Fugue") : source === "system" ? qsTr("RunPod") : qsTr("Container")
    }
    function scrolled() { following = list.contentY + list.height >= list.contentHeight - 2 }
    function followEnd() { if (following) list.positionViewAtEnd() } // deferred: the person may scroll up before it runs
    function toEnd() {
        following = true
        list.positionViewAtEnd()
    }

    contentItem: KitPanel {
        id: card
        objectName: "podLogCard"
        look: dialog.look
        tone: "slate"
        clip: true
        implicitHeight: body.implicitHeight + 2
        focus: true
        Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab
        Keys.onEscapePressed: event => { event.accepted = true; dialog.close() }

        ColumnLayout {
            id: body
            anchors { fill: parent; margins: 1 }
            spacing: 0
            LayoutMirroring.enabled: dialog.rightToLeft
            LayoutMirroring.childrenInherit: true

            KitHero {
                Layout.fillWidth: true
                look: dialog.look
                tone: card.tone
                title: qsTr("Pod log")
                subtitle: qsTr("What Fugue and RunPod say while the pod boots. It is read only while this is open.")
            }

            Item {
                Layout.fillWidth: true
                Layout.margins: 4 * dialog.u
                Layout.preferredHeight: Math.min(70 * dialog.u, 0.55 * (Overlay.overlay ? Overlay.overlay.height : 800))
                KitWell { look: dialog.look }
                TextMetrics {
                    id: stamp
                    font: mono.font
                    text: "00:00:00  Container "
                }
                Text { textFormat: Text.PlainText; id: mono; visible: false; font.family: "monospace"; font.pixelSize: dialog.look.labelSize }
                ListView {
                    id: list
                    objectName: "podLogList"
                    anchors { fill: parent; margins: 2 * dialog.u }
                    model: dialog.lines
                    clip: true
                    activeFocusOnTab: true
                    boundsBehavior: Flickable.StopAtBounds
                    cacheBuffer: 400
                    ScrollBar.vertical: FugueScrollBar { id: bar; look: dialog.look }
                    Accessible.role: Accessible.List
                    Accessible.name: qsTr("Pod log")
                    onCountChanged: if (dialog.following) Qt.callLater(dialog.followEnd)
                    onMovingChanged: if (!moving) dialog.scrolled()
                    Connections {
                        target: bar
                        function onPressedChanged() { if (!bar.pressed) dialog.scrolled() }
                    }
                    Keys.onPressed: event => {
                        const line = 6 * dialog.u
                        const page = Math.max(line, list.height - 2 * line)
                        const to = event.key === Qt.Key_Up ? -line : event.key === Qt.Key_Down ? line
                                 : event.key === Qt.Key_PageUp ? -page : event.key === Qt.Key_PageDown ? page : 0
                        if (to !== 0) {
                            list.contentY = Math.max(0, Math.min(list.contentHeight - list.height, list.contentY + to))
                            dialog.scrolled()
                        } else if (event.key === Qt.Key_End) {
                            dialog.toEnd()
                        } else if (event.key === Qt.Key_Home) {
                            list.positionViewAtBeginning()
                            dialog.following = false
                        } else {
                            return
                        }
                        event.accepted = true
                    }
                    delegate: Row {
                        id: entry
                        required property string time
                        required property string source
                        required property string text
                        width: ListView.view ? ListView.view.width - (bar.visible ? bar.breadth : 0) : 0
                        spacing: 2 * dialog.u
                        Text {
                            id: tag
                            width: stamp.width
                            text: entry.time + "  " + dialog.sourceName(entry.source)
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                            color: dialog.look.label
                            font.family: "monospace"
                            font.pixelSize: dialog.look.labelSize
                        }
                        Text {
                            width: entry.width - tag.width - entry.spacing
                            text: entry.text
                            wrapMode: Text.Wrap
                            textFormat: Text.PlainText
                            color: dialog.look.text
                            font.family: "monospace"
                            font.pixelSize: dialog.look.labelSize
                        }
                    }
                    Text {
                        textFormat: Text.PlainText
                        objectName: "podLogEmpty"
                        anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter; margins: 4 * dialog.u }
                        visible: list.count === 0
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: dialog.emptyText
                        color: dialog.look.label
                        font.pixelSize: dialog.look.textSize
                    }
                }
                KitChip {
                    objectName: "podLogToEnd"
                    anchors { right: parent.right; bottom: parent.bottom; margins: 4 * dialog.u }
                    look: dialog.look
                    visible: !dialog.following && list.count > 0
                    bordered: true
                    glyph: "arrow-down"
                    text: qsTr("Back to the end")
                    onTapped: { dialog.toEnd(); list.forceActiveFocus() }
                }
            }

            Text {
                textFormat: Text.PlainText
                objectName: "podLogState"
                Layout.fillWidth: true
                Layout.leftMargin: 4 * dialog.u
                Layout.rightMargin: 4 * dialog.u
                text: dialog.stateText
                wrapMode: Text.Wrap
                color: dialog.state === "refused" ? dialog.look.error : dialog.look.label
                font.pixelSize: dialog.look.labelSize
            }

            KitDialogButtons {
                Layout.fillWidth: true
                Layout.margins: 4 * dialog.u
                KitChip {
                    id: copy
                    objectName: "podLogCopy"
                    property bool copied: false
                    dialogRole: "extra"
                    look: dialog.look
                    glyph: copied ? "check" : "copy"
                    text: copied ? qsTr("Copied") : qsTr("Copy all")
                    tip: qsTr("Put every line on the clipboard as plain text")
                    dimmed: dialog.lines.count === 0
                    onTapped: {
                        if (dimmed)
                            return
                        App.copyText(dialog.lines.plainText())
                        copied = true
                        reset.restart()
                    }
                    Timer { id: reset; interval: copy.look.params.durCopied; onTriggered: copy.copied = false }
                }
                KitChip {
                    objectName: "podLogClose"
                    look: dialog.look
                    primary: true
                    text: qsTr("Close")
                    onTapped: dialog.close()
                }
            }
        }
    }
}
