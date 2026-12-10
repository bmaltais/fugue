#pragma once

// 360 View's projection (spec 14.2): a perspective view out of an equirectangular picture, in float pixels. The camera's maths and
// conventions are engine/panorama_view.h's.

#include "engine/panorama_view.h"
#include "nodes/resample.h"

namespace fugue::nodes {

// The picture at `longitude`, `latitude` (radians) as the bicubic (Catmull-Rom) kernel reads it: wrapped across the 0/360 edge, and
// across a pole (a row past the top or bottom is the row beside it on the far side of the globe). `channel` 0..2.
float panoramaSample(const Pixels &panorama, double longitude, double latitude, int channel);

// The view `camera` sees of `panorama` (3 or 4 channels; alpha is dropped) in a width x height frame: rectilinear, a pixel's ray
// read bicubic, and supersampled by as many samples per side as the pixel's footprint is source pixels wide (at most kMaxSamples), so a wide view
// of a big picture does not alias. Rows run on all cores. RGB, 0..1.
constexpr int kMaxSamples = 8;
Pixels panoramaView(const Pixels &panorama, const panorama::Camera &camera, int width, int height);

// The pixels a view's long side holds per source pixel at the middle of the view (above 1: the view is bigger than the source's own
// detail, so it is soft).
double upsampling(int viewLongSide, double focal, int panoramaWidth);

} // namespace fugue::nodes
