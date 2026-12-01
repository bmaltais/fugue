#pragma once

// The arithmetic of Detail Regions (spec 14.3, #345): which boxes become crops, the size each is
// redrawn at, the seed and denoise of each, and the feathered paste back. Plain functions on
// numbers and float buffers: no libvips, no node types, no model. The node in components.cpp
// calls these between its jobs. Keep Boxes in Mask (spec 14.4, #238) reads the same box lines, so
// its arithmetic is here too.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "nodes/crop_stitch_ops.h"

namespace fugue::nodes {

// A detected box as Find by Text writes it: the corners x1 y1 x2 y2 in the picture's pixels.
struct Corners {
    double x1 = 0;
    double y1 = 0;
    double x2 = 0;
    double y2 = 0;
};

// The boxes of `text`, one per line as `x1 y1 x2 y2` (blank lines are skipped, numbers may be
// fractions). Nothing and `problem` set (the line's number and what is wrong) for a line that is
// not four numbers.
std::optional<std::vector<Corners>> parseBoxes(const std::string &text, std::string *problem);

// The lines of `text` that hold a box, as they were given but for the white space at their ends:
// the lines parseBoxes reads, in the same order (blank lines are skipped).
std::vector<std::string> boxLines(const std::string &text);

// The boxes of `text` that lie in the mask's white (Keep Boxes in Mask): the box lines, in the order
// given, that are kept, one a line, and how many. A pixel of the mask counts from 0.5. A box is kept
// when the white inside it covers at least `overlap` (0 to 1) of the smaller of the box (cut at the
// mask's picture) and the mask's whole white area: a rough area drawn inside a big object keeps that
// object, a neighbour that only touches the area is dropped. A box with no white inside is never
// kept, whatever `overlap`. Of the boxes that pass, one gives way to a box no bigger than a fifth of it that
// lies inside it (nine tenths of the small one), when the small one was given first (a finder gives its
// best match first), or when the big one is mostly outside the white or covers the whole mask: the box
// a finder puts around everything, beside the thing itself. The only box that passes always stays, so an
// area inside one big object keeps it. Only the first kMaxKeptBoxes that pass are looked at (each is compared
// with each). `most` above 0 keeps only the first that many. No white in the
// mask, or no boxes: nothing, which is no error. Nothing and `problem` set for a line that is not four numbers.
constexpr size_t kMaxKeptBoxes = 1000; // Find by Text gives 900 at the most
struct KeptBoxes {
    std::string text;
    int count = 0;
};
std::optional<KeptBoxes> keepBoxes(const std::string &text, const Pixels &mask, double overlap, int most, std::string *problem);

// A crop is never smaller than this on a side, as the reference's skip.
constexpr int kMinCropSide = 16;

// The box's corners rounded to whole pixels, grown by `padding` on each side and cut at the
// picture's edge (not moved: a box at the edge stays short on that side). Nothing when the result
// is smaller than kMinCropSide on a side.
std::optional<CropBox> detailCrop(const Corners &box, int padding, int imageWidth, int imageHeight);

// The crop's short side once its long side is scaled to `targetSize` is never under kMinShortSide:
// a thinner crop is grown on its short side, inside the picture (about its middle, moved in at an
// edge), so it keeps its shape instead of being stretched. A picture too small to grow it into
// leaves the crop as it is (detailSize then stretches it).
constexpr int kMinShortSide = 64;
CropBox widenThin(const CropBox &crop, int targetSize, int imageWidth, int imageHeight);

// The area of the box's corners as given (not rounded, not padded) that lies inside the picture.
double clampedArea(const Corners &box, int imageWidth, int imageHeight);

// The size a crop is redrawn at: the long side `targetSize` and the short side in the crop's
// shape, each a multiple of `multiple` (the short side at least 64, never below one step).
CropSize detailSize(const CropBox &crop, int targetSize, int multiple);

enum class DenoiseScale { Fixed, SmallerLess, SmallerMore };

// The denoise for a box of `boxArea` pixels in a picture of `imageArea`: ratio =
// clamp(boxArea / imageArea, 0.01, 0.5) / 0.5; smaller_less multiplies by 0.4 + 0.6 ratio (a small
// box gets less), smaller_more by 1 - 0.6 ratio (a small box gets more); clamped to 0.05..1 and
// rounded to three places. Fixed returns `base` as it is.
double scaledDenoise(double base, DenoiseScale scale, double boxArea, double imageArea);

// The seed of the box at `index` in the list given (skipped boxes count): seed + shift * 100000 +
// index, wrapped at 64 bits.
std::int64_t detailSeed(std::int64_t seed, std::int64_t shift, int index);

// The weight of each pixel of a crop of width x height when it is pasted: 1 inside, and on each of
// each of the `edges` that is ramped a linear ramp from 0 at the edge to 1, `f` pixels long, f =
// min(feather, height / 2, width / 2). The ramps of two edges multiply in a corner. One channel.
struct FeatherEdges {
    bool left = true;
    bool top = true;
    bool right = true;
    bool bottom = true;
};
Pixels featherWeights(int width, int height, int feather, FeatherEdges edges = {});

// `redrawn` (the crop's size) laid over `canvas` at `box` through featherWeights, ramped only on the
// edges of the box that are not the picture's own border. Only the first three channels (colour)
// of the canvas change: an alpha channel of the picture is kept, whatever `redrawn` holds.
void pasteFeathered(Pixels &canvas, const CropBox &box, const Pixels &redrawn, int feather);

} // namespace fugue::nodes
