#pragma once

// Change Mask (#621, spec 14.4): where an edit model really changed a picture, as a soft mask, so the original can be
// kept everywhere else (Composite Masked). Plain functions on float pixel buffers, as color_match.h; the kernel lives in
// change_mask.cpp and is registered through addChangeMaskKernels (nodes/kernels.h).

#include <cstdint>
#include <functional>
#include <vector>

#include "nodes/resample.h"

namespace fugue::nodes {

// Lengths are in the original's pixels, areas in its pixels squared.
struct ChangeOptions {
    int blur = 3;            // px: the radius of the blur both pictures get first (a Gaussian of sigma blur / 2)
    bool matchColors = true; // first move the edit's colours to the original's, measured outside the changed areas
    double threshold = 10.0; // CIELAB delta E (1976): a pixel at least this different starts a changed area
    int minArea = 400;       // px^2: a changed area smaller than this is dropped, an unchanged hole smaller is filled
    int close = 8;           // px: gaps narrower than about twice this between changed areas are closed (round)
    int grow = 12;           // px: the margin added around the changed areas (round)
    int feather = 16;        // px: how far the mask's edge fades outward
};

// What the measure found, before the margin and the feather.
struct ChangeMap {
    int width = 0;      // the size the pictures were compared at: the smaller of the two pictures
    int height = 0;
    double scale = 1.0; // that size over the original's, per side
    std::vector<float> distance; // delta E per pixel, after the blur and the colour match
    std::vector<uint8_t> changed; // 1 where changed, after the clean up (hysteresis, areas, close, holes)
    // With matchColors: true when the statistics were measured outside the changes (step 2b). False when matchColors
    // was off, or when so much changed that only the whole-picture estimate (step 2a) could be applied.
    bool colorsMatched = false;
};

// The change map of `edited` against `original`. `edited` may be another size (the same framing, resized): both are
// compared at the smaller of the two sizes, the larger box-averaged down to it, so a sharp original is not compared
// with a softer, upscaled edit. Non-finite values are taken as 0 and every channel is held to 0..1. A pixel that is
// transparent (alpha under 0.5 / 255) in either picture counts as unchanged and is left out of the colour statistics.
// Steps:
//  1. both pictures blurred (three box passes per axis, the Feather Mask blur) and taken to CIELAB (D65);
//  2. with matchColors, the edit's global drift is taken out in two passes:
//     a. a robust first estimate: the median of the edit's L, a and b minus the original's over the whole picture,
//        subtracted (a strong white-balance shift, above the threshold everywhere, is still found; more than half
//        of the picture must be unchanged);
//     b. a delta E of that marks the rough changes; outside them (grown by 2 x close + blur + 2) the edit's L is
//        moved and scaled to the original's mean and spread, and its a and b moved to the original's means and
//        scaled together by the chroma spreads (Match Color's formula, #555). A scale is held to 0.5..2, and is 1 when
//        either spread is under 3 (delta E): a flat background (a white product shot) has no spread to match, and a
//        ratio of two small spreads would collapse the edit to one colour or blow its grain up into changes.
//        Under 5% of the picture outside the rough changes: only 2a is applied (colorsMatched false);
//  3. delta E 1976 per pixel; a hysteresis threshold: areas of pixels above threshold / 2 that hold at least
//     minArea pixels above the threshold are kept (an object's faint shadow stays with it, faint noise elsewhere
//     goes); 8-connected;
//  4. a round close (a Euclidean distance transform) of `close`, and the holes (4-connected unchanged areas not
//     touching the picture's edge) smaller than minArea filled. The close's shrink takes beyond the picture's edge as
//     changed: a change that reaches the frame stays reaching it (taken as unchanged, the shrink would pull every
//     such change `close` px back from the edge and leave the edited pixels there to the original).
// `cancelled` is looked at between steps; a cancelled measure returns an empty map.
ChangeMap measureChanges(const Pixels &original, const Pixels &edited, const ChangeOptions &options,
                         const std::function<bool()> &cancelled = {});

// The soft mask at the original's size: the change map stretched to it, grown by `grow` (round) and feathered outward
// by `feather` (Feather Mask's blur). Values under 1e-4 are 0, so where the mask is 0 a Composite Masked returns the
// original exactly. An empty map, a map whose `changed` does not hold width x height of it, or a cancel gives an
// empty mask.
Pixels changeMaskOf(const ChangeMap &map, int width, int height, const ChangeOptions &options,
                    const std::function<bool()> &cancelled = {});

// The squared Euclidean distance of every pixel to the nearest pixel where `set` is non-zero (Felzenszwalb and
// Huttenlocher 2012, exact, linear in the pixels); 1e20 when `set` is empty. Shared by the round grow, shrink and close.
std::vector<float> squaredDistanceTo(const std::vector<uint8_t> &set, int width, int height);

} // namespace fugue::nodes
