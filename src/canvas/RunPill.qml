pragma ComponentBehavior: Bound
import QtQuick
import Fugue
import "../kit"

// The run pill, top right of the canvas (docs/canvas-look.md 11): while a run of the window
// is waiting or going, a spinner, "Running", the node and its percent, and "1 of 3" when
// more are queued ("3 runs" when some belong to other tabs: runs of two tabs may go at once, one on this computer and one on a pod),
// and the run's clock ("Running Sampler 2 of 4 40% · 0:42"); after a run, its total ("Done in 1:23", "Failed after 0:31")
// and the count of its errors, kept until the next run starts. A click lists the errors with the
// path id of each node (spec 12.7: "an error panel with the node's path id"); a click on one
// selects the node it shows on.
Item {
    id: pill
    required property CanvasLook look
    required property CanvasRuns runs
    readonly property real u: look.unit
    // The widest the box may be (the room beside the run toolbar, FugueCanvas): a longer line is cut at its end, never run under the toolbar.
    property real maxWidth: Infinity
    // How wide the box would be with its whole line: FugueCanvas puts the pill under the toolbar when this is more than the room beside it.
    readonly property real naturalWidth: pillMark.width + row.spacing + pillText.implicitWidth + (pillCount.visible ? row.spacing + pillCount.implicitWidth : 0) + 6 * u
    readonly property int errorCount: runs.errors.length
    property bool listOpen: false
    function escaped(text) { return String(text).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;") } // lint:markup escape for the StyledText below

    // The run ended at a Pause or Choose Images (9.10): not busy, not failed, waiting for you. It says which node (#1129), or how many,
    // in the attention colour, and a click goes to the node (the next one on each click).
    readonly property bool waiting: !runs.busy && errorCount === 0 && runs.waitingCount > 0
    readonly property string waitingText: runs.waitingCount === 1 ? qsTr("Waiting for you: %1").arg(runs.waitingNodes[0].title)
                                                                  : qsTr("%n waiting for you", "", runs.waitingCount)
    // After a run the pill keeps its total until the next one starts (#792): "Done in 1:23", "Failed after 0:31".
    readonly property bool ended: !runs.busy && runs.clockLine !== ""
    // Edits after a run that end in a check's error: the error is the news, not the run's total.
    readonly property bool total: ended && (errorCount === 0 || runs.lastStatus !== "ok")
    visible: runs.busy || errorCount > 0 || waiting || ended
    width: box.width
    height: box.height + (list.visible ? list.height + u : 0)
    onErrorCountChanged: if (errorCount === 0) listOpen = false

    // A mapped node going (2.7): " 2 of 4", the item it is on.
    function itemText() {
        return runs.activeItems >= 2 && runs.activeItem >= 0 ? " " + qsTr("%1 of %2").arg(runs.activeItem + 1).arg(runs.activeItems) : ""
    }
    function percent(p) { return p >= 0 ? " " + Math.round(p * 100) + "%" : "" }

    Shadow {
        target: box
        level: 2
        look: pill.look
    }
    Rectangle {
        id: box
        objectName: "runPillBox"
        anchors.right: parent.right
        width: row.implicitWidth + 6 * pill.u
        height: 7 * pill.u
        radius: Math.min(pill.look.popupCorner, 14)
        color: pill.look.popup
        border.width: 1
        border.color: pill.errorCount > 0 && !pill.runs.busy ? pill.look.error : pill.waiting ? pill.look.attention : pill.look.hairline

        Row {
            id: row
            anchors.centerIn: parent
            spacing: 1.5 * pill.u
            Glyph {
                id: pillMark
                anchors.verticalCenter: parent.verticalCenter
                look: pill.look
                name: pill.runs.busy ? "loader-circle" : pill.waiting ? "pause" : pill.errorCount > 0 ? "triangle-alert" : "check"
                color: pill.runs.busy ? pill.look.accent : pill.waiting ? pill.look.attention : pill.errorCount > 0 ? pill.look.error : pill.look.label
                RotationAnimator on rotation {
                    running: pill.runs.running && !pill.runs.asking
                    // A stopped animator leaves the angle it reached: the warning that follows would stay tilted.
                    onRunningChanged: if (!running) pillMark.rotation = 0
                    loops: Animation.Infinite
                    from: 0
                    to: 360
                    duration: 900
                }
            }
            Text {
                id: pillText
                objectName: "runPillText"
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, Math.max(10 * pill.u, pill.maxWidth - 6 * pill.u - pillMark.width - row.spacing
                                                        - (pillCount.visible ? pillCount.implicitWidth + row.spacing : 0)))
                elide: Text.ElideRight
                // A question the run waits on comes first. Then the provider's own words while it says
                // what it does (an upload: "Sending 245 MB to RunPod… 40%").
                text: pill.runs.busy && pill.runs.asking ? qsTr("Waiting for your answer")
                      : pill.runs.running ? (pill.runs.activeMessage !== "" ? pill.runs.activeMessage + pill.percent(pill.runs.progress)
                                           : pill.runs.activeNode !== ""
                                           ? qsTr("Running %1").arg(pill.runs.activeNode) + pill.itemText() + pill.percent(pill.runs.progress)
                                           : qsTr("Running")) + (pill.runs.clockTime !== "" ? " · " + pill.runs.clockTime : "")
                      : pill.runs.busy ? qsTr("Waiting for the GPU")
                      : pill.waiting ? pill.waitingText
                      : pill.total ? pill.runs.clockLine + (pill.errorCount > 0 ? " · " + qsTr("%n errors", "", pill.errorCount) : "")
                      : qsTr("%n errors", "", pill.errorCount)
                textFormat: Text.PlainText
                color: pill.look.text
                font.pixelSize: pill.look.labelSize
                font.features: { "tnum": 1 }
            }
            Text {
                id: pillCount
                textFormat: Text.PlainText
                objectName: "runPillCount"
                visible: pill.runs.count > 1
                anchors.verticalCenter: parent.verticalCenter
                // One tab's runs (a batch) are "1 of 3"; runs of other tabs go beside them (a run on a pod beside one here), so the pill counts all.
                text: pill.runs.otherRuns > 0 ? qsTr("%n runs", "", pill.runs.count) : qsTr("1 of %1").arg(pill.runs.count)
                color: pill.look.label
                font.pixelSize: pill.look.labelSize
                font.features: { "tnum": 1 }
            }
        }
        MouseArea {
            anchors.fill: parent
            enabled: pill.errorCount > 0 || pill.waiting
            cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
            onClicked: pill.waiting ? pill.runs.goToWaiting() : pill.listOpen = !pill.listOpen
        }
    }

    // The error list: one row per error, the path id first.
    Rectangle {
        id: list
        objectName: "runErrors"
        visible: pill.listOpen && pill.errorCount > 0
        anchors.right: parent.right
        y: box.height + pill.u
        width: 90 * pill.u
        height: column.implicitHeight + 2 * pill.u
        radius: Math.min(pill.look.popupCorner, 14)
        color: pill.look.popup
        border.width: 1
        border.color: pill.look.hairline
        Column {
            id: column
            x: pill.u
            y: pill.u
            width: parent.width - 2 * pill.u
            Repeater {
                model: list.visible ? pill.runs.errors : []
                delegate: Rectangle {
                    id: entry
                    required property var modelData
                    readonly property CanvasLook look: pill.look // KitChip has a `pill` property of its own, so the button reads these
                    readonly property real u: pill.u
                    width: column.width
                    height: entryText.implicitHeight + 2 * pill.u
                    radius: pill.look.smallCorner
                    color: entryArea.containsMouse ? pill.look.errorChip : "transparent"
                    Rectangle {
                        width: 2
                        height: parent.height
                        color: pill.look.error
                    }
                    Text {
                        id: entryText
                        x: 2 * pill.u
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - 10 * pill.u
                        // A node's id and an error's message come from the workflow (a template's, the feed's) and from what a node read: escaped, so
                        // none of it is markup (StyledText would load an <img> it names).
                        text: "<b>" + pill.escaped(entry.modelData.node) + "</b> " + pill.escaped(entry.modelData.message) // lint:markup both strings escaped
                        textFormat: Text.StyledText // lint:markup the two strings above are escaped
                        wrapMode: Text.Wrap
                        maximumLineCount: 3
                        elide: Text.ElideRight
                        color: pill.look.text
                        font.pixelSize: pill.look.labelSize
                    }
                    MouseArea {
                        id: entryArea
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: pill.runs.showError(entry.modelData.shown)
                    }
                    KitCopyButton { // the row exists only while the list shows
                        objectName: "runErrorCopy"
                        x: entry.width - width - entry.u
                        y: entry.u
                        look: entry.look
                        copyText: entry.modelData.node + ": " + entry.modelData.message + (entry.modelData.hint ? " " + entry.modelData.hint : "")
                    }
                }
            }
        }
    }
}
