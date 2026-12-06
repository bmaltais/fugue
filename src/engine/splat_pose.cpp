#include "engine/splat_pose.h"

#include "engine/splat_render.h"

#include <algorithm>
#include <cmath>
#include <fstream>

namespace fugue::splats {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMaxPitch = 83;       // degrees: nearer straight up or down the turntable's yaw says little
constexpr double kBoxMargin = 1.25;    // the search's square over the matte's box
constexpr double kBetterBy = 1e-4;     // a score must fall by this to move there
constexpr double kColourWeight = 3;    // the mean colour difference against the silhouettes' overlap
constexpr int kMovesPerStep = 4;

struct Box {
    double size = 0, x = 0, y = 0; // the longer side and the middle; size 0: nothing there
};

Box boxOf(const std::vector<float> &alpha, int width, int height) {
    int left = width, top = height, right = -1, bottom = -1;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            if (alpha[std::size_t(y) * width + x] > 0.5f) {
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }
    if (right < 0)
        return {};
    return {double(std::max(right - left, bottom - top) + 1), (left + right) / 2.0, (top + bottom) / 2.0};
}

// The matte's square window (x0, y0, side in photo pixels) as the search sees it: side x side, the object on black.
struct Window {
    double x0 = 0, y0 = 0, scale = 1; // window pixel = (photo pixel + 0.5 - x0) * scale - 0.5
    std::vector<float> rgb, alpha;
};

Window windowOf(const Matte &matte, const Box &box) {
    constexpr int n = kPoseSearchSide;
    const double side = box.size * kBoxMargin;
    Window out;
    out.x0 = box.x + 0.5 - side / 2;
    out.y0 = box.y + 0.5 - side / 2;
    out.scale = n / side;
    out.rgb.assign(std::size_t(n) * n * 3, 0.0f);
    out.alpha.assign(std::size_t(n) * n, 0.0f);
    // Each window pixel the mean of a grid of samples over its area, at most 4 x 4.
    const int taps = std::clamp(int(std::ceil(1 / out.scale)), 1, 4);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float a = 0, c[3] = {};
            for (int j = 0; j < taps; ++j)
                for (int i = 0; i < taps; ++i) {
                    const int px = int(std::floor(out.x0 + (x + (i + 0.5) / taps) / out.scale));
                    const int py = int(std::floor(out.y0 + (y + (j + 0.5) / taps) / out.scale));
                    if (px < 0 || py < 0 || px >= matte.width || py >= matte.height)
                        continue;
                    const std::size_t p = std::size_t(py) * matte.width + px;
                    a += matte.alpha[p];
                    for (int k = 0; k < 3; ++k)
                        c[k] += matte.rgb[p * 3 + k] * matte.alpha[p];
                }
            const std::size_t p = std::size_t(y) * n + x;
            out.alpha[p] = a / float(taps * taps);
            for (int k = 0; k < 3; ++k)
                out.rgb[p * 3 + k] = c[k] / float(taps * taps);
        }
    return out;
}

struct Trial {
    double yaw = 0, pitch = 0, distance = 0;
};

// A pose with its framing, in the window's pixels.
struct Framed {
    double f = 0, cx = 0, cy = 0;
    double score = 1e9, iou = 0;
};

class Search {
public:
    Search(const Cloud &saved, const Window &window, const Box &target, const std::function<bool()> &cancelled)
        : m_saved(saved), m_window(window), m_target(target), m_cancelled(cancelled) {}

    // `start` with its box on the matte's (`fits` times), then drawn and scored.
    Framed evaluate(const Trial &at, Framed start, int fits) const {
        const Cloud cloud = upright(m_saved, at.yaw, at.distance);
        Framed out = start;
        out.score = 1e9;
        out.iou = 0;
        constexpr int n = kPoseSearchSide;
        const auto draw = [&] {
            view3d::Source source{n, n, out.f, out.f, out.cx, out.cy, at.distance};
            source.pitch = at.pitch;
            return render(cloud, source, view3d::Camera{}, n, n);
        };
        for (int i = 0; i < fits; ++i) {
            if (cancelled())
                return out;
            const Frame frame = draw();
            if (!frame.error.empty())
                return out;
            const Box got = boxOf(frame.alpha, n, n);
            if (got.size <= 0)
                return out;
            // Scaling the focal length scales the picture about the principal point.
            const double zoom = m_target.size / got.size;
            out.cx += m_target.x - (out.cx + (got.x - out.cx) * zoom);
            out.cy += m_target.y - (out.cy + (got.y - out.cy) * zoom);
            out.f *= zoom;
        }
        if (cancelled())
            return out;
        const Frame frame = draw();
        if (!frame.error.empty())
            return out;
        std::size_t both = 0, either = 0;
        double difference = 0;
        for (std::size_t p = 0; p < frame.alpha.size(); ++p) {
            const bool drawn = frame.alpha[p] > 0.5f, wanted = m_window.alpha[p] > 0.5f;
            both += drawn && wanted;
            either += drawn || wanted;
            for (std::size_t c = 0; c < 3; ++c)
                difference += std::abs(frame.rgb[p * 3 + c] - m_window.rgb[p * 3 + c]);
        }
        if (!either)
            return out;
        out.iou = double(both) / double(either);
        out.score = difference / double(frame.rgb.size()) * kColourWeight + (1 - out.iou);
        return out;
    }

