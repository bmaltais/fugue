// image.object3d (TripoSplat, spec 8.1): what needs neither ONNX Runtime nor the engine, so it is tested on its own
// (helper/test/object3d_test.cpp): the model's input from a picture with an alpha channel, the seeded draws, the Euler
// sampler, the octree of points, the Gaussians as a splat and the predicted camera, and the checks of the five .onnx files.
//
// The host steps follow TripoSplat's released code (github.com/VAST-AI-Research/TripoSplat, MIT): preprocess_image
// byte for byte (Pillow's resize in pil_resize.h), FlowEulerCfgSampler, the systematic sampling of the octree and
// Gaussian.save_ply's frame. The random draws are the helper's own, not PyTorch's: the same seed gives the same file
// here, not the one PyTorch would give.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "engine/splat_file.h"
#include "json.hpp"
#include "onnx_file.h"
#include "pil_resize.h"

namespace fugue_helper {

namespace splats = fugue::splats; // the app's splat file (engine/splat_file.h)

constexpr int kObjectSide = 1024;      // the model's input square
constexpr int kObjectTokens = 4101;    // DINOv3's and the VAE's tokens
constexpr int kObjectLatents = 8192;   // the flow model's latent tokens, 16 channels each
constexpr int kObjectChannels = 16;
constexpr int kObjectCamera = 5;       // direction (3), 1 / distance, half width at the origin
constexpr int kObjectNoise = 32 * 128 * 128; // the VAE encoder's draw
constexpr int kOctreeLevels = 8;
constexpr int kGaussiansPerPoint = 32;
constexpr int kGaussiansMin = 32768, kGaussiansMax = 262144;
constexpr int kObjectStepsMax = 100;
constexpr double kObjectShift = 3.0;

// The picture's limits, refused before it is decoded: the shorter side is scaled to 1024, so a long strip would be huge.
constexpr int kObjectMaxSide = 16384;
constexpr long long kObjectMaxPixels = 64LL * 1000 * 1000;
constexpr int kObjectMaxAspect = 8;

inline std::string objectImageError(int width, int height) {
    if (width < 1 || height < 1)
        return "the picture is empty";
    const std::string size = std::to_string(width) + " x " + std::to_string(height);
    if (width > kObjectMaxSide || height > kObjectMaxSide || static_cast<long long>(width) * height > kObjectMaxPixels)
        return "the picture is " + size + "; at most " + std::to_string(kObjectMaxSide) + " pixels on a side and 64 megapixels";
    if (std::max(width, height) > static_cast<long long>(kObjectMaxAspect) * std::min(width, height))
        return "the picture is " + size + "; its longer side is at most " + std::to_string(kObjectMaxAspect) + " times the shorter";
    return {};
}

// ---- the model's input ----

struct ObjectInput {
    std::vector<float> chw;   // [3][1024][1024], 0..1: the object on black
    std::vector<uint8_t> rgb; // the same as bytes, row-major
    // The square the model saw, in the picture's own pixels (x0, y0, x1, y1; it may reach past the picture).
    std::array<double, 4> crop{};
    std::string error; // why there is no input
};

// `rgba` is width x height x 4, straight alpha, a size objectImageError accepts. TripoSplat's preprocess_image: the
// shorter side to 1024, the alpha eroded by one pixel, a square of 1.2 times the object's bounding box around its
// middle (transparent past the picture), resized to 1024 x 1024 and laid on black.
inline ObjectInput objectInput(const uint8_t *rgba, int width, int height) {
    ObjectInput out;
    const double s = double(kObjectSide) / std::min(width, height);
    // Python's round: halves to even, as nearbyint in the default rounding mode.
    const int w = std::max(1, int(std::nearbyint(width * s))), h = std::max(1, int(std::nearbyint(height * s)));
    const std::vector<uint8_t> scaled = resizeLanczosRgba(rgba, width, height, w, h);
    bool transparent = false;
    for (std::size_t i = 3; i < scaled.size() && !transparent; i += 4)
        transparent = scaled[i] < 255;
    if (!transparent) {
        out.error = "the picture has no transparency: this operation does not remove the background; give it a cut-out (an image with alpha)";
        return out;
    }
    // MinFilter(3) on the alpha, the edge pixels repeated.
    std::vector<uint8_t> alpha(std::size_t(w) * h), rows(std::size_t(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const auto at = [&](int xx) { return scaled[(std::size_t(y) * w + std::clamp(xx, 0, w - 1)) * 4 + 3]; };
            rows[std::size_t(y) * w + x] = std::min({at(x - 1), at(x), at(x + 1)});
        }
    int left = w, top = h, right = -1, bottom = -1;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const auto at = [&](int yy) { return rows[std::size_t(std::clamp(yy, 0, h - 1)) * w + x]; };
            const uint8_t a = std::min({at(y - 1), at(y), at(y + 1)});
            alpha[std::size_t(y) * w + x] = a;
            if (a) {
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }
        }
    const double cx = (left + right) / 2.0, cy = (top + bottom) / 2.0;
    const double half = std::max(right - left, bottom - top) / 2.0 * 1.2;
    const int x0 = int(cx - half), y0 = int(cy - half), x1 = int(cx + half), y1 = int(cy + half); // toward zero, as int()
    if (right < 0 || x1 <= x0 || y1 <= y0) {
        out.error = "there is no object in the picture: it is (almost) entirely transparent";
        return out;
    }
    const int cw = x1 - x0, ch = y1 - y0;
    std::vector<uint8_t> crop(std::size_t(cw) * ch * 4, 0);
    for (int y = std::max(0, -y0); y < ch && y + y0 < h; ++y) {
        const int from = std::max(0, -x0), to = std::min(cw, w - x0);
        for (int x = from; x < to; ++x) {
            const std::size_t p = std::size_t(y + y0) * w + (x + x0);
            uint8_t *d = &crop[(std::size_t(y) * cw + x) * 4];
            std::memcpy(d, &scaled[p * 4], 3);
            d[3] = alpha[p];
        }
    }
    const std::vector<uint8_t> square = resizeLanczosRgba(crop.data(), cw, ch, kObjectSide, kObjectSide);
    const std::size_t plane = std::size_t(kObjectSide) * kObjectSide;
    out.rgb.resize(plane * 3);
    out.chw.resize(plane * 3);
    for (std::size_t i = 0; i < plane; ++i)
        for (int c = 0; c < 3; ++c) {
            // Image.paste on black with the alpha as its mask.
            const unsigned t = unsigned(square[i * 4 + c]) * square[i * 4 + 3] + 128;
            const uint8_t v = uint8_t(((t >> 8) + t) >> 8);
            out.rgb[i * 3 + c] = v;
            out.chw[c * plane + i] = float(v) / 255.0f;
        }
    const double sx = double(width) / w, sy = double(height) / h;
    out.crop = {x0 * sx, y0 * sy, x1 * sx, y1 * sy};
    return out;
}

// ---- the seeded draws ----

namespace object_detail {

inline uint64_t mix(uint64_t x) {
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// A draw in [0, 1) that depends on its key alone: the hash of the spike's reference (SplitMix64's output step without
// its first shift), its top 24 bits.
inline float keyed(uint64_t key) {
    uint64_t x = (key + 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    x ^= x >> 31;
    return float(double(x >> 40) / double(1 << 24));
}

// The seed's part of an octree key. Seeds under 2^24 sit above the cell's bits; the rest of a larger one is folded in.
inline uint64_t salt(uint64_t seed) { return (seed << 40) + (seed >> 24) * 0xD1B54A32D192ED03ull; }

inline uint64_t cell(const std::array<int, 3> &c) { return (uint64_t(c[0]) << 20) | (uint64_t(c[1]) << 10) | uint64_t(c[2]); }

} // namespace object_detail

// Which of the sampler's noises: each its own sequence.
enum class Noise : uint64_t { Vae = 1, Latent = 2, Camera = 3 };

// `count` standard normal numbers of `seed`: SplitMix64 through Box-Muller (std::normal_distribution differs between
// libraries).
inline std::vector<float> gaussianNoise(uint64_t seed, Noise which, std::size_t count) {
    std::vector<float> out(count);
    uint64_t state = object_detail::mix(seed + 0x9E3779B97F4A7C15ull) ^ object_detail::mix(uint64_t(which));
    const auto next = [&state] { return object_detail::mix(state += 0x9E3779B97F4A7C15ull); };
    for (std::size_t i = 0; i < count; i += 2) {
        const double u = double((next() >> 11) + 1) * 0x1p-53, v = double(next() >> 11) * 0x1p-53;
        const double r = std::sqrt(-2.0 * std::log(u)), a = 2.0 * 3.14159265358979323846 * v;
        out[i] = float(r * std::cos(a));
        if (i + 1 < count)
            out[i + 1] = float(r * std::sin(a));
    }
    return out;
}

// ---- the sampler ----

// The times of the Euler steps, from 1 to 0, more of them at the noisy end.
inline std::vector<double> flowSchedule(int steps, double shift = kObjectShift) {
    std::vector<double> t(std::size_t(steps) + 1);
    for (int i = 0; i <= steps; ++i) {
        const double l = 1.0 - double(i) / steps;
        t[std::size_t(i)] = shift * l / (1 + (shift - 1) * l);
    }
    return t;
}

struct FlowState {
    std::vector<float> latent, camera;
};

// Euler steps with classifier-free guidance against zeroed features. `velocity(x, t1000, conditioned, v)` fills `v`
// with the model's velocity at `x` (false: stop). Guidance 1 or less asks only for the conditioned one.
template <class Velocity> bool sampleFlow(FlowState &x, int steps, double guidance, Velocity &&velocity) {
    const std::vector<double> t = flowSchedule(steps);
    const bool guided = guidance > 1;
    const float cfg = float(guidance);
    FlowState positive, negative;
    for (int i = 0; i < steps; ++i) {
        const float time = float(1000 * t[std::size_t(i)]);
        if (!velocity(x, time, true, positive) || (guided && !velocity(x, time, false, negative)))
            return false;
        const float dt = float(t[std::size_t(i)] - t[std::size_t(i) + 1]);
        const auto step = [&](std::vector<float> &value, const std::vector<float> &v, const std::vector<float> &n) {
            for (std::size_t k = 0; k < value.size(); ++k)
                value[k] -= (guided ? cfg * v[k] - (cfg - 1) * n[k] : v[k]) * dt;
        };
        step(x.latent, positive.latent, negative.latent);
        step(x.camera, positive.camera, negative.camera);
    }
    return true;
}

// ---- the octree of points ----

// Systematic sampling: a node's `count` points handed to its eight children by the softmax of `logits`, with one draw
// `u` in [0, 1).
inline std::array<uint32_t, 8> splitCounts(const float *logits, uint32_t count, float u) {
    std::array<float, 8> p{};
    const float highest = *std::max_element(logits, logits + 8);
    for (int i = 0; i < 8; ++i)
        p[i] = std::exp(logits[i] - highest);
    const auto sum = [&p] { return ((p[0] + p[1]) + (p[2] + p[3])) + ((p[4] + p[5]) + (p[6] + p[7])); };
    float total = sum();
    for (float &v : p)
        v /= total;
    total = std::max(sum(), 1.0f);
    const float most = float(1 - 1e-7);
    std::array<float, 8> cdf{};
    float running = 0;
    for (int i = 0; i < 8; ++i) {
        running += p[i] / total;
        cdf[i] = std::min(running, most);
    }
    std::array<uint32_t, 8> out{};
    const float first = float(double(u) / count);
    for (uint32_t k = 0; k < count; ++k) {
        const float at = std::min(first + float(k) / float(count), most);
        const auto found = std::lower_bound(cdf.begin(), cdf.end(), at) - cdf.begin();
        ++out[std::size_t(std::min<std::ptrdiff_t>(found, 7))];
    }
    return out;
}

// `count` points in the unit cube, where the object is. `logits(parents, resolution, out)` fills 8 logits for each
// parent (3 floats each, its centre) at the children's `resolution` and returns false to stop; out of range or not
// finite logits also stop (`error`). The draws are keyed by the cell, so they do not depend on the order.
template <class Logits> bool octreePoints(Logits &&logits, uint32_t count, uint64_t seed, std::vector<float> &points, std::string &error) {
    using namespace object_detail;
    // x fastest.
    static constexpr int child[8][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}, {0, 0, 1}, {1, 0, 1}, {0, 1, 1}, {1, 1, 1}};
    std::vector<std::array<int, 3>> cells{{0, 0, 0}};
    std::vector<uint32_t> counts{count};
    const uint64_t seedPart = salt(seed);
    for (int level = 1; level <= kOctreeLevels; ++level) {
        std::vector<float> parents;
        parents.reserve(cells.size() * 3);
        for (const auto &c : cells)
            for (int a = 0; a < 3; ++a)
                parents.push_back((float(c[a]) + 0.5f) / float(1 << (level - 1)));
        std::vector<float> out;
        if (!logits(parents, 1 << level, out))
            return false;
        if (out.size() != cells.size() * 8 || !std::all_of(out.begin(), out.end(), [](float v) { return std::isfinite(v); })) {
            error = "the octree model's logits are not 8 finite numbers a cell";
            return false;
        }
        std::vector<std::array<int, 3>> nextCells;
        std::vector<uint32_t> nextCounts;
        for (std::size_t i = 0; i < cells.size(); ++i) {
            const float u = keyed(cell(cells[i]) + (uint64_t(level) << 31) + seedPart);
            const std::array<uint32_t, 8> split = splitCounts(&out[i * 8], counts[i], u);
            for (int k = 0; k < 8; ++k)
                if (split[std::size_t(k)]) {
                    nextCells.push_back({cells[i][0] * 2 + child[k][0], cells[i][1] * 2 + child[k][1], cells[i][2] * 2 + child[k][2]});
                    nextCounts.push_back(split[std::size_t(k)]);
                }
        }
        cells.swap(nextCells);
        counts.swap(nextCounts);
    }
    points.clear();
    points.reserve(std::size_t(count) * 3);
    for (std::size_t i = 0; i < cells.size(); ++i)
        for (uint32_t rank = 0; rank < counts[i]; ++rank) {
            const uint64_t key = (cell(cells[i]) + seedPart) * 100003ull + uint64_t(rank) * 3;
            for (int a = 0; a < 3; ++a)
                points.push_back((float(cells[i][a]) + keyed(key + uint64_t(a))) / float(1 << kOctreeLevels));
        }
    return true;
}

// The number of Gaussians asked, as a multiple of 32 (halves to even, as TripoSplat rounds it).
inline int roundedGaussians(int asked) { return int(std::nearbyint(double(asked) / kGaussiansPerPoint)) * kGaussiansPerPoint; }

// ---- the Gaussians and the camera ----

// The decoder's Gaussians (model frame, Z up: centres, colour coefficients, opacities, deviations, quaternions w x y z
// of any length) as the splat TripoSplat saves: turned by [[1,0,0],[0,0,-1],[0,1,0]] (spec 14.7).
inline splats::Cloud objectCloud(const std::vector<float> &xyz, const std::vector<float> &dc, const std::vector<float> &opacity,
                                 const std::vector<float> &scale, const std::vector<float> &rotation) {
    splats::Cloud cloud;
    const std::size_t n = opacity.size();
    cloud.xyz.resize(n * 3);
    cloud.colour.resize(n * 3);
    cloud.rotation.assign(n * 4, 0.0f);
    cloud.scale = scale;
    cloud.opacity = opacity;
    const float h = float(std::sqrt(0.5)); // the turn as a quaternion: (h, h, 0, 0)
    for (std::size_t i = 0; i < n; ++i) {
        cloud.xyz[i * 3] = xyz[i * 3];
        cloud.xyz[i * 3 + 1] = -xyz[i * 3 + 2];
        cloud.xyz[i * 3 + 2] = xyz[i * 3 + 1];
        for (int c = 0; c < 3; ++c)
            cloud.colour[i * 3 + c] = float(0.5 + splats::kShC0 * dc[i * 3 + c]);
        const float *q = &rotation[i * 4];
        const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (!(length > 0) || !std::isfinite(length))
            continue; // all zero: a bad one, not drawn
        const float w = q[0] / length, x = q[1] / length, y = q[2] / length, z = q[3] / length;
        float *r = &cloud.rotation[i * 4];
        r[0] = h * (w - x);
        r[1] = h * (x + w);
        r[2] = h * (y - z);
        r[3] = h * (z + y);
    }
    return cloud;
}

// The camera the flow model predicted, in the model's frame (Z up): it looks at the origin from
// distance * (sin yaw cos pitch, cos yaw cos pitch, sin pitch). `fov` is of the square render TripoSplat was trained
// on, not of the crop the model saw: fit the framing to the picture's matte before laying a render over it.
struct ObjectCamera {
    double yaw = 0, pitch = 0, distance = 0, fov = 0; // degrees
    std::array<float, kObjectCamera> raw{};
};

inline ObjectCamera objectCamera(const float raw[kObjectCamera]) {
    ObjectCamera camera;
    std::copy(raw, raw + kObjectCamera, camera.raw.begin());
    const double degrees = 180.0 / 3.14159265358979323846;
    const double x = raw[0], y = raw[1], z = raw[2], k = raw[3], halfWidth = raw[4];
    const double length = std::sqrt(x * x + y * y + z * z);
    if (length > 0) {
        camera.yaw = std::atan2(x, y) * degrees;
        camera.pitch = std::asin(std::clamp(z / length, -1.0, 1.0)) * degrees;
    }
    if (k < 1e-3) { // orthographic
        camera.distance = 1000;
        camera.fov = 2 * std::atan(halfWidth / 1000) * degrees;
    } else {
        camera.distance = 1 / k;
        camera.fov = 2 * std::atan(halfWidth * k) * degrees;
    }
    return camera;
}

// The line the splat's header carries as `comment fugue splat {json}` (spec 14.7).
inline std::string objectComment(const ObjectCamera &camera, int width, int height, const std::array<double, 4> &crop, uint64_t seed,
                                 int steps, double guidance) {
    const nlohmann::json header{{"fugue_splat", 1},
                                {"model", "triposplat"},
                                {"camera",
                                 {{"yaw", camera.yaw},
                                  {"pitch", camera.pitch},
                                  {"distance", camera.distance},
                                  {"fov", camera.fov},
                                  {"raw", camera.raw}}},
                                {"width", width},
                                {"height", height},
                                {"crop", crop},
                                {"seed", seed},
                                {"steps", steps},
                                {"guidance", guidance}};
    return "fugue splat " + header.dump();
}

// ---- the five .onnx files ----

enum class ObjectGraph { Dinov3, Vae, Flow, Octree, Gs };

struct WantedValue {
    const char *name;
    std::vector<int64_t> dims; // -1: any
    int elemType;              // 1 float, 7 int64
};

struct WantedGraph {
    const char *what;
    std::vector<WantedValue> inputs;
    std::vector<const char *> outputs;
};

inline const WantedGraph &wantedGraph(ObjectGraph which) {
    static const std::vector<int64_t> image{1, 3, kObjectSide, kObjectSide}, latent{1, kObjectLatents, kObjectChannels};
    static const WantedGraph graphs[] = {
        {"TripoSplat's DINOv3 encoder", {{"image", image, 1}}, {"feature1"}},
        {"TripoSplat's VAE encoder", {{"image", image, 1}, {"noise", {1, 32, 128, 128}, 1}}, {"feature2"}},
        {"TripoSplat's flow model",
         {{"latent", latent, 1},
          {"camera", {1, 1, kObjectCamera}, 1},
          {"t", {1}, 1},
          {"feature1", {1, kObjectTokens, 1280}, 1},
          {"feature2", {1, kObjectTokens, 128}, 1}},
         {"v_latent", "v_camera"}},
        {"TripoSplat's octree decoder", {{"points", {1, -1, 3}, 1}, {"level", {1}, 7}, {"latent", latent, 1}}, {"logits"}},
        {"TripoSplat's Gaussian decoder", {{"points", {1, -1, 3}, 1}, {"latent", latent, 1}}, {"xyz", "f_dc", "opacity", "scale", "rotation"}},
    };
    return graphs[static_cast<int>(which)];
}

// Why the graph is not that file of a TripoSplat export (empty: it is): exactly its inputs, with their types and
// shapes (a dynamic dimension fits any), and its outputs in float or float16.
inline std::string objectGraphError(const OnnxGraph &graph, ObjectGraph which) {
    if (!graph.ok)
        return "not an ONNX model (no graph could be read)";
    const WantedGraph &wanted = wantedGraph(which);
    const std::string not_ = std::string("not ") + wanted.what + ": ";
    if (graph.inputs.size() != wanted.inputs.size())
        return not_ + "it takes " + std::to_string(graph.inputs.size()) + " inputs, not " + std::to_string(wanted.inputs.size());
    const auto find = [](const std::vector<OnnxValue> &values, const char *name) {
        return std::find_if(values.begin(), values.end(), [&](const OnnxValue &v) { return v.name == name; });
    };
    for (const WantedValue &input : wanted.inputs) {
        const auto found = find(graph.inputs, input.name);
        if (found == graph.inputs.end())
            return not_ + "it has no input " + input.name;
        bool fits = found->elemType == input.elemType && found->dims.size() == input.dims.size();
        for (std::size_t i = 0; fits && i < input.dims.size(); ++i)
            fits = found->dims[i] == -1 || input.dims[i] == -1 || found->dims[i] == input.dims[i];
        if (!fits)
            return not_ + "its input \"" + input.name + "\" has another type or shape";
    }
    for (const char *name : wanted.outputs) {
        const auto found = find(graph.outputs, name);
        if (found == graph.outputs.end())
            return not_ + "it has no output " + name;
        if (found->elemType != 1 && found->elemType != 10)
            return not_ + "its output \"" + name + "\" is not float";
    }
    return {};
}

// Where the progress bar stands: the checks, the two encoders, the flow model loaded, the sampling, the octree, the file.
constexpr double kObjectChecked = 0.02, kObjectEncoded = 0.10, kObjectFlowLoaded = 0.15, kObjectSampled = 0.90, kObjectOctree = 0.95,
                 kObjectDecoded = 0.99;

} // namespace fugue_helper
