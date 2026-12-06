#pragma once

// Straighten's pixels (#953): a picture turned by any angle about its centre with engine/straighten.h's maths.

#include "nodes/resample.h"

namespace fugue::nodes {

// `in` turned clockwise by `angle` degrees, bilinear. `keepAll` false: cut to the largest rectangle of the picture's shape with
// no empty corner (straighten::keptSize), the same channels. `keepAll` true: the box that holds the whole turned picture, the
// corners transparent (a picture with no alpha gains one). An angle that turns nothing gives `in` as it is.
Pixels straightened(const Pixels &in, double angle, bool keepAll);

} // namespace fugue::nodes
