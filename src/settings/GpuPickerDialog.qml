pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "../canvas"
import "../kit"
import "../kit/KitKeys.js" as KitKeys

// The RunPod GPU picker (spec 8.12; docs/ui-ergonomics.md 2026-11-29): RunPod's whole catalog as a table to search, filter and sort,
// and the GPUs chosen from it as an ordered list beside it, the first tried first. Everything is RunPodModel.picker
// (settings/runpod_gpu_picker.h): this only shows it. OK writes the choice to the instance's `gpus` (one settings write, through
// `accepted`); Cancel and Escape leave it as it was.
//
// A Slate KitPanel (Settings), modal, sized for a table. Keys: it opens with the focus in the search, which filters as you type; Down
// goes into the table, where Up and Down move, Space ticks or unticks the row, and Up on the first row goes back to the search. In the
// order list Up and Down move, Alt+Up and Alt+Down move the GPU itself, Delete takes it out (the WAI-ARIA rearrangeable listbox's keys).
// Enter anywhere but the price field is OK; Escape clears a search first, then cancels; Tab walks search, filters, table, order list,
// Recommended, Cancel and OK in reading order.
Popup {
    id: dialog
    objectName: "runpodGpuPicker"
    required property RunPodModel runpod
    readonly property RunPodGpuPicker picker: runpod.picker
    readonly property CanvasLook look: App.theme.look
    readonly property real u: look.unit
    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    property string instanceName
    property string cloud: "SECURE"
    property string dataCenter: "" // the instance's data center: the availability column is its stock; empty is RunPod's global one
    signal accepted(string instanceName, string gpus)

    closePolicy: Popup.NoAutoClose
    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 0
    width: Math.min((Overlay.overlay ? Overlay.overlay.width : 1040) - 12 * u, 260 * u)
    exit: null
    Overlay.modal: Rectangle { color: App.theme.look.scrim }
    background: Item {
        Shadow { target: box; level: 3; look: dialog.look }
        Item { id: box; anchors.fill: parent }
    }

    property Item opener: null
    // Opens the picker on instance `name`'s choice, the filters cleared.
    function openFor(name, cloudName, dataCenterId) {
        instanceName = name
        cloud = cloudName
        dataCenter = dataCenterId ?? ""
        runpod.openPicker(name)
        priceField.value = ""
        open()
    }
    onAboutToShow: opener = parent ? parent.Window.activeFocusItem : null
    onOpened: search.focusField()
    onClosed: {
        runpod.closePicker()
        if (opener)
            opener.forceActiveFocus()
    }
    function ok() {
        if (picker.chosenIds.length === 0)
            return
        close()
        accepted(instanceName, picker.chosenIds.join(","))
    }
    function cancel() { close() }

    readonly property var vramSteps: [0, 16, 24, 48, 80]
    readonly property var sortKeys: ["price", "memory", "name"]

    contentItem: KitPanel {
        id: card
        objectName: "runpodGpuPickerCard"
        look: dialog.look
        tone: "slate"
        clip: true
        implicitHeight: body.implicitHeight + 2
        focus: true
        Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab
        // The keys nothing under the focus took: Escape clears the search first, then cancels; Enter is OK.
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
                title: qsTr("Choose GPUs")
                subtitle: (qsTr("They are tried in your order until one is free. Prices are per hour in the %1 cloud.")
                           .arg(dialog.cloud === "COMMUNITY" ? qsTr("Community") : qsTr("Secure")))
                          + (dialog.dataCenter !== "" ? " " + qsTr("Availability is the stock in %1.").arg(dialog.dataCenter) : "")
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.margins: 4 * dialog.u
                spacing: 4 * dialog.u

                // --- the catalog: search, filters, the table -----------------------------------
                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignTop
                    spacing: 2 * dialog.u
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 2 * dialog.u
                        KitSearch {
                            id: search
                            objectName: "runpodGpuSearch"
                            Layout.fillWidth: true
                            look: dialog.look
                            placeholder: qsTr("Search, such as 4090 or A6000")
                            onTextChanged: dialog.picker.search = text
                            onDown: table.enter()
                            onAccepted: dialog.ok()
                        }
                        KitChip {
                            objectName: "runpodGpuRefresh"
                            look: dialog.look
                            glyph: "refresh-cw"
                            text: qsTr("Refresh")
                            dimmed: dialog.runpod.pickerBusy
                            tip: dialog.runpod.pickerBusy ? qsTr("Asking RunPod…")
                                 : qsTr("Ask RunPod again for the GPUs, their prices and the data centers' stock. Your choice and search stay.")
                            onTapped: if (!dimmed) dialog.runpod.refreshPicker(dialog.instanceName)
                        }
                    }
                    Text {
                        textFormat: Text.PlainText
                        objectName: "runpodGpuStatus"
                        Layout.fillWidth: true
                        visible: text !== ""
                        wrapMode: Text.Wrap
                        text: dialog.runpod.pickerBusy ? qsTr("Asking RunPod for its GPUs and prices…") : dialog.runpod.pickerProblem
                        color: dialog.runpod.pickerBusy ? dialog.look.label : dialog.look.error
                        font.pixelSize: dialog.look.labelSize
                    }
                    Flow {
                        Layout.fillWidth: true
                        spacing: 2 * dialog.u
                        Row {
                            spacing: 1.5 * dialog.u
                            Text {
                                textFormat: Text.PlainText
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("VRAM")
                                color: dialog.look.label
                                font.pixelSize: dialog.look.labelSize
                            }
                            KitSegmented {
                                objectName: "runpodGpuVram"
                                look: dialog.look
                                text: qsTr("Least VRAM")
                                options: [qsTr("Any"), qsTr("16 GB+"), qsTr("24 GB+"), qsTr("48 GB+"), qsTr("80 GB+")]
                                optionNames: ["runpodGpuVram-0", "runpodGpuVram-16", "runpodGpuVram-24", "runpodGpuVram-48", "runpodGpuVram-80"]
                                keepsEnter: false
                                currentIndex: Math.max(0, dialog.vramSteps.indexOf(dialog.picker.minMemoryGb))
                                onMoved: index => dialog.picker.minMemoryGb = dialog.vramSteps[index]
                            }
                        }
                        Row {
                            spacing: 1.5 * dialog.u
                            Text {
                                textFormat: Text.PlainText
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("At most $ per hour")
                                color: dialog.look.label
                                font.pixelSize: dialog.look.labelSize
                            }
                            SettingsParts.Field {
                                id: priceField
                                objectName: "runpodGpuMaxPrice"
                                width: 14 * dialog.u
                                implicitHeight: 7 * dialog.u
                                label: qsTr("At most $ per hour")
                                placeholder: qsTr("Any")
                                onCommitted: text => {
                                    const n = parseFloat(text.replace("$", ""))
                                    dialog.picker.maxPrice = n > 0 ? n : 0
                                    value = n > 0 ? String(n) : ""
                                }
                            }
                        }
                        Row {
                            spacing: 1.5 * dialog.u
                            Text {
                                textFormat: Text.PlainText
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("Sort")
                                color: dialog.look.label
                                font.pixelSize: dialog.look.labelSize
                            }
                            KitSegmented {
                                objectName: "runpodGpuSort"
                                look: dialog.look
                                text: qsTr("Sort by")
                                options: [qsTr("Price"), qsTr("VRAM"), qsTr("Name")]
                                keepsEnter: false
                                currentIndex: Math.max(0, dialog.sortKeys.indexOf(dialog.picker.sortKey))
                                onMoved: index => dialog.picker.sortKey = dialog.sortKeys[index]
                            }
                        }
                    }

                    // The table's head: the column the rows are sorted by carries a chevron.
                    Item {
                        Layout.fillWidth: true
                        implicitHeight: 6 * dialog.u
                        RowLayout {
                            anchors { fill: parent; leftMargin: 2 * dialog.u; rightMargin: 4.5 * dialog.u }
                            spacing: 2 * dialog.u
                            Item { implicitWidth: 6 * dialog.u }
                            ColumnHead { Layout.fillWidth: true; text: qsTr("GPU"); sorted: dialog.picker.sortKey === "name" }
                            ColumnHead { Layout.preferredWidth: 14 * dialog.u; text: qsTr("VRAM"); sorted: dialog.picker.sortKey === "memory"; alignRight: true }
                            ColumnHead { Layout.preferredWidth: 16 * dialog.u; text: qsTr("Per hour"); sorted: dialog.picker.sortKey === "price"; alignRight: true }
                            ColumnHead { Layout.preferredWidth: 18 * dialog.u; text: qsTr("Availability") }
                        }
                    }
                    ListView {
                        id: table
                        objectName: "runpodGpuTable"
                        Layout.fillWidth: true
                        Layout.preferredHeight: Math.min(Math.max(count, 6) * 8 * dialog.u,
                                                         0.5 * (Overlay.overlay ? Overlay.overlay.height : 800))
                        clip: true
                        model: dialog.picker
                        activeFocusOnTab: true
                        keyNavigationEnabled: true
                        highlightFollowsCurrentItem: false
                        boundsBehavior: Flickable.StopAtBounds
                        ScrollBar.vertical: FugueScrollBar { look: dialog.look }
                        Accessible.role: Accessible.Table
                        Accessible.name: qsTr("RunPod's GPUs")
                        function enter() {
                            if (count === 0)
                                return
                            currentIndex = Math.max(0, currentIndex)
                            forceActiveFocus(Qt.TabFocusReason)
                        }
                        Keys.onSpacePressed: event => KitKeys.press(event, () => {
                            if (currentItem)
                                dialog.picker.toggle((currentItem as GpuRow).gpuId)
                        })
                        Keys.onUpPressed: event => {
                            if (currentIndex <= 0) {
                                event.accepted = true
                                search.focusField()
                            } else {
                                event.accepted = false
                            }
                        }
                        delegate: GpuRow {}
                        Text {
                            textFormat: Text.PlainText
                            anchors.centerIn: parent
                            visible: table.count === 0
                            text: qsTr("No GPU matches; change the search or the filters.")
                            color: dialog.look.label
                            font.pixelSize: dialog.look.textSize
                        }
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 2 * dialog.u
                        Text {
                            textFormat: Text.PlainText
                            objectName: "runpodGpuCount"
                            Layout.fillWidth: true
                            text: qsTr("%1 of %2 GPUs shown").arg(dialog.picker.count).arg(dialog.picker.total)
                            color: dialog.look.label
                            font.pixelSize: dialog.look.labelSize
                        }
                        KitChip {
                            objectName: "runpodGpuClearFilters"
                            look: dialog.look
                            visible: dialog.picker.count < dialog.picker.total
                            text: qsTr("Show all")
                            tip: qsTr("Clear the search and the filters")
                            onTapped: {
                                search.text = ""
                                priceField.value = ""
                                dialog.picker.minMemoryGb = 0
                                dialog.picker.maxPrice = 0
                                search.focusField()
                            }
                        }
                    }
                }

                // --- the choice, in order ------------------------------------------------------
                ColumnLayout {
                    Layout.preferredWidth: 72 * dialog.u
                    Layout.maximumWidth: 72 * dialog.u
                    Layout.alignment: Qt.AlignTop
                    spacing: 2 * dialog.u
                    Text {
                        textFormat: Text.PlainText
                        text: qsTr("Your order")
                        color: dialog.look.text
                        font.pixelSize: Math.round(dialog.look.textSize * 13 / 12)
                        font.weight: Font.Bold
                    }
                    Text {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        text: qsTr("The first is tried first. Drag to reorder, or Alt+Up and Alt+Down; Delete takes one out.")
                        color: dialog.look.label
                        font.pixelSize: dialog.look.labelSize
                    }
                    KitGroup {
                        Layout.fillWidth: true
                        look: dialog.look
                        ListView {
                            id: order
                            objectName: "runpodGpuOrder"
                            width: parent.width
                            height: Math.max(1, count) * 10 * dialog.u
                            interactive: false
                            model: dialog.picker.chosen
                            activeFocusOnTab: count > 0
                            keyNavigationEnabled: true
                            highlightFollowsCurrentItem: false
                            Accessible.role: Accessible.List
                            Accessible.name: qsTr("Your order")
                            function moveCurrent(delta) {
                                const to = currentIndex + delta
                                if (currentIndex < 0 || to < 0 || to >= count)
                                    return
                                dialog.picker.move(currentIndex, to)
                                currentIndex = to
                            }
                            Keys.onPressed: event => {
                                if ((event.key === Qt.Key_Up || event.key === Qt.Key_Down) && (event.modifiers & Qt.AltModifier)) {
                                    order.moveCurrent(event.key === Qt.Key_Up ? -1 : 1)
                                    event.accepted = true
                                } else if (event.key === Qt.Key_Delete || event.key === Qt.Key_Backspace) {
                                    if (order.currentIndex >= 0) {
                                        const at = order.currentIndex
                                        dialog.picker.remove(dialog.picker.chosenIds[at])
                                        order.currentIndex = Math.min(at, order.count - 1)
                                    }
                                    event.accepted = true
                                }
                            }
                            onActiveFocusChanged: if (activeFocus && currentIndex < 0 && count > 0) currentIndex = 0
                            delegate: OrderRow {}
                            Text {
                                textFormat: Text.PlainText
                                anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter; margins: 3 * dialog.u }
                                visible: order.count === 0
                                wrapMode: Text.Wrap
                                text: qsTr("None yet: tick a GPU in the table, or press Recommended.")
                                color: dialog.look.label
                                font.pixelSize: dialog.look.labelSize
                            }
                        }
                    }
                }
            }

            KitDialogButtons {
                Layout.fillWidth: true
                Layout.margins: 4 * dialog.u
                Layout.topMargin: 0
                KitChip {
                    objectName: "runpodGpuRecommended"
                    dialogRole: "extra"
                    look: dialog.look
                    glyph: "sparkles"
                    text: qsTr("Recommended")
                    tip: qsTr("The cheapest available GPU with at least %1 GB").arg(dialog.picker.minMemoryGb > 0 ? dialog.picker.minMemoryGb : 24)
                    onTapped: dialog.picker.recommend()
                }
                KitChip {
                    objectName: "runpodGpuCancel"
                    dialogRole: "cancel"
                    look: dialog.look
                    bordered: true
                    text: qsTr("Cancel")
                    onTapped: dialog.cancel()
                }
                KitChip {
                    objectName: "runpodGpuOk"
                    look: dialog.look
                    primary: true
                    text: qsTr("OK")
                    dimmed: dialog.picker.chosenIds.length === 0
                    tip: dimmed ? qsTr("Choose at least one GPU") : ""
                    onTapped: dialog.ok()
                }
            }
        }
    }

    component ColumnHead: Row {
        property alias text: head.text
        property bool sorted: false
        property bool alignRight: false
        layoutDirection: alignRight ? Qt.RightToLeft : Qt.LeftToRight
        spacing: 1 * dialog.u
        Text {
            textFormat: Text.PlainText
            id: head
            anchors.verticalCenter: parent.verticalCenter
            color: dialog.look.label
            font.pixelSize: dialog.look.labelSize
            font.weight: Font.Medium
        }
        Glyph {
            anchors.verticalCenter: parent.verticalCenter
            visible: parent.sorted
            look: dialog.look
            name: "chevron-down"
            color: dialog.look.label
        }
    }

    // A row of the table: a tap ticks or unticks it; a ticked row carries its place in the order in the green badge.
    component GpuRow: Item {
        id: gpuRow
        required property int index
        required property string gpuId
        required property string name
        required property int memoryGb
        required property string priceText
        required property string availability
        required property int place
        readonly property bool chosen: place >= 0
        width: ListView.view ? ListView.view.width : 0
        height: 8 * dialog.u
        Accessible.role: Accessible.CheckBox
        Accessible.name: qsTr("%1, %2 GB, %3 per hour").arg(name).arg(memoryGb).arg(priceText)
        Accessible.checkable: true
        Accessible.checked: chosen
        Rectangle {
            anchors { fill: parent; rightMargin: 2.5 * dialog.u }
            radius: dialog.look.smallCorner
            color: hover.hovered ? dialog.look.menuRow : "transparent"
            border.width: gpuRow.ListView.isCurrentItem && gpuRow.ListView.view.activeFocus && FocusInput.keyboard ? 2 : 0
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
                success: gpuRow.chosen
                text: gpuRow.chosen ? String(gpuRow.place + 1) : ""
                glyph: gpuRow.chosen ? "" : "plus"
            }
            Text {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                text: gpuRow.name
                elide: Text.ElideRight
                color: dialog.look.text
                font.pixelSize: dialog.look.textSize
            }
            Text {
                textFormat: Text.PlainText
                Layout.preferredWidth: 14 * dialog.u
                horizontalAlignment: Text.AlignRight
                text: qsTr("%1 GB").arg(gpuRow.memoryGb)
                color: dialog.look.text
                font.pixelSize: dialog.look.textSize
            }
            Text {
                textFormat: Text.PlainText
                Layout.preferredWidth: 16 * dialog.u
                horizontalAlignment: Text.AlignRight
                text: gpuRow.priceText
                color: dialog.look.text
                font.pixelSize: dialog.look.textSize
            }
            Text {
                textFormat: Text.PlainText
                Layout.preferredWidth: 18 * dialog.u
                text: gpuRow.availability === "" ? "—"
                      : ({HIGH: qsTr("High"), MEDIUM: qsTr("Medium"), LOW: qsTr("Low"), NONE: qsTr("None free")})[gpuRow.availability] ?? gpuRow.availability
                color: gpuRow.availability === "NONE" ? dialog.look.error : dialog.look.label
                font.pixelSize: dialog.look.labelSize
            }
        }
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        TapHandler {
            gesturePolicy: TapHandler.WithinBounds
            onTapped: {
                gpuRow.ListView.view.currentIndex = gpuRow.index
                dialog.picker.toggle(gpuRow.gpuId)
            }
        }
    }

    // A row of the order: its place, the GPU, and (for the pointer) up, down and remove; drag it by its handle to move it.
    component OrderRow: Item {
        id: orderRow
        required property int index
        required property var modelData
        width: ListView.view ? ListView.view.width : 0
        height: 10 * dialog.u
        z: drag.active ? 2 : 1
        Accessible.role: Accessible.ListItem
        Accessible.name: qsTr("%1: %2").arg(index + 1).arg(modelData.name)
        KitSeparator { look: dialog.look; visible: orderRow.index > 0; anchors.top: parent.top }
        Rectangle {
            anchors.fill: parent
            anchors.margins: 1
            radius: dialog.look.smallCorner
            color: drag.active ? dialog.look.menuRow : "transparent"
            border.width: orderRow.ListView.isCurrentItem && orderRow.ListView.view.activeFocus && FocusInput.keyboard ? 2 : 0
            border.color: dialog.look.accent
        }
        Rectangle { // where a drag would drop it
            visible: drag.active && orderRow.dropAt !== orderRow.index
            x: 2 * dialog.u
            width: parent.width - 4 * dialog.u
            height: 2
            y: (orderRow.dropAt - orderRow.index) * orderRow.height + (orderRow.dropAt > orderRow.index ? orderRow.height : 0) - 1
            color: dialog.look.accent
        }
        property int dropAt: index
        RowLayout {
            anchors { fill: parent; leftMargin: 2 * dialog.u; rightMargin: 2 * dialog.u }
            spacing: 1.5 * dialog.u
            Item { // the handle
                Layout.preferredWidth: 5 * dialog.u
                Layout.fillHeight: true
                Glyph {
                    anchors.centerIn: parent
                    look: dialog.look
                    name: "chevrons-up-down"
                    color: dialog.look.label
                }
                HoverHandler { cursorShape: drag.active ? Qt.ClosedHandCursor : Qt.OpenHandCursor }
                DragHandler {
                    id: drag
                    target: null
                    yAxis.enabled: true
                    xAxis.enabled: false
                    onActiveTranslationChanged: orderRow.dropAt = Math.max(0, Math.min(orderRow.ListView.view.count - 1,
                                                                                    orderRow.index + Math.round(activeTranslation.y / orderRow.height)))
                    onActiveChanged: if (!active) {
                        if (orderRow.dropAt !== orderRow.index)
                            dialog.picker.move(orderRow.index, orderRow.dropAt)
                        orderRow.dropAt = Qt.binding(() => orderRow.index)
                    }
                }
            }
            KitChip {
                Layout.preferredWidth: 6 * dialog.u
                Layout.preferredHeight: 6 * dialog.u
                look: dialog.look
                interactive: false
                round: true
                success: true
                text: String(orderRow.index + 1)
            }
            Column {
                Layout.fillWidth: true
                Text {
                    textFormat: Text.PlainText
                    width: parent.width
                    text: orderRow.modelData.name
                    elide: Text.ElideRight
                    color: dialog.look.text
                    font.pixelSize: dialog.look.textSize
                }
                Text {
                    textFormat: Text.PlainText
                    width: parent.width
                    text: orderRow.modelData.known ? qsTr("%1 GB · %2 per hour").arg(orderRow.modelData.memoryGb).arg(orderRow.modelData.priceText)
                                                   : qsTr("Not in RunPod's list now: a start refuses it")
                    elide: Text.ElideRight
                    color: orderRow.modelData.known ? dialog.look.label : dialog.look.error
                    font.pixelSize: dialog.look.labelSize
                }
            }
            KitChip {
                look: dialog.look
                round: true
                glyph: "arrow-up"
                activeFocusOnTab: false // the keyboard has Alt+Up on the list
                dimmed: orderRow.index === 0
                tip: qsTr("Try earlier")
                onTapped: if (!dimmed) dialog.picker.move(orderRow.index, orderRow.index - 1)
            }
            KitChip {
                look: dialog.look
                round: true
                glyph: "arrow-down"
                activeFocusOnTab: false
                dimmed: orderRow.index === orderRow.ListView.view.count - 1
                tip: qsTr("Try later")
                onTapped: if (!dimmed) dialog.picker.move(orderRow.index, orderRow.index + 1)
            }
            KitChip {
                objectName: "runpodGpuRemove-" + orderRow.index
                look: dialog.look
                round: true
                glyph: "x"
                activeFocusOnTab: false
                tip: qsTr("Take it out")
                onTapped: dialog.picker.remove(orderRow.modelData.gpuId)
            }
        }
    }
}
