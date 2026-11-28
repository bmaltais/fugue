import QtQuick
import Fugue

// The card every floating hint is drawn on (docs/canvas-look.md 16.2): the `popup` fill, a 1px `hairlineStrong` edge, the popup corner
// (at most 6px) and the level-3 shadow. The warning card (FugueCanvas `warningsTip`) and the shared tooltip (ToolTipStyle) both sit on
// it, so the two cannot drift apart. Its text is `look.text` at `look.labelSize`. Children go inside the card.
Item {
    id: card
    required property CanvasLook look // App.theme.look
    default property alias content: box.data

    Shadow {
        target: box
        level: 3
        look: card.look
    }
    Rectangle {
        id: box
        anchors.fill: parent
        radius: Math.min(card.look.popupCorner, 6)
        color: card.look.popup
        border.width: 1
        border.color: card.look.hairlineStrong
    }
}
