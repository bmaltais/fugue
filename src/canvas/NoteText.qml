pragma ComponentBehavior: Bound
import QtQuick
import Fugue

// A note's rendering drawn, and its links followed (docs/canvas-look.md 10, spec 4.5.1). The one item of every surface that draws what
// `CanvasModel.renderNote` makes: the canvas's note, the text window's preview and a template's details. A note's text is untrusted (a template's,
// the feed's), so a link in it goes one way only: the click is handed to `CanvasModel.followNoteLink`, which classifies it (a web address, a node or a
// Frame, nothing else) and opens a web address only then; and the address is shown first, by `NoteTip` from `info`, whenever the pointer is over the
// link or the keys are on it. No surface calls `Qt.openUrlExternally` on a link of a note.
Item {
    id: root
    required property CanvasModel model // App.canvasModel
    required property CanvasLook look   // App.theme.look
    property string html                // the rendering's `html`; never anything but the model's
    property int pixelSize: look.textSize
    property bool graphLinks: true      // false where the note is not drawn over its own graph: a node or Frame link is refused (the rendering drops them too)
    property string focusedHref: ""     // the link the keys are on, else empty (the canvas)
    property string bodyName: "noteText"
    property bool empty: false          // draws `placeholder` in place of the html (an empty note)
    property string placeholder: ""
    // The link the pointer is over, else the one the keys are on, as the model describes it ({tip, exists, ...}); empty when there is none.
    readonly property var info: body.hoveredLink !== "" ? model.noteLinkInfo(body.hoveredLink)
                                : focusedHref !== "" ? model.noteLinkInfo(focusedHref) : ({})
    // A link is about to be followed, before the model does: the canvas selects the note first.
    signal opening(string link)

    implicitHeight: body.implicitHeight

    Text {
        id: body
        objectName: root.bodyName
        width: root.width
        text: root.empty ? "<i>" + root.placeholder + "</i>" : root.html // lint:markup the placeholder is our own
        textFormat: Text.RichText // lint:markup renderNote's html only: no raw HTML, no picture but a data: copy, the placeholder is ours
        wrapMode: Text.Wrap
        color: root.look.label
        linkColor: root.look.accent
        font.pixelSize: root.pixelSize
        onLinkActivated: link => {
            root.opening(link)
            root.model.followNoteLink(link, root.graphLinks)
        }
        HoverHandler { cursorShape: body.hoveredLink !== "" ? Qt.PointingHandCursor : Qt.ArrowCursor }
    }
}
