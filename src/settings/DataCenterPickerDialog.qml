pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"
import "../kit/KitKeys.js" as KitKeys

// The RunPod data center picker (spec 8.12; docs/ui-ergonomics.md 2026-11-29): RunPod's data centers as a list to search, one chosen,
// each with its region, whether it holds network volumes and the stock of the GPUs chosen. "Any data center" is the first row for a pod and
// sends no dataCenterIds; for a network volume (`volumeOnly`: one is set or being made) there is no Any and only data centers that hold
// volumes are listed. Everything is RunPodModel.dcPicker (settings/runpod_dc_picker.h): this only shows it. OK writes the id to the
// instance's `datacenter` through `accepted` (one settings write); Cancel and Escape leave it as it was.
//
// A Slate KitPanel like the GPU picker (GpuPickerDialog.qml), modal. It opens with the focus in the search, which filters as you type;
// Down goes into the list, where Up and Down move and Space or Enter chooses; Up on the first row goes back to the search. Enter is OK, Escape
// clears a search first, then cancels. Refresh asks RunPod again for the stock without closing the dialog.
Popup {
    id: dialog
    objectName: "runpodDcPicker"
    required property RunPodModel runpod
    readonly property RunPodDataCenterPicker picker: runpod.dcPicker
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    property string instanceName
    property bool volumeOnly: false
    signal accepted(string instanceName, string dataCenter)

    closePolicy: Popup.NoAutoClose
    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 0
    width: Math.min((Overlay.overlay ? Overlay.overlay.width : 1040) - 12 * u, 150 * u)
    exit: null
    Overlay.modal: Rectangle { color: App.theme.look.scrim }
    background: Item {
        Shadow { target: box; level: 3; look: dialog.look }
        Item { id: box; anchors.fill: parent }
    }

    property Item opener: null
    function openFor(name, forVolume) {
        instanceName = name
        volumeOnly = forVolume
        runpod.openDataCenterPicker(name, forVolume)
        open()
    }
    onAboutToShow: opener = parent ? parent.Window.activeFocusItem : null
    onOpened: search.focusField()
    onClosed: if (opener) opener.forceActiveFocus()
    function ok() {
        close()
        accepted(instanceName, picker.selected)
    }
    function cancel() { close() }

    contentItem: KitPanel {
        id: card
        objectName: "runpodDcPickerCard"
        look: dialog.look
        tone: "slate"
        clip: true
        implicitHeight: body.implicitHeight + 2
        focus: true
        Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab
        Keys.onEscapePressed: event => {
            event.accepted = true
            if (search.text !== "") {
                search.text = ""
                search.focusField()
            } else {
                dialog.cancel()
            }
        }
        Keys.onReturnPressed: event => KitKeys.press(event, () => dialog.ok())
        Keys.onEnterPressed: event => KitKeys.press(event, () => dialog.ok())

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
                title: dialog.volumeOnly ? qsTr("Choose the volume's data center") : qsTr("Choose a data center")
                subtitle: dialog.volumeOnly ? qsTr("A volume lives in one data center. Only data centers that hold volumes are listed.")
                                            : qsTr("Stock is for the GPUs you chose. A network volume fixes the data center.")
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.margins: 4 * dialog.u
                spacing: 2 * dialog.u
                RowLayout {
                    Layout.fillWidth: true
                    spacing: 2 * dialog.u
                    KitSearch {
                        id: search
                        objectName: "runpodDcSearch"
                        Layout.fillWidth: true
                        look: dialog.look
                        placeholder: qsTr("Search, such as EU or Texas")
                        onTextChanged: dialog.picker.search = text
                        onDown: list.enter()
                        onAccepted: dialog.ok()
                    }
                    KitChip {
                        objectName: "runpodDcRefresh"
                        look: dialog.look
                        round: true
                        glyph: "refresh-cw"
                        dimmed: dialog.runpod.dataCentersState === "loading"
                        tip: qsTr("Ask RunPod again for the data centers and their stock")
                        onTapped: if (!dimmed) dialog.runpod.refreshPicker(dialog.instanceName)
                    }
                }
                Text {
                    textFormat: Text.PlainText
                    objectName: "runpodDcStatus"
                    Layout.fillWidth: true
                    visible: text !== ""
                    wrapMode: Text.Wrap
                    text: dialog.runpod.dataCentersState === "loading" ? qsTr("Asking RunPod for the data centers…") : ""
                    color: dialog.look.label
                    font.pixelSize: dialog.look.labelSize
                }
                ListView {
                    id: list
                    objectName: "runpodDcList"
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.min(Math.max(count, 5) * 11 * dialog.u, 0.5 * (Overlay.overlay ? Overlay.overlay.height : 800))
                    clip: true
                    model: dialog.picker
                    activeFocusOnTab: true
                    keyNavigationEnabled: true
                    highlightFollowsCurrentItem: false
                    boundsBehavior: Flickable.StopAtBounds
                    ScrollBar.vertical: FugueScrollBar { look: dialog.look }
                    Accessible.role: Accessible.List
                    Accessible.name: qsTr("RunPod's data centers")
                    function enter() {
                        if (count === 0)
                            return
                        currentIndex = Math.max(0, currentIndex)
                        forceActiveFocus(Qt.TabFocusReason)
                    }
                    Keys.onSpacePressed: event => KitKeys.press(event, () => {
                        if (currentItem)
                            dialog.picker.select((currentItem as DcRow).dcId)
                    })
                    Keys.onUpPressed: event => {
                        if (currentIndex <= 0) {
                            event.accepted = true
                            search.focusField()
                        } else {
                            event.accepted = false
                        }
                    }
                    delegate: DcRow {}
                    Text {
                        textFormat: Text.PlainText
                        anchors.centerIn: parent
                        visible: list.count === 0
                        text: dialog.runpod.dataCentersState === "loading" ? qsTr("Asking RunPod…")
                              : dialog.picker.total === 0 ? qsTr("RunPod lists no data center for this.") : qsTr("No data center matches the search.")
                        color: dialog.look.label
                        font.pixelSize: dialog.look.textSize
                    }
                }
                Text {
                    textFormat: Text.PlainText
                    objectName: "runpodDcCount"
                    Layout.fillWidth: true
                    text: qsTr("%1 of %2 data centers shown").arg(dialog.picker.count - (dialog.volumeOnly ? 0 : 1)).arg(dialog.picker.total)
                    visible: dialog.picker.search !== ""
                    color: dialog.look.label
                    font.pixelSize: dialog.look.labelSize
                }
            }

            KitDialogButtons {
                Layout.fillWidth: true
                Layout.margins: 4 * dialog.u
                Layout.topMargin: 0
                KitChip {
                    objectName: "runpodDcCancel"
                    dialogRole: "cancel"
                    look: dialog.look
                    bordered: true
                    text: qsTr("Cancel")
                    onTapped: dialog.cancel()
                }
                KitChip {
                    objectName: "runpodDcOk"
                    look: dialog.look
                    primary: true
                    text: qsTr("OK")
                    dimmed: dialog.volumeOnly && dialog.picker.selected === ""
                    tip: dimmed ? qsTr("Choose a data center for the volume") : ""
                    onTapped: if (!dimmed) dialog.ok()
                }
            }
        }
    }

    // A row: the name and id, the region and whether volumes live there, and the stock hint, coloured by how the chosen GPUs fare.
    component DcRow: Item {
        id: dcRow
        required property int index
        required property string dcId
        required property string name
        required property string region
        required property string stock
        required property string level
        required property string warning
        required property bool volumes
        required property bool selected
        width: ListView.view ? ListView.view.width : 0
        height: 11 * dialog.u
        Accessible.role: Accessible.RadioButton
        Accessible.name: dcId === "" ? name : name === "" ? qsTr("%1, %2").arg(dcId).arg(stock) : qsTr("%1, %2, %3").arg(dcId).arg(name).arg(stock)
        Accessible.checkable: true
        Accessible.checked: selected
        Rectangle {
            anchors { fill: parent; rightMargin: 2.5 * dialog.u }
            radius: dialog.look.smallCorner
            color: hover.hovered ? dialog.look.menuRow : "transparent"
            border.width: dcRow.ListView.isCurrentItem && dcRow.ListView.view.activeFocus && FocusInput.keyboard ? 2 : 0
            border.color: dialog.look.accent
        }
        RowLayout {
            anchors { fill: parent; leftMargin: 2 * dialog.u; rightMargin: 4.5 * dialog.u }
            spacing: 2 * dialog.u
            KitChip {
                Layout.preferredWidth: 6 * dialog.u
                Layout.preferredHeight: 6 * dialog.u
                look: dialog.look
                interactive: false
                round: true
                success: dcRow.selected
                glyph: dcRow.selected ? "check" : ""
            }
            Column {
                Layout.fillWidth: true
                Text {
                    textFormat: Text.PlainText
                    width: parent.width
                    text: dcRow.dcId === "" ? dcRow.name
                          : dcRow.name === "" ? (dcRow.region !== "" ? qsTr("%1, %2").arg(dcRow.dcId).arg(dcRow.region) : dcRow.dcId)
                          : dcRow.region !== "" ? qsTr("%1 · %2, %3").arg(dcRow.dcId).arg(dcRow.name).arg(dcRow.region)
                          : qsTr("%1 · %2").arg(dcRow.dcId).arg(dcRow.name)
                    elide: Text.ElideRight
                    color: dialog.look.text
                    font.pixelSize: dialog.look.textSize
                }
                Text {
                    textFormat: Text.PlainText
                    width: parent.width
                    text: dcRow.warning !== "" ? dcRow.warning : dcRow.stock
                    elide: Text.ElideRight
                    color: dcRow.warning !== "" || dcRow.level === "none" ? dialog.look.error : dialog.look.label
                    font.pixelSize: dialog.look.labelSize
                }
            }
            Text {
                textFormat: Text.PlainText
                visible: dcRow.volumes
                text: qsTr("Volumes")
                color: dialog.look.label
                font.pixelSize: dialog.look.labelSize
            }
        }
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        TapHandler {
            gesturePolicy: TapHandler.WithinBounds
            onTapped: {
                dcRow.ListView.view.currentIndex = dcRow.index
                dialog.picker.select(dcRow.dcId)
            }
            onDoubleTapped: dialog.ok()
        }
    }
}
