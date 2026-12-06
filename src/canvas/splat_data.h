#pragma once

// What the 3D viewport needs of a Gaussian splat before the GPU draws it (spec 14.7): the file read and turned upright
// into the texels the shader fetches (canvas/shaders/splats/), and the order the Gaussians are blended in for a camera.
// Both run off the window's thread. What a splat looks like is engine/splat_render.h's; no Qt Quick and no GPU here.

#include "engine/splat_render.h"

#include <QString>
#include <QVariantMap>

#include <cstdint>
#include <memory>
#include <vector>

namespace fugue {

// The most Gaussians the viewport takes: 256 MB of texels, and a sort of a tenth of a second. TripoSplat makes 262,144.
// A bigger file (the reader takes up to 16 million) is refused with a sentence.
constexpr std::uint64_t kMaxViewSplats = 4ull * 1024 * 1024;
// The most Gaussians are drawn over one pixel of the target, on average (a target counts as 256 x 256 at least): beyond
// it the furthest are left out, so no file stalls the GPU (the processor render refuses such a file, kWorkPerPixel).
constexpr int kViewWorkPerPixel = 1024;
constexpr int kSplatTexels = 4; // RGBA32F texels a Gaussian
constexpr int kSplatRow = 1024; // Gaussians a row of the texture (the shader's)

// What a viewport shows a splat from, as plain numbers (QML's map): `file`, the PLY; `yaw` (degrees) and `distance`,
// which splats::upright takes to turn the saved frame into the view's world (distance, > 0, is also the orbit's pivot);
// and the photo's pinhole, `width`, `height`, `fx`, `fy` (fx when absent), `cx`, `cy` (the middle when absent), in
// pixels, centres on whole numbers (view3d::Source). `pitch` (degrees, 0 when absent) is the photo camera's: Camera{} is
// then the photo's camera (view3d::Source::pitch).
struct SplatSpec {
    QString file;
    double yaw = 0;
    view3d::Source source;
    bool valid() const;
};
SplatSpec splatSpec(const QVariantMap &map);

struct SplatData {
    view3d::Source source;
    // 4 * kSplatTexels floats a Gaussian: centre and opacity; then for each of its three axes the axis times its
    // standard deviation, with one of red, green and blue (0..1). A Gaussian that can never be seen is left out. Zeros
    // fill the last row of the texture, so it is uploaded as it is.
    std::vector<float> texels;
    std::vector<float> reach; // 2 a Gaussian: its two largest deviations, for the work estimate
    QString error;            // why it cannot be shown; empty when it can
    std::size_t count() const { return reach.size() / 2; }
};
std::shared_ptr<SplatData> loadSplat(const SplatSpec &spec, std::uint64_t most = kMaxViewSplats);

// The Gaussians for one camera, furthest first (the order they are blended in: the processor render's, reversed).
struct SplatOrder {
    std::vector<float> indices; // whole numbers (exact in a float to 2^24), what the vertex shader gets
    bool partial = false;       // the furthest were left out (kViewWorkPerPixel)
    double work = 0;            // the Gaussians over a pixel of the target, on average, as estimated
};
// `width` x `height` is the target's size in pixels; `source` the frame's (view3d::framed of the splat's).
std::shared_ptr<SplatOrder> sortSplats(const SplatData &data, const view3d::Camera &camera, const view3d::Source &source, int width,
                                       int height, int workPerPixel = kViewWorkPerPixel);

} // namespace fugue
