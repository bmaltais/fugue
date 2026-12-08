pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas"
import "../canvas/widgets"
import "../kit"
import "../kit/KitKeys.js" as KitKeys

// The model library (#444, spec 12.14; ComfyUI's Model Library tab): the model files on this machine by family, with a search, the
// Recommended mark, and under them what the current file is: its size and folder, why it is Recommended, the templates that use it.
// Once a paired helper, an SSH host or RunPod has files, the models only they have are rows too, a row of chips under the search
// filters by place (All, This computer, each host with its count; one at a time, kept for the session), and the details say where the
// model is (#848). A row that is not on this computer has the server glyph and cannot be added: no loader can take a file that is not
// here, and a drag of it says so at the pointer. With no host that has files there is no chips row and nothing else changes.
// It shows a ModelBrowser (workflow/model_browser.h) and says what a person asked; where a node goes is the caller's: it knows nothing
// of the canvas.
//
//   a click on a family opens or closes it, on a file makes it the current one; a double click or Enter adds its loader
//   Up and Down (Page Up, Page Down, Home, End) move, Left and Right close and open a family; Down from the field goes to the
//   list, Up from its first row back; Enter in the field adds the first match; Escape empties the field, then closes the panel
//   the Menu key, Shift+F10 or a right click opens the file's menu
//   a drag out of the panel: `dropHint` says what letting go there would do, and `fileDropped` is the letting go
//   the chips: Tab reaches each, Left and Right move between them (mirrored in right-to-left), Space or Enter chooses, Down goes to
//   the list, Up to the field
//
// A file's name is untrusted: every text that shows one is plain text.
Item {
    id: root
    objectName: "modelLibrary"
    required property CanvasLook look
    required property ModelBrowser browser
    // (key, sceneX, sceneY) => {does, text}, or null where a drop does nothing (over the panel).
    property var dropHint: null
    // For SidePanel.focusTarget.
    readonly property Item focusTarget: search
    property alias rowList: list
    property alias detailsItem: details
    // Whether a file can be added to a graph from here (Add, Enter, the row menu's Add and Set): the full window's panel. The PhotoCraft panel's
    // library has no graph, so it only reads: no Add, and no details pane until a file is chosen.
    property bool addsFiles: true

    signal fileActivated(string key)
    signal fileSet(string key, string node, string input)
    signal fileDropped(string key, real sceneX, real sceneY)
    signal folderRequested(string path)
    signal foldersRequested // the empty list's way to the model folders' settings
    signal closeRequested

    readonly property real u: look.unit
    // The current row by its key: the rows around it change as the files and their marks come in.
    property string currentKey
    readonly property var current: currentKey !== "" && browser.revision >= 0 ? browser.details(currentKey) : ({})
    readonly property bool hasCurrent: current.title !== undefined

    Component.onCompleted: browser.setActive(true, root)
    Component.onDestruction: browser.setActive(false, root)

    // `scroll` false for a press: nothing moves under the pointer, so a double click ends on the row it began on.
    function choose(index, scroll = true) {
        const row = browser.rowAt(index)
        if (row.key === undefined)
            return
        currentKey = row.key
        list.currentIndex = index
        if (scroll)
            list.positionViewAtIndex(index, ListView.Contain)
    }
    function activate(index) {
        const row = browser.rowAt(index)
        if (row.key === undefined)
            return
        if (row.group)
            browser.toggle(row.key)
        else
            fileActivated(row.key)
    }
    function openFolder(key) {
        const file = browser.details(key)
        if (file.local)
            folderRequested(file.path)
        else
            browser.openHostFolder(key)
    }
    function openMenu(x, y) {
        const key = currentKey
        const file = browser.details(key)
        if (file.title === undefined)
            return
        const entries = !root.addsFiles ? [] : [{text: file.loader !== "" ? qsTr("Add %1").arg(file.loader) : file.local ? qsTr("No installed node takes this file")
                                : file.maybeHere ? qsTr("Not known to be on this computer") : qsTr("Not on this computer"),
                          value: {does: "add"}, detail: file.loader !== "" ? qsTr("Enter") : "", enabled: file.loader !== ""}]
        for (const target of root.addsFiles ? browser.targets(key) : [])
            entries.push({text: target.text, value: {does: "set", node: target.node, input: target.input}})
        // A host's file opens over sftp where Fugue knows how to reach the host, else the row is off and says what is missing (#848).
        if (entries.length > 0)
            entries.push({separator: true, enabled: false})
        entries.push({text: qsTr("Open folder"), value: {does: "folder"}, enabled: file.local || file.hostFolder !== "",
                                                         note: file.noFolder})
        const at = list.mapToItem(Overlay.overlay, x, y)
        const menu = menuComponent.createObject(root, {wantX: at.x, wantY: at.y, anchorWidth: 48 * u, entries: entries}) as WidgetMenu
        menu.picked.connect(value => {
            if (value.does === "add")
                root.fileActivated(key)
            else if (value.does === "set")
                root.fileSet(key, value.node, value.input)
            else
                root.openFolder(key)
        })
        menu.open()
    }
    Component {
        id: menuComponent
        WidgetMenu {
            id: menu
            objectName: "modelLibraryMenu"
            look: root.look
            parent: Overlay.overlay
            onClosed: menu.destroy()
        }
    }

    KitSearch {
        id: search
        objectName: "modelLibrarySearch"
        look: root.look
        anchors { left: parent.left; right: refresh.left; top: parent.top; leftMargin: 2 * root.u; rightMargin: root.u; topMargin: root.u }
        height: 8 * root.u
        placeholder: qsTr("Search models")
        text: root.browser.query
        onTextChanged: if (text !== root.browser.query) root.browser.query = text
        onDown: {
            list.forceActiveFocus()
            root.choose(Math.max(0, list.currentIndex))
        }
        onAccepted: {
            const first = text !== "" ? root.browser.firstFile() : -1
            if (first >= 0) {
                root.choose(first)
                root.activate(first)
            }
        }
        Keys.onEscapePressed: {
            if (text !== "")
                text = ""
            else
                root.closeRequested()
        }
    }
    ViewButton {
        id: refresh
        objectName: "modelLibraryRefresh"
        look: root.look
        glyph: "refresh-cw"
        flat: true
        tip: qsTr("Read the model folders again")
        enabled: !root.browser.scanning
        anchors { right: parent.right; rightMargin: 2 * root.u; verticalCenter: search.verticalCenter }
        onTapped: root.browser.refresh()
    }
    // The places (#848): one chip is on; Left and Right move the focus, as in a row of radio buttons, and Space or Enter chooses.
    Flow {
        id: chips
        objectName: "modelLibraryPlaces"
        visible: chipRepeater.count > 0
        anchors { left: parent.left; right: parent.right; top: search.bottom; leftMargin: 2 * root.u; rightMargin: 2 * root.u; topMargin: visible ? root.u : 0 }
        height: visible ? implicitHeight : 0
        spacing: root.u
        Accessible.role: Accessible.Grouping
        Accessible.name: qsTr("Places")
        Repeater {
            id: chipRepeater
            model: root.browser.places
            // A host that goes takes its chip: the focus stays in the panel, which keeps the Graph's keys (Delete) from the Graph.
            onItemRemoved: (index, item) => {
                if (item.activeFocus)
                    search.focusField()
            }
            delegate: KitChip {
                id: chip
                required property int index
                required property string placeId
                required property string label
                required property int count
                required property bool off
                required property string why
                readonly property bool chosen: root.browser.place === placeId
                objectName: "modelLibraryPlace-" + (placeId === "" ? "all" : placeId)
                look: root.look
                pill: true
                toned: true
                text: label + " · " + count
                maxTextWidth: Math.max(20 * root.u, chips.width - 12 * root.u)
                textElide: Text.ElideMiddle // a long name keeps its count
                glyph: chosen ? "check" : off ? "history" : "" // off: what it last said (not the dimmed look, which says disabled)
                tip: why
                current: chosen
                Accessible.role: Accessible.RadioButton
                Accessible.name: qsTr("%1, %n models", "", count).arg(label) + (off ? ", " + qsTr("offline") : "")
                Accessible.checked: chosen
                onTapped: root.browser.place = placeId
                function move(by) {
                    const to = chipRepeater.itemAt(Math.max(0, Math.min(chipRepeater.count - 1, index + by)))
                    if (to)
                        to.forceActiveFocus(Qt.TabFocusReason)
                }
                Keys.onLeftPressed: move(root.LayoutMirroring.enabled ? 1 : -1)
                Keys.onRightPressed: move(root.LayoutMirroring.enabled ? -1 : 1)
                Keys.onUpPressed: search.focusField()
                Keys.onDownPressed: {
                    list.forceActiveFocus()
                    root.choose(Math.max(0, list.currentIndex))
                }
            }
        }
    }
    Text {
        id: summary
        objectName: "modelLibrarySummary"
        anchors { left: parent.left; right: parent.right; top: chips.bottom; leftMargin: 3 * root.u; rightMargin: 3 * root.u; topMargin: root.u }
        text: root.browser.known && root.browser.scanning ? qsTr("Reading the model folders…") : root.browser.summary
        textFormat: Text.PlainText
        elide: Text.ElideRight
        horizontalAlignment: Text.AlignLeft
        color: root.look.label
        font.pixelSize: root.look.captionSize
    }

    ListView {
        id: list
        objectName: "modelLibraryList"
        anchors { left: parent.left; right: parent.right; top: summary.bottom; bottom: details.top; topMargin: root.u; bottomMargin: root.u }
        clip: true
        model: root.browser.rows
        currentIndex: -1
        // A drag on a row takes the file out of the panel, so the list scrolls by the wheel and the scroll bar (as the node library).
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        activeFocusOnTab: true
        keyNavigationEnabled: false
        highlightFollowsCurrentItem: false
        ScrollBar.vertical: FugueScrollBar { id: bar; look: root.look }
        TipGate { id: tipGate; view: list }
        Accessible.role: Accessible.List
        Accessible.name: qsTr("Models")

        readonly property int page: Math.max(1, Math.floor(height / (9 * root.u)) - 1)
        function step(by) {
            if (count === 0)
                return
            if (by < 0 && currentIndex <= 0) {
                search.focusField()
                return
            }
            root.choose(Math.max(0, Math.min(count - 1, currentIndex + by)))
        }
        // Rows come and go around the current one.
        Connections {
            target: root.browser
            function onFilesChanged() { list.currentIndex = root.currentKey !== "" ? root.browser.indexOf(root.currentKey) : -1 }
        }
        onActiveFocusChanged: if (activeFocus && currentIndex < 0 && count > 0) root.choose(0)
        Keys.onDownPressed: step(1)
        Keys.onUpPressed: step(-1)
        Keys.onReturnPressed: event => KitKeys.press(event, () => root.activate(currentIndex))
        Keys.onEnterPressed: event => KitKeys.press(event, () => root.activate(currentIndex))
        Keys.onEscapePressed: {
            if (drag.key !== "")
                drag.end()
            else
                root.closeRequested()
        }
        Keys.onMenuPressed: openRowMenu()
        Keys.onPressed: event => {
            if (event.key === Qt.Key_PageDown)
                step(page)
            else if (event.key === Qt.Key_PageUp)
                root.choose(Math.max(0, currentIndex - page))
            else if (event.key === Qt.Key_Home)
                root.choose(0)
            else if (event.key === Qt.Key_End)
                root.choose(count - 1)
            else if (event.key === Qt.Key_F10 && event.modifiers === Qt.ShiftModifier)
                openRowMenu()
            else
                return
            event.accepted = true
        }
        // The list's own keys, which the window has for the graph (Home fits the view, the Menu key opens the graph's menu).
        // SidePanel keeps Escape and the Graph's editing keys.
        Keys.onShortcutOverride: event => {
            if ([Qt.Key_Home, Qt.Key_End, Qt.Key_PageUp, Qt.Key_PageDown, Qt.Key_Menu].includes(event.key) && event.modifiers === Qt.NoModifier
                || event.key === Qt.Key_F10 && event.modifiers === Qt.ShiftModifier)
                event.accepted = true
        }
        // Right opens a family and Left closes it; mirrored, the way they point.
        function fold(open) {
            const row = root.browser.rowAt(currentIndex)
            if (row.group && row.open !== open)
                root.browser.toggle(row.key)
        }
        Keys.onRightPressed: fold(!root.LayoutMirroring.enabled)
        Keys.onLeftPressed: fold(root.LayoutMirroring.enabled)
        function openRowMenu() {
            const row = currentItem as Item
            if (row)
                root.openMenu(3 * root.u, row.y - contentY + row.height)
        }

        // A file dragged out of the panel. The list's, not a row's: the rows are made again as the files and their marks come in.
        DragHandler {
            id: drag
            target: null
            property string key // of the press; empty: a drag of no file, or one Escape ended
            onActiveChanged: {
                if (active) {
                    const index = list.indexAt(centroid.pressPosition.x, centroid.pressPosition.y)
                    const pressed = root.browser.rowAt(index)
                    if (pressed.key === undefined || pressed.group)
                        return
                    key = pressed.key
                    root.choose(index, false)
                    list.forceActiveFocus(Qt.MouseFocusReason)
                    ghost.name = root.current.title
                    ghost.follow(key, centroid.scenePosition)
                    ghost.visible = true
                } else if (key !== "") {
                    const dropped = key
                    end()
                    root.fileDropped(dropped, centroid.scenePosition.x, centroid.scenePosition.y)
                }
            }
            onCentroidChanged: if (active && key !== "") ghost.follow(key, centroid.scenePosition)
            function end() {
                key = ""
                ghost.visible = false
            }
        }

        delegate: Item {
            id: row
            required property int index
            required property bool group
            required property string key
            required property string label
            required property string detail
            required property string size
            required property bool open
            required property bool recommended
            required property string fullName
            required property bool local
            required property bool dim
            required property string where
            readonly property bool isCurrent: root.currentKey === key
            width: list.width
            height: (group ? 7 : 9) * root.u
            opacity: dim ? 0.55 : 1 // a model only on hosts that are off
            Accessible.role: Accessible.ListItem
            Accessible.name: label
            Accessible.description: (recommended ? qsTr("Recommended") + " · " : "") + detail + (where !== "" ? " · " + where : "")
            Accessible.selected: isCurrent
            Rectangle {
                anchors { fill: parent; leftMargin: root.u; rightMargin: root.u + bar.inset }
                radius: Math.min(root.look.params.cornerChip * root.u, 0.45 * height)
                color: row.isCurrent ? root.look.selectedRow : hover.hovered ? root.look.menuRow : "transparent"
                border.width: row.isCurrent && list.activeFocus && FocusInput.keyboard ? 2 : 0
                border.color: root.look.accent
            }
            Glyph {
                id: chevron
                visible: row.group
                anchors { left: parent.left; leftMargin: 2 * root.u; verticalCenter: parent.verticalCenter }
                name: row.open ? "chevron-down" : root.LayoutMirroring.enabled ? "chevron-left" : "chevron-right"
                look: root.look
                color: root.look.label
            }
            Item {
                anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter
                          leftMargin: 6.5 * root.u; rightMargin: 3 * root.u + bar.inset }
                height: title.height + (line.visible ? line.height : 0)
                Text {
                    id: title
                    anchors { left: parent.left; right: end.left; rightMargin: root.u }
                    text: row.label
                    textFormat: Text.PlainText
                    maximumLineCount: 1
                    elide: row.group ? Text.ElideRight : Text.ElideMiddle // a file name keeps its end: the quantization
                    horizontalAlignment: Text.AlignLeft
                    color: row.group ? root.look.label : root.look.text
                    font.pixelSize: root.look.labelSize
                    font.weight: row.group ? Font.DemiBold : Font.Normal
                }
                Text {
                    id: end
                    anchors { right: parent.right; baseline: title.baseline }
                    text: row.group ? row.detail : row.size
                    textFormat: Text.PlainText
                    color: root.look.label
                    font.pixelSize: root.look.captionSize
                    font.features: {"tnum": 1}
                }
                Item {
                    id: line
                    visible: !row.group
                    anchors { left: parent.left; right: parent.right; top: title.bottom }
                    height: detailText.height
                    Glyph { // not on this computer (#848); the tooltip says where
                        id: away
                        visible: !row.local
                        anchors { left: parent.left; verticalCenter: parent.verticalCenter }
                        name: "server"
                        look: root.look
                        color: root.look.label
                    }
                    Text {
                        textFormat: Text.PlainText
                        id: mark
                        anchors { left: away.visible ? away.right : parent.left; leftMargin: away.visible ? root.u : 0 }
                        text: row.recommended ? qsTr("Recommended") : ""
                        color: root.look.accent
                        font.pixelSize: root.look.captionSize
                        font.weight: Font.DemiBold // told from the line where the theme's accent is its text color
                    }
                    Text {
                        id: detailText
                        anchors { left: mark.right; right: parent.right; leftMargin: row.recommended ? root.u : 0 }
                        text: row.detail
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        horizontalAlignment: Text.AlignLeft
                        color: root.look.label
                        font.pixelSize: root.look.captionSize
                    }
                }
            }
            HoverHandler {
                id: hover
                cursorShape: Qt.PointingHandCursor
            }
            // Passive on purpose: it shares the press with the list's DragHandler (a file dragged out to the canvas).
            TapHandler {
                gesturePolicy: TapHandler.DragThreshold
                onTapped: {
                    root.choose(row.index, false) // before the focus, which would go to the first row
                    list.forceActiveFocus(Qt.MouseFocusReason)
                    if (row.group)
                        root.browser.toggle(row.key)
                }
                onDoubleTapped: if (!row.group) root.fileActivated(row.key)
            }
            TapHandler {
                gesturePolicy: TapHandler.WithinBounds
                acceptedButtons: Qt.RightButton
                onTapped: eventPoint => {
                    root.choose(row.index, false) // before the focus, which would go to the first row
                    list.forceActiveFocus(Qt.MouseFocusReason)
                    if (!row.group)
                        root.openMenu(eventPoint.position.x, row.y - list.contentY + eventPoint.position.y)
                }
            }
            ToolTip.visible: hover.hovered && !row.group && tipGate.open && !drag.active
            ToolTip.delay: root.look.tooltipDelay
            ToolTip.text: (row.where !== "" ? row.fullName + "\n" + row.where : row.fullName) // the shared tooltip is plain text
        }
    }

    Column {
        objectName: "modelLibraryEmpty"
        visible: root.browser.emptyText !== ""
        anchors { left: parent.left; right: parent.right; top: summary.bottom; margins: 3 * root.u; topMargin: 4 * root.u }
        spacing: 2 * root.u
        Text {
            width: parent.width
            wrapMode: Text.Wrap
            text: root.browser.emptyText
            textFormat: Text.PlainText
            horizontalAlignment: Text.AlignLeft
            color: root.look.label
            font.pixelSize: root.look.labelSize
        }
        ViewButton {
            objectName: "modelLibraryFolders"
            visible: root.browser.known && root.browser.query === ""
            look: root.look
            glyph: "folder"
            text: qsTr("Model folders…")
            onTapped: root.foldersRequested()
        }
    }

    // What the current file is. Its height is the panel's alone, whatever file is current or none: the list above never moves under the
    // pointer. Longer facts scroll, and the buttons stay in sight.
    Item {
        id: details
        objectName: "modelLibraryDetails"
        visible: root.browser.summary !== "" && (root.addsFiles || root.hasCurrent)
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        height: visible ? facts.height + buttons.height + 6 * root.u : 0
        KitSeparator { look: root.look; anchors.top: parent.top }
        Flickable {
            id: facts
            objectName: "modelLibraryFacts"
            anchors { left: parent.left; right: parent.right; top: parent.top; topMargin: 2 * root.u; leftMargin: 3 * root.u; rightMargin: root.u }
            height: Math.max(16 * root.u, Math.min(34 * root.u, 0.25 * root.height))
            contentHeight: lines.height
            clip: true
            interactive: false
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: FugueScrollBar { id: factsBar; look: root.look }
            Column {
                id: lines
                width: facts.width - factsBar.breadth
                spacing: root.u
                component Fact: Text {
                    width: lines.width
                    visible: text !== ""
                    textFormat: Text.PlainText
                    wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                    horizontalAlignment: Text.AlignLeft
                    color: root.look.label
                    font.pixelSize: root.look.captionSize
                }
                Fact { text: root.hasCurrent ? "" : qsTr("Choose a file to see its size, its folder and the templates that use it.") }
                Fact {
                    objectName: "modelLibraryName"
                    text: root.current.fullName ?? ""
                    color: root.look.text
                    font.pixelSize: root.look.labelSize
                    font.weight: Font.DemiBold
                }
                Fact { text: root.hasCurrent ? [root.current.family, root.current.kind, root.current.size].filter(part => part !== "").join(" · ") : "" }
                Fact {
                    objectName: "modelLibraryOn"
                    text: root.current.on ?? ""
                    color: root.look.text
                }
                Fact { objectName: "modelLibraryMatched"; text: root.current.matched ?? "" }
                Fact { objectName: "modelLibraryNotHere"; text: root.current.notHere ?? ""; color: root.look.label }
                Fact { text: root.current.why ?? ""; color: root.look.accent }
                Fact { text: root.current.note ?? ""; color: root.look.error }
                Fact {
                    objectName: "modelLibraryTemplates"
                    text: !root.hasCurrent ? "" : root.current.templates.length > 0 ? qsTr("Used by %1").arg(root.current.templates.join(", "))
                                                                                  : root.current.standsIn.length > 0 ? "" : qsTr("No template uses it")
                }
                Fact { text: root.hasCurrent && root.current.standsIn.length > 0 ? qsTr("Stands in for a missing file in %1").arg(root.current.standsIn.join(", ")) : "" }
                Fact { text: root.current.folder ?? "" }
            }
        }
        Flow {
            id: buttons
            anchors { left: parent.left; right: parent.right; leftMargin: 3 * root.u; rightMargin: root.u; bottom: parent.bottom; bottomMargin: 2 * root.u }
            spacing: 2 * root.u
            ViewButton {
                objectName: "modelLibraryAdd"
                visible: root.addsFiles
                look: root.look
                text: qsTr("Add") // not the loader's name: the buttons' place must not change with the file
                tip: root.current.loader ? qsTr("Add %1, set to this file (Enter)").arg(root.current.loader)
                     : root.current.local === false ? (root.current.notHere ?? "") : qsTr("No installed node takes this file")
                enabled: root.hasCurrent && root.current.loader !== ""
                onTapped: root.fileActivated(root.currentKey)
            }
            ViewButton {
                objectName: "modelLibraryOpenFolder"
                look: root.look
                glyph: "folder"
                text: qsTr("Open folder")
                tip: root.current.local !== false ? "" : root.current.noFolder || qsTr("Open its folder on the host in the file manager")
                enabled: root.hasCurrent && (root.current.local !== false || root.current.hostFolder !== "")
                onTapped: root.openFolder(root.currentKey)
            }
        }
    }

    // What follows the pointer while a file is dragged out: its name and what letting go there does, over everything.
    Rectangle {
        id: ghost
        objectName: "modelLibraryGhost"
        property string name
        property string does
        property alias hint: ghostHint.text
        parent: Overlay.overlay
        visible: false
        z: 1000
        width: Math.min(80 * root.u, Math.max(ghostName.implicitWidth, ghostHint.implicitWidth) + 4 * root.u)
        height: ghostLines.height + 3 * root.u
        radius: Math.min(root.look.params.cornerChip * root.u, 0.45 * height)
        color: root.look.popup
        border.width: 1
        border.color: does === "refuse" ? root.look.error : root.look.accent
        opacity: 0.92
        function follow(key, scene) {
            x = Math.max(0, Math.min(scene.x + root.u, (parent ? parent.width : 0) - width))
            y = Math.max(0, Math.min(scene.y + root.u, (parent ? parent.height : 0) - height))
            const said = root.dropHint ? root.dropHint(key, scene.x, scene.y) : null
            does = said ? said.does : ""
            hint = said ? said.text : ""
        }
        Column {
            id: ghostLines
            x: 2 * root.u
            y: 1.5 * root.u
            width: parent.width - 4 * root.u
            Text {
                id: ghostName
                width: parent.width
                text: ghost.name
                textFormat: Text.PlainText
                elide: Text.ElideMiddle
                color: root.look.text
                font.pixelSize: root.look.labelSize
            }
            Text {
                id: ghostHint
                width: parent.width
                visible: text !== ""
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: ghost.does === "refuse" ? root.look.error : root.look.label
                font.pixelSize: root.look.captionSize
            }
        }
    }
}
