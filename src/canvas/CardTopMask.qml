import QtQuick

// The containment mask of anything a card shows that takes the pointer by itself (a pinch, a wheel, a hover, a press): it
// is met only at the points where the card is the one drawn on top (docs/spec.md "overlapping nodes"). A card lying under
// another there has nothing of its own to reach, so no handler of it can act through the card on top. `card` is the
// CanvasNode; none (a view outside the canvas) or the magnifier's copy: the item is met wherever it is.
//     containmentMask: CardTopMask { item: root; card: root.card }
QtObject {
    required property Item item
    property var card: null
    // Where nothing else is drawn: a part hanging out of its card (the error chip) is met over empty canvas too.
    property bool overEmpty: false
    // A mask replaces the item's own bounds, which the C++ hit tests (takesPointer, wheelTargetAt) ask: so they are kept.
    function contains(point: point): bool {
        return point.x >= 0 && point.y >= 0 && point.x < item.width && point.y < item.height
            && (!card || card.lensCopy || !card.canvasView || card.canvasView.isTopAt(card.nodeId, item, point, overEmpty))
    }
}
