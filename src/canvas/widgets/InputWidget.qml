pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import ".."
import "../canvasMenu.js" as CanvasMenu

// One value input on a node's face, as a widget (spec 6.2, 3.2, 2.5; canvas-look 4.4): a
// recessed well across the row with the value at its right; the row itself (CanvasNode.qml)
// draws the label over it. A linked input shows where its value comes from instead.
// Everything that decides (constraints, parsing, checks, the undo step) is WidgetEdit's
// (canvas/widget_edit.h); this file draws and forwards.
//
// At rest a widget is the well, one text, a glyph and a mouse area, so a big graph stays cheap
// (12.1). A slider's fill, a toggle's switch and a color's swatch are made only for those widgets,
// spin chevrons on the first hover, and what a widget needs only while it is used (the text
// editor, a menu, a file or color picker) on the first click, dropped after. Typed fields are
// QQuickTextInput or QQuickTextEdit, so while one has focus the keys of 12.4 belong to it.
Rectangle {
    id: root
    objectName: "inputWidget"

    required property WidgetEdit edits // CanvasModel.widgets
    required property string nodeId
    required property var port  // CanvasModel::portMap
    required property CanvasLook look  // App.theme.look (look.h)
    property var canvasView     // the FugueCanvas: takes the focus back when an edit ends, opens the mask editor
    property Item nodeItem      // its rows, for Tab
    property Item row           // raised while the multiline editor covers the rows below
    // The CanvasNode that shows it (none: a view that borrows the widget, the control panel): a press reaches the widget only where
    // that card is the one drawn on top (CardTopMask, #957), so a covered card's widget never takes it.
    property var card: null
    // A control panel's (ControlPanelItem.qml): the item that held the keys when they opened this widget, which gets them back
    // instead of the canvas (a press of the pointer forgets it), and where Tab goes from a field typed into (-1 or 1).
    property Item keyHome
    property var tabTo
    // The Compact node style (docs/canvas-look.md 20.14, set by CanvasNode.qml, never by a form that borrows this widget): the well is
    // the kit's recessed KitWell, 20px high at the right of its row with the value inside it, a toggle is a pill with no well, a
    // slider fills with the tone, text is the 12px interface size. The model, the gestures and the edits are the Flat widget's.
    property bool compact: false
    readonly property int labelPx: compact ? look.textSize : look.labelSize
    // Right to left (a form that borrows this widget, as the task bar's Advanced popup does; a node's face never mirrors) the row is the face
    // mirrored: the label and the value's well start at the right, the value, its glyph and a spin's, seed's or toggle's controls end at the
    // left. Items sit by anchors (which mirror), a pointer reads `fromStart(x)`: its distance from the start edge.
    readonly property bool mirrored: LayoutMirroring.enabled
    function fromStart(x) { return mirrored ? width - x : x }
    readonly property color toneColor: look.params.controlColour === "accent" ? look.accent : look.tone("dusk").glass
    readonly property bool hasWell: !compact || kind !== "toggle"

    readonly property string name: port.name
    readonly property string kind: port.widgetType !== undefined ? port.widgetType : ""
    readonly property bool linked: port.wired && port.setOnGroup !== true // a wire inside is not used while the group sets the value
    // Inside a group, an input an exposed input drives takes the value set on the group (the instance entered's, else the exposed input's
    // default), so the face shows that, read only; a click goes up to the group's card, where it is set (spec 5.4).
    readonly property bool onGroup: port.setOnGroup === true
    readonly property bool editable: kind !== "" && !linked && !onGroup
    // Fields typed into; Tab moves between them.
    readonly property bool typed: ["spin", "slider", "seed", "line", "multiline", "file", "folder", "color"]
                                  .indexOf(kind) >= 0
    readonly property var literal: port.literal
    readonly property bool isDefault: port.isDefault === true
    property Item editor: null
    readonly property bool editingText: editor !== null
    // Why the text being typed is not a value; shown under the field.
    property string error: ""

    // docs/canvas-look.md 4.4: a recessed well, small corner, 2u side padding.
    readonly property color wellColor: look.well
    readonly property int smallCorner: look.smallCorner
    readonly property int pad: Math.round(2 * look.unit)
    // A multiline value fills its tall row: up to three lines from the top left.
    readonly property bool tall: kind === "multiline" && !linked
    readonly property int glyphZone: Math.round(look.textSize * 1.5)
    // The room a toggle's switch or a color's swatch takes at the right end.
    // A Load Image's file has a Paste button beside its picker (workflow/image_inputs.h).
    readonly property bool pasteable: editable && kind === "file" && edits.canPasteImage(nodeId, name)
    readonly property int pasteWidth: Math.round(look.textSize * 3.6)
    readonly property int decorWidth: !editable ? 0 : kind === "toggle" ? (compact ? 0 : 26) : kind === "color" ? glyphZone
                                      : pasteable || cropButton ? pasteWidth + pad : 0
    // Load Image's crop has its button at the end of the Paint mask row (the port's `crop`: the size kept, empty for none).
    readonly property bool cropButton: editable && kind === "mask" && port.crop !== undefined
    // A Fixed seed's − and + (SeedSteps.qml): what the model says of them (WidgetEdit::seedSteps, in the port, so a change of mode or
    // value comes with the row), kept off a seed that is linked, set on a group, random, incrementing or no whole number, and off a
    // node too narrow to keep six digits of the number beside them.
    readonly property var seedSteps: port.seedSteps !== undefined ? port.seedSteps : ({ shown: false, down: false, up: false })
    readonly property int stepSize: 24 // each button's press area, the floor (docs/ui-ergonomics.md)
    readonly property real valueX: tall || compact ? pad : width * 0.45
    readonly property bool stepsFit: width - valueX - pad - decorWidth - glyphMark.width - look.unit - 2 * stepSize >= 6 * 0.62 * labelPx
    readonly property bool steppable: kind === "seed" && editable && seedSteps.shown && stepsFit
    readonly property int stepsWidth: steppable ? 2 * stepSize : 0
    // A toggle's state, the default when unset.
    readonly property bool on: kind === "toggle"
        && (literal !== undefined ? literal === true : edits.spec(nodeId, name)["default"] === true)

    // The number shown, or the default when unset.
    readonly property real number: typeof literal === "number" ? literal
                                   : port.value !== undefined && port.value !== "" && !isNaN(Number(port.value))
                                     ? Number(port.value) : 0
    // A model file picked and still being hashed (WidgetEdit::setDiskModel): {progress, name},
    // {error} when it could not be read, or empty.
    readonly property var hashing: kind === "model" && edits.hashRevision >= 0 ? edits.hashState(nodeId, name) : ({})
    // A canvas input (#211): the id stored, the canvas's row in this root's list (empty when this
    // root has none by that id: it was made in another root, or is gone), re-read when the list changes.
    readonly property string canvasId: kind === "canvas" && port.value !== undefined ? String(port.value) : ""
    // The skill means something else than at this node's last run (the list offers to keep that).
    readonly property bool skillUpdated: kind === "skill" && editable && typeof literal === "string" && edits.skillRevision >= 0
                                         && edits.skillUpdated(nodeId, name)
    readonly property var canvasRow: kind === "canvas" && canvasId !== "" && edits.canvasesRevision >= 0
                                     ? edits.canvasRow(canvasId) : ({})
    readonly property bool canvasMissing: kind === "canvas" && canvasId !== "" && !linked && canvasRow.id === undefined
    // A file's row shows its name, not the folders before it: at the default width a path leaves no room for either.
    // Not a group-set value ("Group: /pics/x.png" keeps its prefix), nor a path that ends in "/".
    readonly property bool nameOnly: kind === "file" && !linked && !onGroup && valueText.indexOf("/") >= 0 && !valueText.endsWith("/")
    // The value shown is cut short (the node is narrow, or only a file's name): the row's tooltip says it whole (CanvasNode.qml).
    readonly property bool valueCut: valueLabel.visible && (valueLabel.truncated || nameOnly)
    // What an empty optional model picker says: a provider's model is "any ready" one, but a model part (Load Models' CLIP-L,
    // Checkpoint, an optional text encoder or VAE) left empty is just not used.
    readonly property string emptyModelText: ["fugue/diffusion-model", "fugue/text-encoder", "fugue/clip-vision", "fugue/vae", "fugue/lora", "fugue/model"]
        .indexOf(String(edits.spec(nodeId, name).type)) >= 0 ? qsTr("None") : qsTr("Any ready model")
    readonly property string valueText: {
        if (linked)
            return edits.source(nodeId, name)
        if (onGroup)
            return port.setOnGroupLinked === true ? qsTr("Group: wired")
                 : qsTr("Group: %1").arg(port.value !== undefined ? port.value : "")
        if (kind === "canvas" && canvasId === "")
            return qsTr("Active canvas")
        if (kind === "canvas")
            return canvasRow.id !== undefined ? qsTr("%1 · pinned").arg(canvasRow.name) : qsTr("%1 (missing)").arg(canvasId)
        if (hashing.error !== undefined)
            return hashing.error
        if (hashing.progress !== undefined)
            return qsTr("Reading model… %1%").arg(Math.floor(hashing.progress * 100))
        if (kind === "model" && (port.value === undefined || port.value === ""))
            return port.grows === true ? "" : port.required ? qsTr("Choose a model") : emptyModelText
        if (kind === "skill")
            return typeof literal !== "string" || literal === "" ? qsTr("Choose a skill")
                 : skillUpdated ? qsTr("Skill updated · %1").arg(literal) : literal
        if (kind === "style")
            return typeof literal === "string" && literal !== "" ? edits.styleName(literal) : qsTr("Choose a style")
        if (kind === "character")
            return typeof literal === "string" && literal !== "" ? literal : qsTr("Choose a character")
        // A multiline well shows all its lines (the card sizes the row for them; the port's `value` is only the first, for a one-line face).
        if (tall && typeof literal === "string")
            return literal
        if (tall && literal === undefined && typeof edits.spec(nodeId, name)["default"] === "string")
            return edits.spec(nodeId, name)["default"]
        return port.value !== undefined ? port.value : ""
    }
    // The glyph after the value (a Lucide name): what a click at the right end opens.
    readonly property string glyph: !editable ? ""
        : kind === "choice" || kind === "model" || kind === "canvas" || kind === "skill" || kind === "style" || kind === "character" ? "chevron-down"
        : kind === "seed" ? "dices"
        : kind === "folder" ? "folder"
        : kind === "file" ? "file"
        : kind === "mask" || kind === "paint" ? "brush"
        : kind === "crop" ? "square-dashed" : ""
    // A 6.2 color (#rrggbb, #rrggbbaa) as QML reads one (#aarrggbb), or `otherwise`.
    function colorOf(text, otherwise) {
        if (!/^#[0-9a-fA-F]{6}([0-9a-fA-F]{2})?$/.test(text))
            return otherwise
        return text.length === 9 ? "#" + text.substr(7, 2) + text.substr(1, 6) : text
    }
    // The text an editor starts from: the whole stored value, not the face's first line.
    function startText() {
        if (kind === "model")
            return literal !== undefined && literal.name !== undefined ? literal.name : ""
        if (typeof literal === "number")
            return edits.numberText(literal)
        if (typeof literal === "string")
            return literal
        // Unset: the whole default, not `port.value`, which is only its first line (a card's face); typing from the first line would
        // store it and lose the rest.
        if (literal === undefined && tall && typeof edits.spec(nodeId, name)["default"] === "string")
            return edits.spec(nodeId, name)["default"]
        if (literal === undefined && port.value !== undefined && port.placeholder !== true)
            return port.value
        return ""
    }

    // Compact: the well is KitWell's own recipe (the kit's rule: fillable is recessed; the same look parameters), drawn by this item itself
    // (a fill, a 1px edge, a gradient for the shadow along the top and the light along the bottom) instead of by a KitWell under it, which
    // would be four more items on every widget of every node; only a widget that is typed into or chosen from has one, a toggle has none.
    readonly property bool fillable: editable && hasWell
    readonly property var pm: look.params
    readonly property color wellBase: Qt.tint(look.kitGroup, Qt.rgba(0, 0, 0, look.light ? pm.wellDarkenLight : pm.wellDarken))
    property Gradient wellGradient: Gradient {
        GradientStop {
            position: 0
            color: Qt.tint(root.wellBase, Qt.rgba(0, 0, 0, root.look.light ? root.pm.wellShadowAlphaLight : root.pm.wellShadowAlpha))
        }
        GradientStop { position: Math.min(0.3, (root.border.width + root.pm.wellShadowHeight) / Math.max(1, root.height)); color: root.wellBase }
        GradientStop { position: 1 - Math.min(0.3, (root.border.width + 1) / Math.max(1, root.height)); color: root.wellBase }
        GradientStop {
            position: 1
            color: Qt.tint(root.wellBase, root.look.light ? Qt.rgba(1, 1, 1, root.pm.wellBottomLightLight) : Qt.rgba(1, 1, 1, root.pm.wellBottomLight))
        }
    }
    radius: compact ? Math.min(pm.cornerWell * look.unit, 0.45 * height) : smallCorner
    color: compact ? (fillable ? wellBase : "transparent") : editable ? wellColor : "transparent"
    gradient: compact && fillable ? wellGradient : null
    border.width: compact && fillable ? 1 : 0
    border.color: Qt.tint(wellBase, Qt.rgba(0, 0, 0, look.light ? 0.03 : 0.06))

    Text {
        id: valueLabel
        objectName: "widgetValue"
        visible: !root.editingText && !(root.compact && root.kind === "toggle" && root.editable)
        anchors.left: parent.left
        anchors.leftMargin: root.valueX
        y: root.tall ? Math.round(1.5 * root.look.unit) + 16 : 0 // under the caption line (#74)
        z: 1
        width: root.width - root.valueX - root.pad - root.decorWidth - (glyphMark.visible ? glyphMark.width + root.look.unit : 0) - root.stepsWidth
        // Under the caption line, 1.5u above the bottom (as above the caption).
        height: root.tall ? root.height - y - Math.round(1.5 * root.look.unit) : root.height
        verticalAlignment: root.tall ? Text.AlignTop : Text.AlignVCenter
        horizontalAlignment: root.tall ? Text.AlignLeft : Text.AlignRight
        text: root.nameOnly ? root.valueText.slice(root.valueText.lastIndexOf("/") + 1) : root.valueText
        wrapMode: root.tall ? Text.Wrap : Text.NoWrap
        maximumLineCount: root.tall ? Math.max(1, Math.floor(height / 16)) : 1
        lineHeightMode: root.tall ? Text.FixedHeight : Text.ProportionalHeight
        lineHeight: root.tall ? 16 : 1
        // A path, a model, a linked source or any value ending in a file extension keeps its end (the file, Q4_K_M, fp8,
        // .gguf): a node is never widened for it, and the row's tooltip shows the whole text (`valueCut`).
        // A seed keeps its end, where one seed differs from the next (a step of 1 changes only that); the tooltip has the whole number.
        elide: root.tall ? Text.ElideRight
               : root.linked || root.kind === "file" || root.kind === "folder" || root.kind === "model" && root.literal !== undefined
                 || /\.(?=\w*[a-z])\w{2,11}$/i.test(root.valueText)
               ? Text.ElideMiddle : root.kind === "seed" && /^[0-9]+$/.test(root.valueText) ? Text.ElideLeft : Text.ElideRight
        textFormat: Text.PlainText
        color: root.hashing.error !== undefined || root.canvasMissing ? root.look.error
               : root.linked || root.onGroup || root.isDefault || root.kind === "model" && root.literal === undefined
                 || root.kind === "canvas" && root.canvasId === ""
               ? root.look.label : root.look.text
        font.pixelSize: root.labelPx
        font.weight: root.tall ? Font.Normal : Font.Medium
        font.italic: root.linked || root.onGroup
        font.features: { "tnum": 1 }
    }
    // "+N lines" at the right of the caption line while a multiline well cuts its text (#715): MoreLines.qml, made the first time
    // the well is cut (a resting card, and a well that fits, cost nothing more).
    property bool moreMade: false
    readonly property bool cutShort: tall && valueLabel.truncated && !editingText
    onCutShortChanged: makeMore()
    function makeMore() {
        if (cutShort && !moreMade) {
            moreMade = true
            make("MoreLines.qml", { label: valueLabel })
        }
    }
    Glyph {
        id: glyphMark
        visible: root.glyph !== "" && !root.editingText
        anchors.right: parent.right
        anchors.rightMargin: root.pad + root.decorWidth
        anchors.verticalCenter: parent.verticalCenter
        z: 1
        name: root.glyph
        look: root.look
        color: root.look.label
        font.pixelSize: 12
    }

    // The button at the end of a row: Paste on a Load Image's file, Crop on its Paint mask. One Loader for both, so a widget
    // costs the same items with or without one (the canvas's item budget).
    Loader {
        id: pasteLoader
        active: root.pasteable || root.cropButton
        z: 2
        sourceComponent: root.pasteable ? pasteComponent : cropComponent
    }
    Component {
        id: pasteComponent
        Rectangle {
            objectName: "pasteImageButton"
            visible: !root.editingText
            x: root.mirrored ? root.pad : root.width - root.pad - width
            y: 2
            width: root.pasteWidth
            height: root.height - 4
            radius: root.smallCorner
            color: pasteArea.containsMouse ? root.look.selectedRow : "transparent"
            border.color: root.look.hairline
            Text {
                textFormat: Text.PlainText
                anchors.centerIn: parent
                text: qsTr("Paste")
                color: root.look.label
                font.pixelSize: root.labelPx
            }
            MouseArea {
                id: pasteArea
                anchors.fill: parent
                containmentMask: CardTopMask { item: pasteArea; card: root.card }
                hoverEnabled: true
                onClicked: root.edits.pasteImage(root.nodeId)
            }
        }
    }
    Component {
        id: cropComponent
        Rectangle {
            id: cropMark
            readonly property bool set: root.port.crop !== undefined && root.port.crop !== ""
            objectName: "cropImageButton"
            x: root.mirrored ? root.pad : root.width - root.pad - width
            y: 2
            width: root.pasteWidth
            height: root.height - 4
            radius: root.smallCorner
            color: cropArea.containsMouse || set ? root.look.selectedRow : "transparent"
            border.color: set ? root.look.accent : root.look.hairline
            property bool opened: false // the tip is not left over the window a click opened
            ToolTip.visible: cropArea.containsMouse && !opened
            ToolTip.delay: root.look.tooltipDelay
            ToolTip.text: set ? qsTr("Cropped to %1").arg(root.port.crop) : qsTr("Crop the picture")
            Text {
                textFormat: Text.PlainText
                anchors.centerIn: parent
                text: qsTr("Crop")
                color: cropMark.set ? root.look.text : root.look.label
                font.pixelSize: root.labelPx
            }
            MouseArea {
                id: cropArea
                anchors.fill: parent
                containmentMask: CardTopMask { item: cropArea; card: root.card }
                hoverEnabled: true
                onExited: cropMark.opened = false
                onClicked: {
                    cropMark.opened = true
                    root.keyHome = null
                    root.giveFocusBack()
                    if (root.canvasView)
                        root.canvasView.openCrop(root.nodeId)
                }
            }
        }
    }

    // Made once, only for the widgets that have one.
    function make(file, properties) {
        return Qt.createComponent(file).createObject(root, Object.assign({ host: root }, properties || {}))
    }
    Component.onCompleted: {
        // A slider keeps its fill while linked (hidden), so it shows again when unlinked.
        if (kind === "slider")
            make("SliderFill.qml")
        if (!editable)
            return
        if (kind === "toggle")
            make("ToggleSwitch.qml")
        else if (kind === "color")
            make("ColorSwatch.qml")
        makeMore()
        makeSteps()
    }
    // A Fixed seed's − and +, made the first time they show (SeedSteps.qml).
    property bool stepsMade: false
    onSteppableChanged: makeSteps()
    function makeSteps() {
        if (steppable && !stepsMade) {
            stepsMade = true
            make("SeedSteps.qml")
        }
    }
    // The room at the caption line's end the expand button takes (#715): "+N lines" stays clear of it, hovered or not, so it does not jump.
    readonly property real expandRoom: tall && editable && canvasView && canvasView.openText !== undefined ? 24 + 2 : 0
    property bool chevronsMade: false

    MouseArea {
        id: mouse
        objectName: "widgetMouse"
        anchors.fill: parent
        containmentMask: CardTopMask { item: mouse; card: root.card }
        enabled: (root.editable || root.onGroup) && !root.editingText
        hoverEnabled: !root.onGroup && (root.kind === "spin" || root.tall)
        preventStealing: true
        cursorShape: root.onGroup ? Qt.PointingHandCursor
                   : root.kind === "spin" || root.kind === "slider" ? Qt.SizeHorCursor
                   : root.typed ? Qt.IBeamCursor : Qt.PointingHandCursor
        property real pressX: 0
        property real startNumber: 0
        property bool dragging: false

        onContainsMouseChanged: {
            if (containsMouse && !root.chevronsMade) {
                root.chevronsMade = true
                // A spin's chevrons and a multiline well's expand button (#715) appear on the first hover.
                if (root.kind === "spin")
                    root.make("SpinChevrons.qml", { mouse: mouse })
                else if (root.tall && root.editable)
                    root.make("ExpandButton.qml", { mouse: mouse })
            }
        }
        onPressed: event => {
            // Any edit in progress ends first, as a press on the canvas would end it.
            root.keyHome = null
            root.giveFocusBack()
            pressX = event.x
            startNumber = root.number
            dragging = false
        }
        onPositionChanged: event => {
            if (!pressed || root.onGroup || (root.kind !== "spin" && root.kind !== "slider"))
                return
            if (!dragging && Math.abs(event.x - pressX) < Application.styleHints.startDragDistance)
                return
            if (!dragging) {
                dragging = true
                root.edits.begin(root.nodeId, root.name)
            }
            if (root.kind === "spin") // scrub: a step per 6 units, towards the end raising it
                root.edits.previewValue(root.edits.stepped(root.nodeId, root.name, startNumber,
                                                           Math.round((root.fromStart(event.x) - root.fromStart(pressX)) / 6)))
            else
                root.edits.previewValue(root.edits.valueAt(root.nodeId, root.name, root.fromStart(event.x) / root.width))
        }
        onReleased: event => {
            if (dragging) {
                dragging = false
                root.edits.finish()
                return
            }
            root.clicked(event.x, event.y)
        }
        onCanceled: {
            if (dragging)
                root.edits.finish()
            dragging = false
        }
    }

    // x, y: where the press was in the well; a multiline field puts its caret there (a Tab into it has none: the caret goes to the end).
    function clicked(x, y) {
        if (onGroup) {
            if (canvasView)
                canvasView.model.groups.leaveGroup() // up to the group's card, selected
            return
        }
        const buttons = pasteable ? pasteWidth + pad : 0
        const along = fromStart(x) // from the start edge: the left, the right right to left
        const atEnd = along > width - glyphZone - buttons && along <= width - buttons
        switch (kind) {
        case "spin":
            if (along < glyphZone)
                return edits.setValue(nodeId, name, edits.stepped(nodeId, name, number, -1))
            if (atEnd)
                return edits.setValue(nodeId, name, edits.stepped(nodeId, name, number, 1))
            return openEditor()
        case "toggle":
            return edits.setValue(nodeId, name, !on)
        case "mask": // the whole row is the Paint mask button (spec 14.4): the editor opens on the node's picture
            return canvasView ? canvasView.openMask(nodeId) : undefined
        case "crop": // Load Image's crop: the Crop node's window on the file (spec 14.1)
            return canvasView ? canvasView.openCrop(nodeId) : undefined
        case "paint": // likewise (#181): the paint window, on the node's picture or a blank canvas
            return canvasView ? canvasView.openPaint(nodeId) : undefined
        case "choice":
            return openMenu(choiceEntries())
        case "skill":
            return openMenu(skillEntries())
        case "style":
            return openMenu(edits.styles(nodeId, name), "style")
        case "character":
            return openMenu(edits.characters(nodeId, name))
        case "canvas":
            return openMenu(canvasEntries(), "canvases")
        case "seed":
            return atEnd ? openMenu(seedEntries()) : openEditor()
        case "model":
            edits.requestModels(nodeId, name)
            placeFilter = edits.runPlace(nodeId, name) // the menu opens on where the node runs (#848)
            return openMenu(null)
        case "file":
        case "folder":
        case "color":
            if (atEnd && pasteable)
                return openMenu(inputEntries())
            return atEnd ? openDialog() : openEditor()
        default:
            return openEditor(x, y)
        }
    }

    // --- typing ---

    function openEditor(atX, atY) {
        if (editor)
            return
        error = ""
        // The multiline editor opens over the rows below: lift this row above them.
        if (row)
            row.z = 2
        editor = kind !== "multiline" ? make("FieldEditor.qml")
               : make("AreaEditor.qml", atX === undefined || atY === undefined ? {} : { caretX: atX, caretY: atY })
    }
    function closeEditor() {
        error = ""
        const closing = editor
        editor = null
        if (row)
            row.z = 0
        if (closing)
            closing.destroy()
    }
    // Tab and Shift+Tab: the next or previous typed field of this node.
    function focusNeighbour(step) {
        if (tabTo)
            return tabTo(step)
        if (!nodeItem)
            return false
        const fields = []
        for (const r of nodeItem.children)
            for (const c of r.children)
                if (c.objectName === "widgetLoader" && c.item && c.item.typed && c.item.editable)
                    fields.push(c.item)
        fields.sort((a, b) => a.port.y - b.port.y)
        const at = fields.indexOf(root)
        if (fields.length < 2 || at < 0)
            return false
        fields[(at + step + fields.length) % fields.length].openEditor()
        return true
    }
    // The focus goes back to the canvas. A field still holding it gives it up first: the
    // canvas is its focus scope, so forceActiveFocus alone would hand focus back to the field.
    function giveFocusBack() {
        if (Window.activeFocusItem)
            Window.activeFocusItem.focus = false
        const home = keyHome ?? canvasView
        if (home)
            home.forceActiveFocus()
    }

    // --- menus ---

    function choiceEntries() {
        const spec = edits.spec(nodeId, name)
        const current = typeof literal === "string" ? literal : spec["default"]
        return (spec.choices || []).map(c => ({ text: c, value: c, checked: c === current }))
    }
    function skillEntries() {
        return edits.skills(nodeId, name) // never empty: Fugue has its own
    }
    // The canvas picker (#211): this root's canvases and the two ways to make one, the rows every canvas menu has
    // (canvasMenu.js); a stored id this root has none of heads the list, checked and dimmed, and says so: the list is
    // still there to replace it. A Canvas Region can also drag its rectangle out on the canvas (#213).
    function canvasEntries() {
        const entries = CanvasMenu.entries(edits.canvases(), canvasId, canvasMissing ? canvasId : "", true)
        if (edits.regionState(nodeId).ok === true)
            entries.push({ text: qsTr("Pick region…"), value: { action: "region" }, keep: true,
                           enabled: !canvasMissing,
                           note: qsTr("Drag the rectangle on the canvas instead of typing X, Y, Width and Height.") })
        return entries
    }
    function seedEntries() {
        const mode = edits.seedMode(nodeId, name)
        return [{ text: qsTr("Fixed"), value: "fixed", checked: mode === "fixed" },
                { text: qsTr("Randomize each run"), value: "random", checked: mode === "random" },
                { text: qsTr("Increment after each run"), value: "increment", checked: mode === "increment" }]
    }
    function modelEntries() {
        const entries = []
        const spec = edits.spec(nodeId, name)
        const current = literal !== undefined ? literal.name : undefined
        const currentHash = literal !== undefined ? literal.hash : undefined
        if (spec.optional)
            entries.push({ text: emptyModelText, value: { unset: true }, checked: current === undefined })
        // Grouped by provider instance (this machine, a paired host), each under its name. A
        // model that is not ready says so, and its note says how to make it ready: Fugue never
        // starts one by itself (8.4). Then the files on disk, under the folder each is in.
        // Judged files (#85, #86): for a text encoder, VAE or LoRA of a picked diffusion model,
        // those that fit it first under "Fits <model>", the others under "Other", dimmed when
        // they do not fit (one whose header tells nothing is not); for a diffusion model, the
        // files the helper cannot load under "Other", dimmed, with why. Offered models keep
        // their place.
        let listed = edits.models(nodeId, name, shownPlace())
        // The catalog's models not on disk come last, under "Download" (#134).
        const downloadable = listed.filter(m => m.catalog === true)
        listed = listed.filter(m => m.catalog !== true)
        // The family filter (#370): files of one model family (engine/model_family.h), the providers' models
        // and files of no family always. Offered when the files make two or more families, or one is chosen.
        const families = familiesOf(listed)
        if (familyFilter !== "" && !families.includes(familyFilter))
            familyFilter = ""
        // Its row is last, beside "Type a name…": the first row stays the file Enter picks.
        const familyRow = families.length > 1 || familyFilter !== ""
                          ? { text: qsTr("Family: %1").arg(familyFilter !== "" ? familyFilter : qsTr("All")), value: { familyMenu: true }, keep: true }
                          : null
        if (familyFilter !== "")
            listed = listed.filter(m => (m.path === undefined && m.remote !== true) || m.family === familyFilter)
        // Files of a family sit together, under its name, their quantizations beside each other.
        const byFamily = (a, b) => ((a.path === undefined && a.remote !== true) || (b.path === undefined && b.remote !== true) || a.family === b.family) ? 0
                                   : a.family === "" ? 1 : b.family === "" ? -1 : (a.family < b.family ? -1 : 1)
        listed = listed.map((m, i) => ({ m: m, i: i })).sort((a, b) => byFamily(a.m, b.m) || a.i - b.i).map(x => x.m)
        const fitsFor = edits.fitsModel(nodeId, name)
        const anyFits = listed.some(m => m.fits === true)
        const isOther = m => m.path !== undefined && (anyFits ? m.fits !== true : m.fits === false)
        listed = listed.filter(m => !isOther(m)).concat(listed.filter(isOther))
        // The files of a paired host (#735) come below the local ones, each family's under "On <host>".
        // Then this computer's files the host would take by upload (#1148): last, under their own heading.
        listed = listed.filter(m => m.remote !== true && m.uploadTo === undefined).concat(listed.filter(m => m.remote === true),
                                                                                           listed.filter(m => m.uploadTo !== undefined))
        // The rows are made one model at a time by modelRows(), its `m` and `state` plain var: qmllint takes ~20 s
        // over this loop with `m` inferred from the list's type (2026-11-25).
        const state = { group: null, other: false, fitsShown: false, currentMarked: false,
                        anyFits: anyFits, fitsFor: fitsFor, current: current, currentHash: currentHash }
        for (const m of listed)
            modelRows(entries, m, state, isOther(m) && m.uploadTo === undefined)
        if (downloadable.length > 0)
            entries.push({ text: qsTr("Download"), heading: true, enabled: false })
        // The row says the size; the note, what it is and its license; a filter also reads `keywords`.
        // Picking one asks first (the license, the source), it never downloads by itself.
        for (const m of downloadable)
            entries.push({ text: m.title, detail: sizeText(m.size), note: m.detail + "\n" + m.note,
                           keywords: m.keywords, value: { download: m.id } })
        if (edits.modelsLoading(nodeId, name))
            entries.push({ text: qsTr("Looking for models…"), enabled: false })
        else if (listed.length === 0 && downloadable.length === 0)
            entries.push({ text: edits.modelsEmptyText(nodeId, name), enabled: false, note: "" })
        if (familyRow)
            entries.push(familyRow)
        entries.push({ text: qsTr("Type a name…"), value: { typeName: true }, keep: true })
        return entries
    }
    // The rows of one model: the headings it opens (Other, Fits, its folder or provider), then its own row. `state` carries
    // what the earlier models decided (group, other, fitsShown, currentMarked) and what is the same for all.
    function modelRows(entries: var, m: var, state: var, other: bool): void {
        if (other && !state.other) {
            state.other = true
            entries.push({ text: qsTr("Other"), heading: true, enabled: false })
        }
        if (state.anyFits && m.fits === true && !state.fitsShown) {
            state.fitsShown = true
            state.group = m.folder // one heading for them all
            entries.push({ text: qsTr("Fits %1").arg(state.fitsFor), heading: true, enabled: false })
        }
        const uploaded = m.uploadTo !== undefined
        const heading = m.remote === true ? qsTr("On %1").arg(m.host) : uploaded ? qsTr("This computer") : m.path !== undefined ? (m.family ? m.family : m.folder) : m.provider
        // A paired host's files always have their own "On <host>" heading, whatever "Other" or "Fits" came before (#735), and so do the files uploaded to it (#1148).
        if (heading !== state.group && (m.remote === true || uploaded || (!state.other && !(state.anyFits && m.fits === true)))) {
            state.group = heading
            entries.push({ text: heading, heading: true, enabled: false })
        }
        if (m.remote === true) {
            // A file on a paired helper (#735): its hash names it, so the model in use is found by that when both are known.
            const isRemoteCurrent = !state.currentMarked && state.current !== undefined
                                    && (state.currentHash !== undefined && m.handle.hash !== undefined ? m.handle.hash === state.currentHash
                                                                                                       : m.name === state.current)
            if (isRemoteCurrent)
                state.currentMarked = true
            entries.push({ text: m.title, detail: notAtText(m) + (m.family ? m.family + "  " : "") + formatText(m) + sizeText(m.size),
                           tip: whereTip(m), keywords: m.fullName,
                           value: { remote: m.handle, host: m.host }, place: "host", placeHost: m.host, note: m.note,
                           checked: isRemoteCurrent })
            return
        }
        if (m.path !== undefined) {
            // The file a stored handle names: by its hash when both are known, else by its name (a file Fugue
            // has not hashed yet has none, and the list must still open on the model in use, highlighted).
            // One entry only, the first. The recommended file says why (#370), the star is in its detail.
            const recommended = m.recommended === true
            const isCurrent = !state.currentMarked && state.current !== undefined
                              && (state.currentHash !== undefined && m.handle.hash !== undefined ? m.handle.hash === state.currentHash
                                                                                                 : m.name === state.current)
            if (isCurrent)
                state.currentMarked = true
            entries.push({ text: m.title, detail: notAtText(m) + (recommended ? qsTr("Recommended") + "  " : "") + formatText(m) + sizeText(m.size),
                           tip: whereTip(m), keywords: m.fullName,
                           value: { disk: m.path }, dim: m.fits === false,
                           place: "local", note: m.fitNote ? m.fitNote : (m.engineNote ? m.engineNote : (recommended ? m.recommendedWhy : "")),
                           checked: isCurrent })
            return
        }
        // Where it lives (#164): a paired host's model says so, dimmed "host offline" when the
        // host does not answer; one served on this machine is local.
        const status = m.hostOffline ? qsTr("host offline")
                       : m.status === "ready" ? "" : m.status === "loading" ? qsTr("loading") : qsTr("not running")
        entries.push({ text: m.title, detail: status, note: m.note, value: { handle: m.handle },
                       place: m.cloud ? "cloud" : m.host !== "" ? "host" : "local", placeHost: m.cloud ? m.cloud : m.host, dim: m.hostOffline,
                       checked: m.name === state.current && state.currentHash === undefined })
    }
    // A file that is not where the node runs says so first in its detail ("Not on gx10  "), as the model library marks one (#848).
    function notAtText(m: var): string {
        return m.notAt ? m.notAt + "  " : ""
    }
    // The tooltip: the file's name, and where it is when a host has files ("On: this computer, gx10 (by name)").
    function whereTip(m: var): string {
        return m.where ? m.fullName + "\n" + qsTr("On: %1").arg(m.where) : m.fullName
    }
    // The file format's tag before the size ("GGUF  "), so two files that differ only by extension read apart (#840).
    function formatText(m: var): string {
        return m.format ? m.format + "  " : ""
    }
    // The model families of the listed files, in order of first appearance.
    function familiesOf(files) {
        const out = []
        for (const m of files)
            if ((m.path !== undefined || m.remote === true) && m.family && !out.includes(m.family))
                out.push(m.family)
        return out.sort()
    }
    // The family the model menu is narrowed to; "" shows every file. Kept while the widget lives.
    property string familyFilter: ""
    // The place the model menu is narrowed to (#848): a chip's id ("" All, "computer", "host:<name>"), set to where the node runs as the
    // menu opens. A place with no chip (no host has files, or not that one) shows every file.
    property string placeFilter: ""
    function shownPlace(): string {
        return edits.modelPlaces(nodeId, name).some(c => c.id === placeFilter) ? placeFilter : ""
    }
    // The chips above the model menu: the places, the one shown checked; none while no host has a file of the type.
    function placeChips(): var {
        const shown = shownPlace()
        return edits.modelPlaces(nodeId, name).map(c => ({ id: c.id, text: c.label + " · " + c.count, tip: c.why, off: c.off,
                                                            checked: c.id === shown }))
    }
    // The choices of the family menu: All, then each family of the files with its count.
    function familyEntries() {
        const files = edits.models(nodeId, name, shownPlace()).filter(m => m.path !== undefined || m.remote === true)
        const entries = [{ text: qsTr("All families"), detail: String(files.length), value: { family: "" }, checked: familyFilter === "" }]
        for (const family of familiesOf(files))
            entries.push({ text: family, detail: String(files.filter(m => m.family === family).length), value: { family: family },
                           checked: family === familyFilter })
        return entries
    }
    // A model file's size as people read it: "6.2 GB", "335 MB".
    function sizeText(bytes) {
        const gb = bytes / 1e9
        return gb >= 1 ? qsTr("%1 GB").arg(gb.toFixed(1)) : qsTr("%1 MB").arg(Math.max(1, Math.round(bytes / 1e6)))
    }
    // A Load Image's picker: the file browser, then the images last pasted or dropped.
    function inputEntries() {
        const entries = [{ text: qsTr("Browse files…"), value: { browse: true } }]
        for (const input of edits.recentInputs())
            entries.push({ text: input.name, thumbnail: input.url, value: { recent: input.path } })
        return entries
    }
    function picked(value) {
        if (kind === "file") {
            if (value.browse)
                return openDialog()
            return edits.useInput(nodeId, value.recent)
        }
        switch (kind) {
        case "canvas":
            if (value.action === "new")
                return picker().askNewCanvas()
            if (value.action === "import")
                return picker().askPicture()
            if (value.action === "region")
                return canvasView ? canvasView.openRegion(nodeId) : undefined
            if (value.active)
                return edits.setValue(nodeId, name, "")
            return edits.setValue(nodeId, name, value.id)
        case "skill":
            if (value.copy)
                return error = edits.copySkill(nodeId, name)
            if (value.keep)
                return error = edits.keepSkill(nodeId, name)
            if (value.view)
                return canvasView ? canvasView.openSkill(nodeId, name) : undefined
            if (value.folder)
                return error = edits.openSkillFolder(nodeId, name)
            return edits.setValue(nodeId, name, value)
        case "choice":
        case "character":
            return edits.setValue(nodeId, name, value)
        case "style":
            return edits.pickStyle(nodeId, name, value)
        case "seed":
            return edits.setSeedMode(nodeId, name, value)
        case "model":
            if (value.unset)
                return edits.unset(nodeId, name)
            if (value.typeName)
                return openEditor()
            if (value.familyMenu)
                return openMenu(familyEntries(), "family")
            if (value.family !== undefined) {
                familyFilter = value.family
                return openMenu(null, "")
            }
            if (value.download !== undefined)
                return picker().confirmDownload(value.download)
            if (value.disk !== undefined)
                return edits.setDiskModel(nodeId, name, value.disk)
            if (value.remote !== undefined)
                return edits.setRemoteModel(nodeId, name, value.remote, value.host)
            return edits.setModel(nodeId, name, value.handle)
        }
    }

    // Menus and pickers live in WidgetPicker.qml, loaded on the first use: they need Qt Quick
    // Controls and Dialogs, which a widget at rest should not pay for.
    property Item pickers: null
    // Menus of this widget that are open: the row's tooltip stays away (CanvasNode.qml).
    property int menusOpen: 0
    function picker() {
        if (!pickers)
            pickers = Qt.createComponent("WidgetPicker.qml").createObject(root, { host: root })
        return pickers
    }
    // `entries` null: the model list, kept current while models arrive. `follow` names what else
    // keeps the open menu current: "canvases".
    function openMenu(entries, follow) { picker().openMenu(entries, follow || "") }
    function openDialog() { picker().openDialog() }
}
