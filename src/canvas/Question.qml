pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../kit"

// A small modal question over the window (group, Frame and rename questions, Save before
// closing). It closes at once, with no fade, so the key pressed right after it reaches the canvas
// (#74): Material's 220 ms exit kept the window's shortcuts asleep meanwhile, as menus once did.
// Its answers are ThemedButtons (ViewButton, D4) in a KitDialogButtons row (#235). Right to left its content mirrors, as Settings and Projects do (#228): a popup lives in the
// overlay, outside the window's mirrored root, so it sets the mirroring on its own content.
// It reads App.theme.look directly, not its own `look` property, in the bindings that run while it is created: with
// Qt's sliced GC (QV4_GC_TIMELIMIT) a collection in the middle of a window's creation made `look` read null there (#320).
//
// Its actions are a KitDialogButtons row (docs/ui-ergonomics.md 2026-11-27): Enter where no button and no text field has the focus
// presses that row's default answer, and Escape presses its cancel answer (a question with none closes as its closePolicy says).
// A text field keeps its own Enter (its onAccepted), and a focused button its own. A question that opens with nothing focused gives the
// focus to the default answer.
//
// A form dialog names itself with `heading` (and a `subheading`): a compact KitHero in the popup's header, in `tone` (sea for the
// canvas dialogs, docs/canvas-look.md 20.21), full width over the card's padding. A plain question sets none and has no header.
Popup {
    id: question
    readonly property CanvasLook look: App.theme.look
    property string heading
    property string subheading
    property string tone: "sea"
    property bool heroClose: false // the hero's round close, a Tab stop of its own; Escape always closes
    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 6 * App.theme.look.unit
    // The window's text size, not Material's 14px, so a question reads as Settings and Projects do (#235).
    font.pixelSize: App.theme.look.textSize
    // The overlay's width, not the parent's: a question is declared inside a zero-size host Item (a dialogs holder), whose
    // width made this negative and the surface vanish (the frame and padding were lost, the answers jammed on the text).
    width: Math.min((Overlay.overlay ? Overlay.overlay.width : 520) - 12 * App.theme.look.unit, 520)
    exit: null
    Overlay.modal: Rectangle { color: App.theme.look.scrim }
    // A question is asked in its own window. When the person is in another of Fugue's windows (an Apps window), that window comes forward
    // first, so the question is never behind one. (A question of the main window closes Settings: Main.qml, for every modal popup.)
    onAboutToShow: {
        const window = parent ? parent.Window.window : null
        // (`active` is true for the parent of the window that has the keyboard; the focus item is what says it is not this one.)
        if (window && window.activeFocusItem === null && Qt.application.state === Qt.ApplicationActive) {
            if (Qt.platform.pluginName === "xcb") // Wayland and the test platform have no raise: activating is what brings it forward there
                window.raise()
            window.requestActivate()
        }
    }
    // A popup has no header slot: the hero sits at the top of the background and the top padding makes room for it.
    topPadding: heroLoader.height > 0 ? heroLoader.height + 4 * App.theme.look.unit : 6 * App.theme.look.unit
    background: Item {
        PopupSurface { anchors.fill: parent; look: App.theme.look; tone: question.heading !== "" ? question.tone : "slate" }
        Loader {
            id: heroLoader
            anchors { left: parent.left; right: parent.right; top: parent.top }
            active: question.heading !== ""
            sourceComponent: KitHero {
                objectName: "questionHero"
                look: App.theme.look
                tone: question.tone
                title: question.heading
                subtitle: question.subheading
                showClose: question.heroClose
                LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
                LayoutMirroring.childrenInherit: true
                onClosed: question.close()
            }
        }
    }
    // The content's own item, so the keys the content leaves come here before the popup.
    contentItem: FocusScope {
        focus: true // the keys reach it (and the row's default) also when the question focuses nothing itself
        // A popup sizes itself to its one content child; with a content item of its own it takes that item's implicit size.
        implicitWidth: children.length > 0 ? children[0].implicitWidth : 0
        implicitHeight: children.length > 0 ? children[0].implicitHeight : 0
        Keys.onReturnPressed: event => event.accepted = question.pressDefault()
        Keys.onEnterPressed: event => event.accepted = question.pressDefault()
        Keys.onEscapePressed: event => event.accepted = question.pressCancel()
    }
    // When the question opened with nothing of its content focused (its own onOpened focused no field or answer), the row's default
    // answer takes the focus, so Enter, the arrows and Space work at once. After the question's own onOpened, which runs first.
    onOpened: Qt.callLater(question.focusDefault)
    // A focus scope gives the focus back to the item that had it last: a question shown again would open on the answer the person
    // left it on (a Discard), so the answers forget it when the question closes.
    onClosed: {
        const answers = dialogButtons(true)
        if (answers)
            for (const answer of answers["buttons"])
                answer.focus = false
    }
    function focusDefault() {
        if (!opened || !contentItem)
            return
        let at = contentItem.Window.activeFocusItem
        while (at && at !== contentItem)
            at = at.parent
        if (at && contentItem.Window.activeFocusItem !== contentItem)
            return // something inside has the focus: a field, an answer
        const answers = dialogButtons(false)
        if (!answers)
            return
        let answer = answers["defaultAction"]()
        if (!answer || !answers["usable"](answer)) // the default cannot act (Run before the batch is ready): the cancel answer
            answer = answers["buttons"].find(b => answers["usable"](b) && answers["roleOf"](b) === "cancel") ?? null
        if (answer)
            answer.forceActiveFocus(Qt.TabFocusReason)
    }
    // The KitDialogButtons row of the question (the first one, depth first), or null.
    function dialogButtons(hiddenToo: bool): Item {
        const search = item => {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i]
                if (!child.visible && !hiddenToo)
                    continue
                if (child["pressDefault"] !== undefined && child["pressCancel"] !== undefined)
                    return child
                const found = search(child)
                if (found)
                    return found
            }
            return null
        }
        return contentItem ? search(contentItem) : null
    }
    function pressDefault(): bool {
        const focused = contentItem ? contentItem.Window.activeFocusItem : null
        if (focused instanceof TextInput || focused instanceof TextEdit)
            return false
        const answers = dialogButtons(false)
        return answers !== null && answers["pressDefault"]()
    }
    function pressCancel(): bool {
        const answers = dialogButtons(false)
        return answers !== null && answers["pressCancel"]()
    }
    Binding {
        target: question.contentItem
        property: "LayoutMirroring.enabled"
        value: Application.layoutDirection === Qt.RightToLeft
    }
    Binding {
        target: question.contentItem
        property: "LayoutMirroring.childrenInherit"
        value: true
    }
}
