#pragma once

// Canvas Region and Canvas Write (#209, epic #206, spec 14.5): the nodes that read a region from a
// canvas (engine/canvas_store.h) and put a result back as a new layer; Canvas New, which makes a canvas
// of a picture; Canvas Select (#238), which keeps a mask as a selection of the canvas.

#include "engine/node_kernel.h"

namespace fugue::nodes {

// Registers fugue/canvas-region, fugue/canvas-write, fugue/canvas-new and fugue/canvas-select.
void addCanvasKernels(Kernels &kernels);

} // namespace fugue::nodes
