#pragma once

// What a node's content needs, measured: the pieces of auto-size (docs/canvas-look.md 4.1,
// spec 12.12). CanvasModel::layOut asks these when the content changes; nothing here runs per
// frame. Sizes are in world units (px at zoom 1), fonts as the canvas draws them.

#include <QString>

namespace fugue::node_size {

// How many lines `text` takes wrapped to `width` (a multiline value, at the label size). With
// `maxLines` set, the layout stops past it and says maxLines + 1: a row shows at most so many,
// so a long prompt is not laid out whole on every key.
int wrappedLines(const QString &text, qreal width, int textSize, int maxLines = -1);

// The height of a multiline well that shows `lines` lines: 16 px each, one more for the field's label
// as a caption above them (#74), and 1.5u above and below.
qreal multilineHeight(int lines, int textSize);

} // namespace fugue::node_size
