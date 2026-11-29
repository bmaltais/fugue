#pragma once

// Collage (#789, spec 14.2): the layout of pictures of mixed shapes in one picture of a fixed aspect ratio. The
// kernel lives in collage.cpp and is registered through addCollageKernels (nodes/kernels.h).

#include <QRect>

#include <vector>

namespace fugue::nodes {

// Where the padding goes: for rows, Start is the top and End the bottom; for columns (the transposed layout), the
// left and the right.
enum class CollageAlign { Center, Start, End };

struct CollageParams {
    int width = 0;  // the output, in pixels
    int height = 0;
    int gap = 0;    // between pictures and around the edge
    bool bestFit = false; // may reorder the pictures to waste less space
    CollageAlign align = CollageAlign::Center;
};

struct CollageLayout {
    bool columns = false;      // the pictures stand in columns instead of rows
    std::vector<int> order;    // picture indexes in the order they are placed
    std::vector<QRect> rects;  // rects[k] is where picture order[k] goes; each keeps its own shape (to a pixel)
    double coverage = 0.0;     // the share of the output the pictures cover
};

// `ratios` are width / height of each picture (all above 0). Rows are justified: a row is scaled to the full
// width, its height is the width over the sum of the ratios. Row breaks come from a linear partition (equal row
// aspect sums) tried for every row count and scored by what the pictures cover once the block is fitted into the
// output; columns are the same problem transposed and win only when they cover more. Empty when the output has
// no room inside the gap.
CollageLayout layoutCollage(const std::vector<double> &ratios, const CollageParams &params);

} // namespace fugue::nodes
