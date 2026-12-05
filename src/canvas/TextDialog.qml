pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue

// The text window (#715, spec 6.2): a node's text input in a larger, movable and resizable window, for reading and editing a long
// prompt at a comfortable size at any canvas zoom. A pop-up in LargeViewDialog's family (the same surface and bar button) but not
// modal: the canvas behind it keeps its mouse and keeps updating while a run goes, and Ctrl+Enter runs the workflow from inside it.
// `openFor(node, input)` opens it (the expand button of a multiline field, Alt+T, the node menu's Edit text…); it is made on the first
// use and keeps its place and size afterwards.
//
// The text is the input's literal, written as it is typed through WidgetEdit's session (`typeInto`, edit.h), so a visit is one undo step
// for the input; Tab goes to the node's next text input (Shift+Tab back), which ends that input's step as the inline editor's Tab does,
// and the title follows. Escape or the close button ends it and keeps the text (a prompt is never lost to a key). Another edit made on
// the canvas meanwhile (a run advancing a seed, an undo) ends the session; the next key begins a new one, so no text goes to the
// wrong input. A linked input shows the text its source made in its last run, read-only, with Go to source.
//
// It has three kinds of subject (#715 slice 5), set by the call that opens it: a node's text input (`openFor`, above), a node's text
// result (`openForResult`: a double-click on its excerpt; the whole text, read-only, following the node's runs), and an App form's text
// field (`openForField`: the form's own value, `AppView.setValue` as it is typed; the form has no undo, so there is no step to keep and
// nothing to end, and Escape keeps the text as everywhere). The fourth is a note's Markdown (`openForNote`, spec 4.5): written to the
// comment as it is typed, one undo step for the visit, with the note drawn as it will be in a preview under the text. The fifth is the
// skill a node follows (`openForSkill`, #945): its SKILL.md as plain text, read-only, with where it is from, its other files and its folder.
Popup {
    id: root
    objectName: "textDialog"
    readonly property CanvasLook look: App.theme.look
    property WidgetEdit edits: null
    property CanvasModel canvasModel: null
    property AppView appView: null
    // "input" (a node's text input), "result" (a node's text result, read-only), "form" (an App form's field), "note" (a canvas note) or
    // "skill" (the skill of a node's `skill` input, read-only).
    property string mode: ""
    property string nodeId
    property string inputName
    // The App form's field being edited ({key, label, multiline}): a field that is not `multiline` is one line that wraps, as in the form.
    property var field: ({})
    // A form's field that is not `multiline`, and a node's `line` input (Tab and Edit text… reach those too): one line, no Enter.
    readonly property bool singleLine: mode === "form" ? field.multiline !== true : mode === "input" && current.widget === "line"

    // The subject's text inputs ([{name, label, widget, linked, syntax}]: a node's, or the one result or form field) and the one shown.
    property var inputs: []
    readonly property int index: {
        for (let i = 0; i < inputs.length; ++i)
            if (inputs[i].name === inputName)
                return i
        return -1
    }
    readonly property var current: index >= 0 ? inputs[index] : ({ name: "", label: "", widget: "line", linked: false, syntax: "" })
    readonly property bool linked: current.linked
    // Nothing is typed: a linked input shows its source's text, and a result is only read.
    readonly property bool readOnly: linked || mode === "result" || mode === "skill"
    readonly property var skill: stamp >= 0 && root.opened && mode === "skill" ? edits.skillView(nodeId, inputName) : ({ canOpen: false })
    // Re-read the linked input's source when the run state or the document changes.
    property int stamp: 0
    readonly property var source: stamp >= 0 && root.opened && linked ? edits.linkedText(nodeId, inputName) : ({ linked: false })
    readonly property string title: mode === "form" || mode === "note" || !canvasModel ? current.label : canvasModel.nodeTitle(nodeId) + " · " + current.label
    readonly property string shownText: linked ? (source.has ? source.text : "") : edit.text
    // The text is being typed or set by the window itself: a document change it made is not an outside edit.
    property bool busy: false
    // The text as last loaded or typed: a change that leaves it so is the highlighter's formatting, not a key.
    property string known: ""
    // Why the text typed is not a value, and the node's own error under it (a run's or a check's).
    property string typedError: ""
    readonly property string nodeError: mode === "input" && stamp >= 0 && root.opened ? canvasModel.runError(nodeId) : ""

    readonly property real u: look.unit
    readonly property int textPx: Math.round(look.textSize * 14 / 12) // the 14 px interface text at the default size
    readonly property real lineRatio: 1.5

    // The place and size it keeps between visits; the window may be smaller than they say.
    property real wantWidth: Math.round(ruler.width + 2 * padding + 2 * 2 * u + 2.5 * u)
    property real wantHeight: Math.round(0.62 * (parent ? parent.height : 600))
    readonly property real minWidth: 40 * u
    readonly property real minHeight: 36 * u

    parent: Overlay.overlay
    width: Math.max(minWidth, Math.min(wantWidth, parent.width - 2 * u))
    height: Math.max(minHeight, Math.min(wantHeight, parent.height - 2 * u))
    padding: 2 * u
    modal: false
    dim: false
    focus: true
    enter: null
    exit: null
    closePolicy: Popup.NoAutoClose

    TextMetrics {
        id: ruler
        font.pixelSize: root.textPx
        text: "n".repeat(72) // about 72 characters wide
    }

    // The text inputs of a subject: of mode `m` on `node`, or of the form's `formField`.
    function inputsOf(m, node, formField) {
        if (m === "form")
            return [{ name: formField.key, label: formField.label, widget: "multiline", linked: false, syntax: "" }]
        if (m === "note")
            return canvasModel.hasNote(node) ? [{ name: node, label: qsTr("Note"), widget: "multiline", linked: false, syntax: "" }] : []
        if (m === "skill") {
            const input = formField.key || edits.skillInput(node)
            const name = input ? String(edits.value(node, input) ?? "") : ""
            return name !== "" ? [{ name: input, label: name, widget: "multiline", linked: false, syntax: "" }] : []
        }
        if (m === "result") {
            const result = canvasModel.resultText(node)
            return result.has ? [{ name: result.output, label: result.label, widget: "multiline", linked: false, syntax: "" }] : []
        }
        return edits.textInputs(node)
    }
    function inputList() { return inputsOf(mode, nodeId, field) }

    // The text window on a node's text input (`input` empty: its first multiline one).
    function openFor(node, input) { show("input", node, input, null, {}) }
    // ... on the whole text a node's last run made (read-only).
    function openForResult(node) { show("result", node, "", null, {}) }
    // ... on the skill a node's `skill` input names (read-only).
    function openForSkill(node, input) { show("skill", node, input, null, { key: input }) }
    // ... on a canvas note's Markdown.
    function openForNote(note) { show("note", note, note, null, {}) }
    // ... on an App form's text field, `field` being the form's own ({key, label, multiline}).
    function openForField(form, formField) { show("form", "", formField.key, form, formField) }
    // The visit on show ends first, while nodeId, inputName and mode are still its: its undo step is closed before another subject loads.
    function retire() {
        if (opened)
            finishSession()
    }
    // A subject with no text input leaves the window as it is.
    function show(newMode, node, input, form, formField) {
        const list = inputsOf(newMode, node, formField)
        const wanted = list.find(i => i.name === input) || list.find(i => i.widget === "multiline") || list[0]
        if (!wanted)
            return
        retire()
        mode = newMode
        if (form)
            appView = form
        field = formField
        nodeId = node
        inputs = list
        inputName = wanted.name
        load()
        if (!opened) {
            x = Math.round((parent.width - width) / 2)
            y = Math.round((parent.height - height) / 2)
            open()
        }
        edit.forceActiveFocus()
    }
    // The text window's text from the document.
    function startText() {
        if (mode === "form") {
            const kept = appView.valueOf(inputName)
            return kept === undefined || kept === null ? "" : String(kept)
        }
        if (mode === "skill") {
            const view = edits.skillView(nodeId, inputName)
            return view.has ? view.text : view.error
        }
        if (mode === "result")
            return canvasModel.resultText(nodeId).text ?? ""
        if (mode === "note")
            return canvasModel.noteText(nodeId)
        const value = edits.value(nodeId, inputName)
        if (typeof value === "string")
            return value
        const given = edits.spec(nodeId, inputName)["default"]
        return typeof given === "string" ? given : ""
    }
    function load() {
        busy = true
        typedError = ""
        edit.text = linked ? (source.has ? source.text : "") : startText()
        TextLines.setLineHeight(edit.textDocument, lineRatio)
        edit.cursorPosition = mode === "skill" ? 0 : edit.length // instructions are read from the top
        known = edit.text
        busy = false
    }
    // The text as typed, to where this subject keeps it; returns why not (the document's own reason), or empty.
    function type(text) {
        if (mode === "form") {
            appView.setValue(inputName, text)
            return ""
        }
        if (mode === "note") {
            canvasModel.typeNote(nodeId, text)
            return ""
        }
        return edits.typeInto(nodeId, inputName, text)
    }
    function finishSession() {
        if (mode === "note")
            canvasModel.endNoteEdit()
        else if (mode === "input")
            edits.finishInto(nodeId, inputName)
    }
    // Tab (1) and Shift+Tab (-1): the next text input of the node. With one only, the focus moves on in the window.
    // Past the last input (or before the first) it goes on to the window's buttons, and Tab from them comes back to the text.
    function step(by) {
        const edge = by > 0 ? index === inputs.length - 1 : index === 0
        if (inputs.length < 2 || edge) {
            if (inputs.length >= 2)
                finishSession()
            const list = buttons()
            if (list.length > 0)
                list[by > 0 ? 0 : list.length - 1].forceActiveFocus(by > 0 ? Qt.TabFocusReason : Qt.BacktabFocusReason)
            return
        }
        finishSession()
        inputName = inputs[(index + by + inputs.length) % inputs.length].name
        load()
        edit.forceActiveFocus()
    }
    // The window's buttons in Tab order, and Tab on one: the next button; past the last (or before the first) the text again.
    function buttons() {
        return [goButton, keepButton, folderButton, closeButton].filter(b => b.visible && b.enabled)
    }
    function walkButtons(forward) {
        const list = buttons()
        const at = list.indexOf(root.contentItem.Window.activeFocusItem)
        if (at < 0) { // the focused button went (Go to source after a link was taken out): the text takes the focus
            edit.forceActiveFocus()
            return
        }
        const to = at + (forward ? 1 : -1)
        ;(to >= 0 && to < list.length ? list[to] : edit).forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
    }
    // The node, its input or its link changed under the window: follow, or close when the input is gone.
    function refresh() {
        if (!opened)
            return
        inputs = inputList()
        if (index < 0) {
            close()
            return
        }
        stamp++
        // The text the window holds follows the document (an undo, a link made) unless it is being typed, or holds a text the
        // document refused (the person's own, kept with its error).
        if (busy || typedError !== "")
            return
        const text = linked ? (source.has ? source.text : "") : startText()
        if (text !== edit.text)
            load()
    }

    onClosed: {
        finishSession()
        busy = true // emptying the field is not a typed change
        edit.text = ""
        known = ""
        busy = false
    }
    Connections {
        target: root.edits
        function onGraphChanged() { root.refresh() }
    }
    Connections {
        target: root.canvasModel
        // A note that went (an undo) closes the window, and an undo of its text shows here.
        function onFramesChanged() { if (root.mode === "note") root.refresh() }
        function onScopeChanged() { root.refresh() }
        function onDocumentReset() { root.close() }
    }
    // A run or an edit anywhere else on the canvas does not touch this text: only the rows of the node shown, and of the node a linked
    // input takes its text from, are looked at (a result of up to 200,000 characters is not copied for every other node's progress).
    Connections {
        target: root.mode !== "form" && root.canvasModel ? root.canvasModel.nodes : null
        function onDataChanged(topLeft, bottomRight) {
            if (!root.opened)
                return
            const watched = [root.nodeId, root.source.source || ""]
            const nodes = root.canvasModel.nodes
            for (let row = topLeft.row; row <= bottomRight.row; ++row)
                if (watched.includes(nodes.idAt(row))) {
                    root.refresh()
                    return
                }
        }
    }
    // The form's value changed by itself (Reuse inputs, a sample, another tab) or in the field under the window: the window follows, unless
    // it is being typed.
    Connections {
        target: root.appView
        function onValueChanged(key) { if (key === root.inputName) root.refresh() }
        function onValueTyped(key) { if (key === root.inputName) root.refresh() }
        // Another tab, or the form rebuilt: the field this window is typing into is not the shown form's any more.
        function onAppChanged() { if (root.mode === "form" && root.opened) root.close() }
    }

    background: PopupSurface { look: root.look; tone: "slate" }

    contentItem: Item {
        // Escape closes from any control of the window, not only the text field (the field closes it itself first). Not Popup's own
        // closePolicy: with CloseOnEscape Qt turns the window's shortcuts off while the popup is open, and Ctrl+Enter must still run.
        // In fact every key without Ctrl, Alt or Meta (the rule of a text field, CommandRegistry::belongsToTextField): with the focus on a
        // button no text field holds it, and Delete, Q, P and the rest would act on the canvas behind this non-modal window. Ctrl+Enter
        // (Run) is left to the shortcuts, Return and Space still press the focused button.
        Keys.onShortcutOverride: event => {
            const mods = event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)
            event.accepted = event.key === Qt.Key_Escape || (mods === 0 && !(event.key >= Qt.Key_F1 && event.key <= Qt.Key_F35))
        }
        Keys.onEscapePressed: root.close()
        Keys.onTabPressed: root.walkButtons(true)
        Keys.onBacktabPressed: root.walkButtons(false)
        // Right to left: the bar and the footer mirror, the text is its own.
        readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
        Item {
            id: bar
            objectName: "textBar"
            width: parent.width
            height: 7 * root.u
            LayoutMirroring.enabled: parent.rightToLeft
            LayoutMirroring.childrenInherit: true
            // Drag the bar to move the window.
            MouseArea {
                id: move
                anchors.fill: parent
                property point start
                property point from
                cursorShape: pressed ? Qt.ClosedHandCursor : Qt.ArrowCursor
                onPressed: mouse => {
                    start = mapToItem(null, mouse.x, mouse.y)
                    from = Qt.point(root.x, root.y)
                }
                onPositionChanged: mouse => {
                    if (!pressed)
                        return
                    const at = mapToItem(null, mouse.x, mouse.y)
                    root.x = Math.max(0, Math.min(root.parent.width - root.width, from.x + at.x - start.x))
                    root.y = Math.max(0, Math.min(root.parent.height - root.height, from.y + at.y - start.y))
                }
            }
            Text {
                textFormat: Text.PlainText
                objectName: "textTitle"
                anchors.left: parent.left
                anchors.leftMargin: root.u
                anchors.right: closeButton.left
                anchors.rightMargin: 2 * root.u
                anchors.verticalCenter: parent.verticalCenter
                text: root.title
                elide: Text.ElideRight
                color: root.look.text
                font.pixelSize: root.look.textSize
                font.weight: Font.Medium
            }
            ViewButton {
                id: closeButton
                objectName: "textClose"
                anchors.right: parent.right
                look: root.look
                glyph: "x"
                tip: qsTr("Close (Esc)")
                onTapped: root.close()
            }
        }

        // What a linked input is: where the text comes from, with Go to source. A skill: where it is from, its other files, its folder.
        Item {
            id: linkLine
            objectName: "textLinkLine"
            visible: root.linked || root.mode === "skill"
            anchors.top: bar.bottom
            anchors.topMargin: root.u
            width: parent.width
            height: !visible ? 0 : root.mode === "skill" ? skillAbout.implicitHeight + skillButtons.height + root.u : 7 * root.u
            LayoutMirroring.enabled: parent.rightToLeft
            LayoutMirroring.childrenInherit: true
            ViewButton {
                id: goButton
                objectName: "textGoToSource"
                visible: root.linked
                anchors.right: parent.right
                look: root.look
                text: qsTr("Go to source")
                tip: qsTr("Select %1 on the canvas and bring it into view").arg(root.source.sourceTitle || "")
                accented: false
                onTapped: root.canvasModel.reveal(root.source.source)
            }
            Column {
                id: skillAbout
                visible: root.mode === "skill"
                anchors.left: parent.left
                anchors.leftMargin: root.u
                anchors.right: parent.right
                anchors.rightMargin: root.u
                Repeater {
                    model: root.mode !== "skill" ? [] : [
                        [root.skill.source || "", root.skill.version ? qsTr("version %1").arg(root.skill.version) : ""].filter(s => s !== "").join(" · "),
                        root.skill.builtIn === true ? qsTr("Fugue's own: an update replaces it. To edit it, use Copy to this workflow.") : "",
                        root.skill.updated !== true ? "" : qsTr("Skill updated since this node last ran."),
                        (root.skill.files || []).length > 0 ? qsTr("Also: %1").arg(root.skill.files.join(", ")) : ""].filter(s => s !== "")
                    Text {
                        required property string modelData
                        required property int index
                        objectName: "textSkillNote" + index
                        textFormat: Text.PlainText
                        width: skillAbout.width
                        wrapMode: Text.Wrap
                        color: root.look.label
                        font.pixelSize: root.look.labelSize
                        text: modelData
                    }
                }
            }
            Row {
                id: skillButtons
                visible: root.mode === "skill"
                anchors.top: skillAbout.bottom
                anchors.topMargin: root.u
                anchors.right: parent.right
                spacing: root.u
                ViewButton {
                    id: keepButton
                    objectName: "textKeepSkill"
                    visible: root.skill.kept === true
                    look: root.look
                    text: qsTr("Keep the previous version")
                    tip: qsTr("Copy the text this node last ran with into the workflow and use that")
                    accented: false
                    onTapped: {
                        root.typedError = root.edits.keepSkill(root.nodeId, root.inputName)
                        if (root.typedError === "")
                            root.openForSkill(root.nodeId, root.inputName)
                    }
                }
                ViewButton {
                    id: folderButton
                    objectName: "textOpenFolder"
                    enabled: root.skill.canOpen === true
                    look: root.look
                    text: qsTr("Open skill folder")
                    accented: false
                    onTapped: root.typedError = root.edits.openSkillFolder(root.nodeId, root.inputName)
                }
            }
            Text {
                textFormat: Text.PlainText
                objectName: "textLinkNote"
                visible: root.mode !== "skill"
                anchors.left: parent.left
                anchors.leftMargin: root.u
                anchors.right: goButton.left
                anchors.rightMargin: 2 * root.u
                anchors.verticalCenter: parent.verticalCenter
                elide: Text.ElideRight
                color: root.look.label
                font.pixelSize: root.look.labelSize
                text: root.source.has
                      ? qsTr("From %1 · %2, as it made it in its last run. Take the link out to type here.").arg(root.source.sourceTitle).arg(root.source.output)
                      : qsTr("%1 · %2 has not made any text yet: run the workflow and it shows here.").arg(root.source.sourceTitle).arg(root.source.output)
            }
        }

        Rectangle {
            id: well
            objectName: "textWell"
            anchors.top: linkLine.visible ? linkLine.bottom : bar.bottom
            anchors.topMargin: root.u
            anchors.bottom: preview.visible ? preview.top : footer.top
            anchors.bottomMargin: root.u
            width: parent.width
            color: root.look.well
            radius: root.look.smallCorner
            border.width: edit.activeFocus ? 1 : 0
            border.color: root.look.accent

            // The manifest's `syntax` of the input colours the text (spec 6.2); a linked input's text is a result, not a template.
            PromptHighlight {
                id: highlight
                objectName: "textHighlight"
                target: edit.textDocument
                syntax: root.linked ? "" : (root.current.syntax || "")
                accent: root.look.accent
                label: root.look.label
                role: root.look.role("blue").frameEdge
                error: root.look.error
                well: root.look.well
            }

            Flickable {
                id: flick
                anchors.fill: parent
                anchors.margins: 2 * root.u
                contentWidth: width
                contentHeight: edit.contentHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                interactive: contentHeight > height
                ScrollBar.vertical: FugueScrollBar { look: root.look }

                TextEdit {
                    id: edit
                    objectName: "textArea"
                    // The scroll bar lies over the edge it is on, the left one right to left: the text keeps clear of it on that side too.
                    x: (flick.ScrollBar.vertical as FugueScrollBar).mirrored ? (flick.ScrollBar.vertical as FugueScrollBar).inset : 0
                    width: flick.width - (flick.ScrollBar.vertical as FugueScrollBar).inset
                    wrapMode: TextEdit.Wrap
                    readOnly: root.readOnly
                    selectByMouse: true
                    textFormat: TextEdit.PlainText
                    color: root.linked && !root.source.has ? root.look.label : root.look.text
                    Accessible.role: Accessible.EditableText
                    Accessible.name: root.current.label
                    selectionColor: root.look.accent
                    selectedTextColor: root.look.accentForeground
                    font.pixelSize: root.textPx
                    onTextChanged: {
                        // The highlighter's own formatting also reports a change of the text, with the text as it was: not typing.
                        if (root.busy || root.readOnly || text === root.known)
                            return
                        root.busy = true
                        // A one-line value of an App form: a pasted line break is a space, as in the form's own field.
                        // What was just inserted loses its breaks, as part of the same undo step (the line height and the history stay; the
                        // breaks of a stored value, outside it, are not touched).
                        if (root.singleLine && /[\r\n]/.test(text)) {
                            const at = cursorPosition
                            let from = 0
                            while (from < root.known.length && from < text.length && text[from] === root.known[from])
                                ++from
                            let tail = 0
                            while (tail < root.known.length - from && tail < text.length - from
                                   && text[text.length - 1 - tail] === root.known[root.known.length - 1 - tail])
                                ++tail
                            TextLines.replaceBreaks(textDocument, from, text.length - tail)
                            cursorPosition = Math.min(at, length)
                        }
                        root.known = edit.text
                        root.typedError = root.type(edit.text)
                        root.busy = false
                    }
                    onCursorRectangleChanged: {
                        if (cursorRectangle.y < flick.contentY)
                            flick.contentY = cursorRectangle.y
                        else if (cursorRectangle.y + cursorRectangle.height > flick.contentY + flick.height)
                            flick.contentY = cursorRectangle.y + cursorRectangle.height - flick.height
                    }
                    // Escape is the window's, before any shortcut on it (run.cancel while a run is going). Ctrl+Enter is left to the
                    // window's Run shortcut: the field takes it as nothing, and the dialog stays open.
                    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape
                    Keys.onEscapePressed: root.close()
                    Keys.onReturnPressed: event => { event.accepted = root.singleLine && !(event.modifiers & Qt.ControlModifier) } // lint:chord presses nothing
                    Keys.onEnterPressed: event => { event.accepted = root.singleLine && !(event.modifiers & Qt.ControlModifier) } // lint:chord presses nothing
                    Keys.onTabPressed: event => root.step(event.modifiers & Qt.ShiftModifier ? -1 : 1)
                    Keys.onBacktabPressed: root.step(-1)
                }
            }
        }

        // A note's text drawn as the note draws it, as it is typed (the note itself may be under this window).
        Item {
            id: preview
            objectName: "textPreview"
            visible: root.mode === "note"
            anchors.bottom: footer.top
            anchors.bottomMargin: root.u
            width: parent.width
            height: visible ? Math.round(parent.height * 0.38) : 0
            Rectangle { width: parent.width; height: 1; color: root.look.hairline }
            Flickable {
                id: previewFlick
                anchors.fill: parent
                anchors.topMargin: root.u
                anchors.margins: 2 * root.u
                contentWidth: width
                contentHeight: previewText.height
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                interactive: contentHeight > height
                ScrollBar.vertical: FugueScrollBar { look: root.look }
                NoteText {
                    id: previewText
                    bodyName: "textPreviewText"
                    // The scroll bar lies over the edge it is on, which is the left one right to left: the text keeps clear of it on that side.
                    x: (previewFlick.ScrollBar.vertical as FugueScrollBar).mirrored ? (previewFlick.ScrollBar.vertical as FugueScrollBar).inset : 0
                    width: previewFlick.width - (previewFlick.ScrollBar.vertical as FugueScrollBar).inset
                    visible: root.mode === "note"
                    model: root.canvasModel
                    look: root.look
                    pixelSize: root.textPx
                    // The pictures are the note's own width (58u, as the canvas draws them, not the window's): the same copies, so opening the window
                    // decodes nothing and the note holds one share of the workflow's picture budget, not two.
                    html: root.mode === "note" && root.canvasModel
                          ? root.canvasModel.renderNote(root.shownText, {noteId: root.nodeId, textPx: root.textPx, mono: "monospace", strong: root.look.text,
                                                                         link: root.look.accent, imageWidth: Math.round(58 * root.look.unit)}).html : ""
                }
            }
            // Where the link under the pointer goes, before it is followed: over the preview's lower edge, outside what scrolls.
            NoteTip {
                objectName: "textPreviewTip"
                textName: "textPreviewTipText"
                look: root.look
                info: previewText.info
                anchors { left: parent.left; bottom: parent.bottom; leftMargin: 2 * root.u; bottomMargin: root.u }
            }
        }

        Item {
            id: footer
            objectName: "textFooter"
            anchors.bottom: parent.bottom
            width: parent.width
            height: 4 * root.u
            LayoutMirroring.enabled: parent.rightToLeft
            LayoutMirroring.childrenInherit: true
            readonly property string text: root.shownText
            readonly property int characters: text.length
            readonly property int words: text.trim() === "" ? 0 : text.trim().split(/\s+/).length
            readonly property int lines: text === "" ? 0 : text.split("\n").length
            // What the document refused, else the first thing wrong with the syntax (its line in the words), else the node's own error.
            readonly property string problem: root.typedError !== "" ? root.typedError : highlight.problem !== "" ? highlight.problem : root.nodeError
            Text {
                textFormat: Text.PlainText
                id: counts
                objectName: "textCounts"
                anchors.left: parent.left
                anchors.leftMargin: root.u
                anchors.verticalCenter: parent.verticalCenter
                color: root.look.label
                font.pixelSize: root.look.labelSize
                text: qsTr("%1 · %2 · %3").arg(qsTr("%n characters", "", footer.characters))
                        .arg(qsTr("%n words", "", footer.words)).arg(qsTr("%n lines", "", footer.lines))
            }
            Text {
                textFormat: Text.PlainText
                objectName: "textProblem"
                visible: footer.problem !== ""
                anchors.right: grip.left
                anchors.rightMargin: root.u
                anchors.left: counts.right
                anchors.leftMargin: 2 * root.u
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: Text.AlignRight
                elide: Text.ElideRight
                color: root.look.error
                font.pixelSize: root.look.labelSize
                text: footer.problem
            }
            // Resize by the bottom right corner.
            ResizeMark {
                id: grip
                objectName: "textResize"
                corner: "se"
                nodeCorner: 0
                color: root.look.label
                unit: root.u
                anchors.right: parent.right
                anchors.bottom: parent.bottom
            }
        }

        // The bottom right corner takes the resize: a press there and a drag.
        MouseArea {
            id: resize
            objectName: "textResizeArea"
            width: 5 * root.u
            height: 5 * root.u
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            cursorShape: Qt.SizeFDiagCursor
            preventStealing: true
            property point start
            property real fromWidth
            property real fromHeight
            onPressed: mouse => {
                start = mapToItem(null, mouse.x, mouse.y)
                fromWidth = root.width
                fromHeight = root.height
            }
            onPositionChanged: mouse => {
                if (!pressed)
                    return
                const at = mapToItem(null, mouse.x, mouse.y)
                root.wantWidth = Math.max(root.minWidth, Math.min(root.parent.width - root.x, fromWidth + at.x - start.x))
                root.wantHeight = Math.max(root.minHeight, Math.min(root.parent.height - root.y, fromHeight + at.y - start.y))
            }
        }
    }
}