    bool cancelled() const { return m_cancelled && m_cancelled(); }

private:
    const Cloud &m_saved;
    const Window &m_window;
    Box m_target; // the matte's box in the window
    const std::function<bool()> &m_cancelled;
};

} // namespace

PhotoPose fitPhotoPose(const Cloud &saved, const PredictedCamera &predicted, const Matte &matte, const std::function<bool()> &cancelled) {
    PhotoPose out;
    out.yaw = predicted.yaw;
    out.pitch = std::clamp(predicted.pitch, -kMaxPitch, kMaxPitch);
    out.distance = predicted.distance;
    const double half = std::tan(predicted.fov * kPi / 360);
    const double side = predicted.crop[2] - predicted.crop[0];
    out.fx = side / 2 / half;
    out.cx = (predicted.crop[0] + predicted.crop[2]) / 2 - 0.5;
    out.cy = (predicted.crop[1] + predicted.crop[3]) / 2 - 0.5;
    if (!(predicted.distance > 0) || !(half > 0) || !(side > 0) || matte.width <= 0 || matte.height <= 0
        || matte.alpha.size() != std::size_t(matte.width) * matte.height || matte.rgb.size() != matte.alpha.size() * 3)
        return out;
    const Box box = boxOf(matte.alpha, matte.width, matte.height);
    if (box.size <= 0)
        return out;
    const Window window = windowOf(matte, box);
    const Box target = boxOf(window.alpha, kPoseSearchSide, kPoseSearchSide);
    if (target.size <= 0)
        return out;
    const Search search(saved, window, target, cancelled);

    Trial best{out.yaw, out.pitch, out.distance};
    Framed start;
    start.f = out.fx * window.scale;
    start.cx = (out.cx + 0.5 - window.x0) * window.scale - 0.5;
    start.cy = (out.cy + 0.5 - window.y0) * window.scale - 0.5;
    Framed held = search.evaluate(best, start, 3);
    if (held.iou <= 0)
        return out;
    // The focal length goes with the distance, so the framing starts out the same at another one.
    const double perDistance = held.f / best.distance;
    const struct {
        double degrees, factor;
    } steps[] = {{10, 1.5}, {5, 1.25}, {2.5, 1.12}, {1.2, 1.06}, {0.6, 1.03}};
    for (const auto &step : steps) {
        for (int move = 0; move < kMovesPerStep && !search.cancelled(); ++move) {
            bool moved = false;
            for (int axis = 0; axis < 3 && !moved; ++axis)
                for (const int sign : {1, -1}) {
                    Trial next = best;
                    Framed from = held;
                    if (axis == 0)
                        next.yaw += sign * step.degrees;
                    else if (axis == 1)
                        next.pitch = std::clamp(next.pitch + sign * step.degrees, -kMaxPitch, kMaxPitch);
                    else {
                        next.distance *= std::pow(step.factor, sign);
                        from.f = perDistance * next.distance;
                    }
                    const Framed there = search.evaluate(next, from, 1);
                    if (there.score < held.score - kBetterBy) {
                        best = next;
                        held = there;
                        moved = true;
                        break;
                    }
                }
            if (!moved)
                break;
        }
    }
    if (search.cancelled())
        return out;
    out.yaw = best.yaw;
    out.pitch = best.pitch;
    out.distance = best.distance;
    out.fx = held.f / window.scale;
    out.cx = (held.cx + 0.5) / window.scale + window.x0 - 0.5;
    out.cy = (held.cy + 0.5) / window.scale + window.y0 - 0.5;
    out.iou = held.iou;
    return out;
}

std::vector<std::string> headerComments(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<std::string> comments;
    std::string line;
    std::size_t bytes = 0;
    for (int c; in && bytes < 65536 && (c = in.get()) != std::char_traits<char>::eof(); ++bytes) {
        if (c != '\n') {
            line.push_back(char(c));
            continue;
        }
        if (line == "end_header")
            return comments;
        if (line.compare(0, 8, "comment ") == 0)
            comments.push_back(line.substr(8));
        line.clear();
    }
    return {};
}

} // namespace fugue::splats
