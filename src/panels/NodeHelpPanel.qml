pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Fugue
import "../canvas"

// A node's help page (spec 12.15, #946) in a side panel: what the node declares and the help.md beside it (engine/node_help.h), drawn
// by the note renderer, so a pack's text is as closed as a note's: no HTML, no picture, web links only, the address shown first. It
// shows `typeId` when set (a row of the node search), else the node `node`; the caller keeps both and follows the selection.
//
//   Up, Down, Page Up, Page Down, Home, End scroll; Tab and Shift+Tab walk the page's links, Enter follows the one the keys are on,
//   and with none Enter gives the keys back to the Graph, the panel staying open; Escape closes (SidePanel).
Item {
    id: root
    objectName: "nodeHelp"
    required property CanvasLook look
    required property CanvasModel model
    property string node
    property string typeId
    // For SidePanel.focusTarget.
    readonly property Item focusTarget: view
    signal returnRequested

    readonly property real u: look.unit
    property int revision: 0 // the graph or the node types changed: the page is asked for again
    property int linkIndex: -1
    readonly property string markdown: revision < 0 ? "" : typeId !== "" ? model.typeHelpPage(typeId) : model.nodeHelpPage(node)
    readonly property var rendered: markdown === "" ? ({html: "", links: []})
        : model.renderNote(markdown, {textPx: look.textSize, mono: "monospace", strong: look.text, link: look.accent, folder: "",
                                      graphLinks: false, focusedLink: linkIndex, focus: Qt.alpha(look.accent, 0.25)})
    onMarkdownChanged: {
        linkIndex = -1
        view.contentY = 0
    }
    Connections {
        target: root.model
        function onSelectionChanged() { root.revision++ }
        function onDocumentReset() { root.revision++ }
        function onScopeChanged() { root.revision++ }
    }

    function scrollBy(step) {
        view.contentY = Math.max(0, Math.min(view.contentHeight - view.height, view.contentY + step))
    }

    Flickable {
        id: view
        objectName: "nodeHelpView"
        anchors.fill: parent
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        contentWidth: width
        contentHeight: page.implicitHeight + 4 * root.u
        activeFocusOnTab: true
        Accessible.role: Accessible.Document
        Accessible.name: qsTr("Node help")
        Accessible.description: root.markdown
        ScrollBar.vertical: FugueScrollBar { id: bar; look: root.look }
        Keys.onPressed: event => {
            const links = root.rendered.links
            event.accepted = true
            if (event.key === Qt.Key_Up)
                root.scrollBy(-3 * root.look.textSize)
            else if (event.key === Qt.Key_Down)
                root.scrollBy(3 * root.look.textSize)
            else if (event.key === Qt.Key_PageUp)
                root.scrollBy(-view.height * 0.9)
            else if (event.key === Qt.Key_PageDown)
                root.scrollBy(view.height * 0.9)
            else if (event.key === Qt.Key_Home)
                view.contentY = 0
            else if (event.key === Qt.Key_End)
                root.scrollBy(view.contentHeight)
            else if (event.key === Qt.Key_Tab && root.linkIndex + 1 < links.length)
                root.linkIndex++
            else if (event.key === Qt.Key_Backtab && root.linkIndex >= 0)
                root.linkIndex--
            else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                if (root.linkIndex >= 0 && root.linkIndex < links.length)
                    root.model.followNoteLink(links[root.linkIndex].href, false)
                else
                    root.returnRequested()
            } else
                event.accepted = false
        }

        NoteText {
            id: page
            x: 3 * root.u
            y: 2 * root.u
            width: view.width - 6 * root.u - bar.breadth // its room always: by `inset` the width and the height would chase each other
            model: root.model
            look: root.look
            bodyName: "nodeHelpText"
            graphLinks: false
            focusedHref: root.linkIndex >= 0 && root.linkIndex < root.rendered.links.length ? root.rendered.links[root.linkIndex].href : ""
            html: root.rendered.html
        }
    }
    Text {
        textFormat: Text.PlainText
        objectName: "nodeHelpEmpty"
        visible: root.markdown === ""
        anchors { left: parent.left; right: parent.right; top: parent.top; margins: 3 * root.u }
        text: qsTr("Select a node to read what it does.")
        wrapMode: Text.Wrap
        color: root.look.label
        font.pixelSize: root.look.textSize
    }
    NoteTip {
        look: root.look
        info: page.info
        textName: "nodeHelpTipText"
        maxWidth: root.width - 4 * root.u
        anchors { horizontalCenter: parent.horizontalCenter; bottom: parent.bottom; bottomMargin: 2 * root.u }
    }
}
