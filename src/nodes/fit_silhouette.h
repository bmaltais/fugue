#pragma once

// Fit to Silhouette (#1087, spec 14.4): scale and shift a repainted cut-out so its alpha silhouette lies on a
// reference's, where Align to Original finds nothing to measure because the textures differ. Plain functions on float
// pixel buffers; the kernel lives in fit_silhouette.cpp and is registered through addFitSilhouetteKernels
// (nodes/kernels.h).

#include <functional>
#include <optional>

#include "nodes/resample.h"

namespace fugue::nodes {

struct FitLimits {
    double maxShift = 0.08;   // the largest shift at the centre, as a fraction of the picture's larger side
    double scaleRange = 0.12; // the content is scaled by 1 +- this at most
    double minGain = 0.02;    // the IoU the fit must add, else it is not trusted (the kernel passes the image through)
};

// A fit: the content is scaled by `scale` about the picture's centre, then moved by (dx, dy) px. `before` and `after` are
// the IoU of the silhouettes without and with it, measured on the reduced masks.
struct SilhouetteFit {
    double scale = 1.0;
    double dx = 0.0;
    double dy = 0.0;
    double before = 0.0;
    double after = 0.0;
    double gain() const { return after - before; }
};

// The fit of `alpha` (one channel, 0..1) onto `reference` (one channel, the same size) that maximises the IoU of the two
// (sum of min over sum of max, so a soft edge counts for what it covers). A coarse grid of scales and shifts on masks
// of a 64 px long side finds the basin; a coordinate descent with halving steps on masks of a 256 px long side (the
// picture itself when smaller) then takes it to about a tenth of a reduced pixel. Nothing when either is empty (no
// pixel above 0.5) or when cancelled. The limits bound the search, they do not decide whether the fit is used.
std::optional<SilhouetteFit> fitSilhouette(const Pixels &alpha, const Pixels &reference, const FitLimits &limits,
                                           const std::function<bool()> &cancelled = {});

// `rgba` (4 channels, straight alpha) moved by the fit: premultiplied, bilinear (undoDrift), nothing outside the old
// frame (pixels outside come out transparent). Same size. A cancelled warp comes back empty.
Pixels fitted(const Pixels &rgba, const SilhouetteFit &fit, const std::function<bool()> &cancelled = {});

} // namespace fugue::nodes
