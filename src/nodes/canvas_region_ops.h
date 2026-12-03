#pragma once

// The geometry of Canvas Region and Canvas Write (#209, epic #206, spec 14.5), on float pixel
// buffers and nothing else: no store, no node types, no libvips. Region reuses Crop to Mask's box
// and crop (crop_stitch_ops.h); Write reuses Stitch's feather. What is new here is the rectangle
// (instead of a mask), the size rule with a multiplier and a cap, and the layer Write places.

#include <optional>
#include <string>

#include "nodes/crop_stitch_ops.h"

namespace fugue::nodes {

// The rectangle x, y, width, height cut to a picture of canvasWidth x canvasHeight. A width or height
// of 0 runs to the picture's edge. None when nothing of it lies inside the picture.
std::optional<CropBox> rectBox(int x, int y, int width, int height, int canvasWidth, int canvasHeight);

// A one-channel mask of the picture's size, 1 inside `box`.
Pixels boxMask(const CropBox &box, int canvasWidth, int canvasHeight);

// Canvas Region's `grow` (OpenFill's "Repaint margin"): how many pixels a grow of `percent` (of the selection's larger side)
// reaches: round(max(6, min(48, percent% of the larger side of `bounds`))), and 0 for a percent of 0 or less.
constexpr int kGrowLeast = 6, kGrowMost = 48;
int growPixels(double percent, const CropBox &bounds);

// `mask` (one channel, the canvas's size) grown outward by `pixels` (round, soft edges stay soft: the Canvas view's Select > Modify
// Grow). 0 pixels is the mask itself.
Pixels grownMask(const Pixels &mask, int pixels);

// `mask` (one channel, any size) where it belongs: stretched to `box`, which lies inside the canvas, and 0 outside it.
Pixels placedMask(const Pixels &mask, const CropBox &box, int canvasWidth, int canvasHeight);

// The size a region is redrawn at (Krita's resolution multiplier and pixel cap): the box times
// `scale`, brought down to `capMegapixels` (0: no cap) keeping its shape, each side a multiple of
// `multiple` (nearest, one step at least; rounded down when the cap bites, so it is never passed)
// and none above kMaxCropSide. With `targetMegapixels` above 0 the size is Crop to Mask's (cropSizeFor:
// up and down to about that many megapixels, `scale` unused) and the cap still only brings it down.
CropSize regionSize(const CropBox &box, double scale, double capMegapixels, int multiple, double targetMegapixels = 0);

// Points in Region (#238): `include` and `exclude` are lines `x y` in canvas pixels; they come back in the pixels of the picture
// Region redrew (`size`, from `box`): x' = (x + 0.5 - box.x) * size.width / box.width - 0.5, held to 0..size - 1, which is
// where the pixel under a point lands whether Region cropped, scaled or shrank the box (a canvas over kMaxCropSide). A point
// outside `box` (x in [box.x, box.x + box.width), the same for y) is dropped, from either list.
// `boxes` are lines `x1 y1 x2 y2`, the EDGES of a rectangle in canvas pixels (0 to the canvas's width), corners in any order: each is
// cut to `box` and mapped without the half pixel, x' = (x - box.x) * size.width / box.width, so a box that crosses Region's edge
// keeps its inside; one that misses `box` (or only touches it) is dropped (`boxesGiven` more than `boxCount`).
// Nothing and `problem` (the line's number and what is wrong, starting Include, Exclude or Box) for a line that is not the numbers
// it needs, or a box with no area. Blank lines are skipped.
struct MappedPoints {
    std::string include, exclude, box; // one a line, at most three decimals, no line break at the end
    int includeCount = 0;
    int boxesGiven = 0, boxCount = 0;
};
std::optional<MappedPoints> pointsInRegion(const std::string &include, const std::string &exclude, const std::string &boxes, const CropBox &box,
                                           const CropSize &size, std::string *problem);

// The padding Canvas Region really uses: `padding`, raised to `feather` + `blendRoom` so Canvas Write's
// blend (which stops at the region's box) has room to fade out instead of ending in a hard edge (#242).
// A Write that does not blend needs no room (#882).
constexpr int kMinBlendRoom = 16; // Canvas Write's default blend
int paddingFor(int padding, int feather, int blendRoom = kMinBlendRoom);

// The layer Canvas Write adds: RGBA, the picture's size, empty outside `box`. `redrawn` (any size)
// is resized to the box, and its alpha is `mask` (the picture's size) feathered outward by `blend`
// pixels, as Stitch blends, times the redrawn picture's own alpha. Where the alpha is 0 the color is
// 0 too, so an untouched tile costs nothing in the store.
Pixels placedLayer(int canvasWidth, int canvasHeight, const CropBox &box, const Pixels &redrawn, const Pixels &mask, int blend);

// The same placement kept apart as a layer and its layer mask (#226, Photoshop's Generative Fill):
// `layer` is the redrawn picture resized to the box with its own alpha (1 without one), whole, empty
// outside the box; `mask` is one channel, the picture's size, `mask` feathered outward by `blend`
// inside the box and 0 outside it. Their composite (alpha times mask) is placedLayer's within
// rounding, and the mask can later be turned off or painted to show more of the redrawn picture.
struct PlacedLayer {
    Pixels layer; // RGBA
    Pixels mask;  // one channel
};
PlacedLayer placedLayerWithMask(int canvasWidth, int canvasHeight, const CropBox &box, const Pixels &redrawn, const Pixels &mask, int blend);

// The redrawn picture put into a layer's own pixels (#314, Canvas Write onto a layer): `old` is the layer's RGBA at the canvas's size,
// `placed` what placedLayerWithMask made. Where the mask is `m` the result is old*(1-m) + picture*m in premultiplied terms (so
// an empty layer takes the picture's color at its own alpha), straight RGBA again; `m` 0 leaves old untouched.
Pixels layerWithPicture(const Pixels &old, const PlacedLayer &placed);

} // namespace fugue::nodes
