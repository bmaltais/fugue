#pragma once

// Align to Original (#809, spec 14.4): undo the small shift and zoom an edit model puts on a picture, measured
// against the picture it was given. Plain functions on float pixel buffers, as color_match.h; the kernel lives in
// align_to_original.cpp and is registered through addAlignToOriginalKernels (nodes/kernels.h).

#include <functional>

#include "nodes/resample.h"

namespace fugue::nodes {

struct AlignLimits {
    double maxShift = 24.0; // px, the largest shift at the centre that is undone
    double maxScale = 0.03; // the largest |scale - 1|, on either axis, that is undone
};

// The drift of `image` against `original`: what sits at (x, y) in the original sits at
// (scaleX * (x - cx) + cx + dx, scaleY * (y - cy) + cy + dy) in the image, with (cx, cy) the picture's centre and
// positions in pixels (a pixel's centre is at its index + 0.5). The same convention as the measuring script of the
// issue, with a scale per axis: the edits measured for #809 zoom unevenly (Qwen 2.1: 0.996 across, 0.9925 down;
// Krea 2: 1.0055 across, 0.9994 down), and one scale left up to 1.2 px at the edges. Rotation measured under 0.0002
// rad (0.1 px at a corner) and is not fitted.
struct AlignDrift {
    enum class Outcome {
        Aligned,      // found within the limits: undo it
        Negligible,   // found, but under 0.05 px anywhere in the frame: nothing to undo
        TooFewTiles,  // too few tiles agree on one shift and zoom (or too few could be measured): not trusted
        BeyondLimits, // found, but beyond max_shift or max_scale: a real reframing, not drift
    };
    Outcome outcome = Outcome::TooFewTiles;
    double dx = 0.0;
    double dy = 0.0;
    double scaleX = 1.0;
    double scaleY = 1.0;
    int measured = 0;      // tiles with enough detail, outside the mask
    int agreeing = 0;      // of them, the ones the fit kept
    double residual = 0.0; // the median distance, in px, of the kept tiles from the fit
};

// Measures the drift. `image` and `original` have one size (the kernel refuses others). `mask` (one channel, the
// image's size, or null) is 1 where the edit changed the picture; tiles that touch it are left out. Steps:
//  1. both to gray (Rec. 601 luma), box-averaged by an integer factor so the long side is about 640 px;
//  2. a phase correlation of the whole pictures (Hann window) for a first shift;
//  3. 64 px tiles at a 32 px step (on the reduced pictures; flat ones, standard deviation under 6/255, left out):
//     phase correlation of each against the edit warped by the fit so far, the peak refined to a fraction of a
//     pixel by a parabola through it and its neighbours, a peak under 0.15 (no clear match) dropped;
//  4. a robust fit of the two scales and the shift: the best of up to 500 tile pairs (RANSAC, a fixed seed, so a run
//     repeats) by the tiles within 1 px, then least squares on the tiles within max(1, 3 x the median distance),
//     three times;
//  5. steps 3 and 4 again on the edit warped (bicubic) by the fit so far, until the update is under 0.01 px or after
//     four rounds: what is left each round is a fraction of a pixel, where the parabola's pull to the nearest
//     whole pixel is small, so the rounds take the result to a few hundredths of a pixel.
// Too few tiles: under 6 kept, or under a quarter of the measured ones.
AlignDrift measureDrift(const Pixels &image, const Pixels &original, const Pixels *mask, const AlignLimits &limits,
                        const std::function<bool()> &cancelled = {});

// `image` moved back by the drift: the pixel at (x, y) takes the image at
// (scaleX * (x - cx) + cx + dx, scaleY * (y - cy) + cy + dy), bilinear, the edges replicated. Every channel, alpha too.
Pixels undoDrift(const Pixels &image, double scaleX, double scaleY, double dx, double dy);

} // namespace fugue::nodes
