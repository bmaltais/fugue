#pragma once

// Growing, shifting or cutting a canvas (#240, epic #231; docs/inpaint-outpaint-research.md gap G1): the pixel
// helpers of CanvasStore::resize (engine/canvas_tree_resize.h does the resize itself). The rectangle `to` of the old
// canvas may reach past it on any side (a new area) and may leave part of it out (cut).
//
// Every layer keeps its pixels where they were and is moved by the rectangle's corner, so the picture
// does not shift under the person: paint and mask layers are cut and re-placed (the new area is empty,
// transparent or black), a layer mask is cut the same way and is white (shows the layer) in a new area,
// and a picture layer stays a placeholder (the picture is a node's input, scaled to the canvas).
//
// When the canvas grows and the fill is not Transparent, the new area of the new BOTTOM layer holds a
// pre-fill made from what the old canvas shows (the flattened visible layers; engine/edge_fill.h):
// the edge pixels stretched, and blurred for EdgeBlur. The rest of that layer is transparent, so the
// old picture lies over it unchanged and the pre-fill is one layer the person can hide or delete.

#include "engine/edge_fill.h"
#include "engine/paint_document.h"
#include "engine/result.h"

namespace fugue::mask {

inline constexpr const char *resizeFillLayerName = "Expanded area";
inline constexpr const char *resizeProducer = "canvas-resize";

// `source` placed on a width x height buffer at (dx, dy) (what sticks out is cut); `outside` fills the rest of every channel.
MaskPaint movedPixels(const MaskPaint &source, int width, int height, int dx, int dy, uint8_t outside);

// Whether `to` (in the old canvas's pixels) reaches past the old canvas on any side.
bool growsCanvas(int oldWidth, int oldHeight, const IRect &to);

} // namespace fugue::mask
