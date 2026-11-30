#pragma once

// The 3D View node's render (spec 14.6): a point cloud seen through a camera, drawn on the processor as the viewport
// on the node's face draws it on the GPU (canvas/point_cloud_item.cpp), with the same camera (view_camera.h): a
// z-buffer of squares pointSize() * kPointScale pixels wide, only points between kNear and kFar pivot depths in front
// of the camera, black where no point lands. Then what an edit model needs of it: the blank areas as a mask, grown,
// and on request filled with the colours around them (the owner's push-pull renderer). Plain C++17, no Qt.

#include "engine/points_file.h"
#include "engine/view_camera.h"

#include <cstdint>
#include <vector>

namespace fugue::view3d {

struct Frame {
    int width = 0;
    int height = 0;
    std::vector<float> rgb;          // 3 per pixel, 0..1, row-major; black where no point landed
    std::vector<std::uint8_t> blank; // 1 per pixel: 1 where no point landed
};

// The view of `cloud` through `camera` in a frame of `width` x `height` (the photo's aspect, any size: the photo's
// pixels are scaled to it as the viewport scales them to its own). A point whose confidence is 0 (its maker could not
// place it) is left out. Where two points land on a pixel the nearer one is kept, the first of equals.
Frame render(const points::Cloud &cloud, const Camera &camera, int width, int height);

// The cracks a moved view opens where a surface turns away from the camera (its points spread further apart than their
// squares): blank areas no square of 2 * radius + 1 pixels fits in are filled with the mean of their filled
// neighbours, ring by ring, and are no longer blank; wider blank areas stay. As the 3D View pack's numpy render did.
// The viewport on the node's face shows the cracks (it is a preview); the node's view and mask have them filled.
void fillCracks(Frame &frame, int radius);

// `mask` (1 per pixel, non-zero set) grown by `radius` pixels in every direction (a square), as 0 or 1.
std::vector<std::uint8_t> grown(const std::vector<std::uint8_t> &mask, int width, int height, int radius);

// The distance in pixels from each pixel to the nearest one that is not blank (exact Euclidean); 1e4 everywhere
// when every pixel is blank.
std::vector<float> distanceToFilled(const std::vector<std::uint8_t> &blank, int width, int height);

// The colours of `frame`'s filled pixels spread into its blank ones (push-pull: a pyramid of 2 x 2 means of the
// filled pixels, `levels` deep, and back down, each level's gaps from the coarser one), the filled pixels kept.
// Nothing filled anywhere stays black. The port of the owner's push_color and pull_color shaders, as the 3D View
// pack had them in numpy, with one change: a coarser level is enlarged premultiplied by its weight, so an empty
// coarse pixel does not darken the colour spread next to it.
std::vector<float> pushPull(const Frame &frame, int levels = 8);

// Blank areas "smooth": the blank pixels filled by pushPull and faded to black with their distance to the nearest
// filled pixel, exp(-(d / sigma)^2), so near the picture the fill is the colours around it and far from it black.
void smoothBlanks(Frame &frame, double sigma);

} // namespace fugue::view3d
