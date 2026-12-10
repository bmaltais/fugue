#pragma once

// 360 View's projection (spec 14.2): a perspective view out of an equirectangular picture, in float pixels. The camera's maths and
// conventions are engine/panorama_view.h's.

#include <QString>

#include <array>
#include <functional>
#include <memory>

#include "engine/panorama_view.h"
#include "nodes/pixel_io.h"
#include "nodes/resample.h"

namespace fugue::nodes {

// The panorama as the projection reads it: the picture's own 8-bit, 16-bit or float samples in place (a 16k x 8k RGB picture is 400 MB
// as bytes, 1.6 GB as floats), gray or colour, alpha ignored. Shares its memory when copied.
class PanoramaSource {
public:
    // Reads `pixels` in place: they must outlive the source (a test's own panorama).
    PanoramaSource(const Pixels &pixels);
    // The picture a node input holds; `missing_input` or `media_unreadable` on `input` when it cannot be read.
    static Result<PanoramaSource> of(const Value &picture, const QString &input);

    int width() const { return m_width; }
    int height() const { return m_height; }
    int bands() const { return m_bands; }

private:
    friend struct PanoramaSampler;
    enum class Format { Float, Byte, Short };
    PanoramaSource() = default;

    std::shared_ptr<const void> m_owner; // what holds the samples
    const void *m_data = nullptr;
    Format m_format = Format::Float;
    int m_width = 0;
    int m_height = 0;
    int m_bands = 0;
};

// The picture's red, green and blue (0..1) at `longitude`, `latitude` (radians) as the view reads it: one bicubic sample.
std::array<float, 3> panoramaSample(const PanoramaSource &panorama, double longitude, double latitude);

// The view `camera` sees of `panorama` in a width x height frame: rectilinear, a pixel's ray read bicubic (Catmull-Rom, wrapped across
// the 0/360 edge and over the poles: a row past a pole is the row beside it on the far side of the globe), and supersampled by as many
// samples per side as the pixel's footprint is source pixels wide, so a wide view of a big picture does not alias. RGB, 0..1, rows on
// all cores. The supersampling is at most kMaxSamples a side, and less when the view is so big that its samples would pass
// kSampleBudget (so one view takes seconds, not minutes): a 4096 x 2731 view is read 2 x 2, a 1024 x 683 one up to 8 x 8.
// `cancelled`, when given, is asked between rows (from the workers: it must be callable from any thread); a cancelled view comes back
// part done and the caller drops it.
constexpr int kMaxSamples = 8;
constexpr double kSampleBudget = 64e6;
int maxSamplesPerSide(int width, int height);
Pixels panoramaView(const PanoramaSource &panorama, const panorama::Camera &camera, int width, int height,
                    const std::function<bool()> &cancelled = {});

// The pixels a view's long side holds per degree at the middle of the view, and the panorama's own per degree: a view that asks
// for more than the picture holds is soft.
double viewPixelsPerDegree(int viewLongSide, double focal);
double panoramaPixelsPerDegree(int panoramaWidth);

} // namespace fugue::nodes
