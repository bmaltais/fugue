#include "engine/splat_render.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace fugue::splats {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kBandRows = 16; // the rows one thread composites at a time
// A splat reaching more bands than this is kept in one list all bands read, so the bands' lists stay a few entries a
// splat however big the splats are.
constexpr int kListedBands = 4;

// Runs job(0) .. job(count - 1) on `threads` threads, each taking the next job as it finishes one. A job that throws
// stops the rest; its exception is thrown here once every thread has ended.
template <typename Job>
void parallel(int threads, std::size_t count, const Job &job) {
    std::atomic<std::size_t> next{0};
    std::exception_ptr thrown;
    std::mutex lock;
    const auto work = [&] {
        try {
            for (std::size_t i; (i = next.fetch_add(1)) < count;)
                job(i);
        } catch (...) {
            const std::lock_guard<std::mutex> hold(lock);
            thrown = std::current_exception();
            next.store(count);
        }
    };
    std::vector<std::thread> others;
    others.reserve(std::size_t(std::max(threads, 1)));
    try {
        for (int t = 1; t < threads && std::size_t(t) < count; ++t)
            others.emplace_back(work);
    } catch (const std::system_error &) {
        // no more threads to be had: those there are do the work
    }
    work();
    for (std::thread &thread : others)
        thread.join();
    if (thrown)
        std::rethrow_exception(thrown);
}

// 0..1, and 0 for what is not a number.
float unit(float v) { return v > 0 ? std::min(v, 1.0f) : 0.0f; }

// A projected splat ready to composite.
struct Drawn {
    float u, v;
    float a, b, c;   // the inverse covariance: d^T V^-1 d = a dx^2 + 2 b dx dy + c dy^2
    float limit;     // the largest d^T V^-1 d whose alpha reaches kMinAlpha
    float opacity;
    float red, green, blue;
    float depth;
    int left, right, top, bottom; // the pixels it can reach, inside the frame
};

} // namespace

std::optional<Projected> project(const Cloud &cloud, std::size_t i, const view3d::Pose &pose, const view3d::Intrinsics &view,
                                 double nearest, double furthest) {
    const auto &R = pose.rotation; // camera to world
    const double d[3] = {cloud.xyz[i * 3] - pose.centre[0], cloud.xyz[i * 3 + 1] - pose.centre[1],
                         cloud.xyz[i * 3 + 2] - pose.centre[2]};
    double p[3];
    for (std::size_t k = 0; k < 3; ++k)
        p[k] = R[0][k] * d[0] + R[1][k] * d[1] + R[2][k] * d[2];
    const double z = p[2];
    if (!(z > nearest) || !(z < furthest))
        return std::nullopt;
    const double opacity = cloud.opacity[i];
    if (!(opacity >= kMinAlpha))
        return std::nullopt;
    const double w = cloud.rotation[i * 4], x = cloud.rotation[i * 4 + 1], y = cloud.rotation[i * 4 + 2], q = cloud.rotation[i * 4 + 3];
    if (!(w * w + x * x + y * y + q * q > 0.5))
        return std::nullopt;
    const double Q[3][3] = {{1 - 2 * (y * y + q * q), 2 * (x * y - w * q), 2 * (x * q + w * y)},
                            {2 * (x * y + w * q), 1 - 2 * (x * x + q * q), 2 * (y * q - w * x)},
                            {2 * (x * q - w * y), 2 * (y * q + w * x), 1 - 2 * (x * x + y * y)}};
    // The Jacobian's rows (fx/z, 0, -fx x/z^2) and (0, fy/z, -fy y/z^2), the ratios x/z, y/z held near the frame.
    const double halfX = std::max(view.cx + 0.5, view.width - view.cx - 0.5) / view.fx;
    const double halfY = std::max(view.cy + 0.5, view.height - view.cy - 0.5) / view.fy;
    const double tx = std::clamp(p[0] / z, -kJacobianLimit * halfX, kJacobianLimit * halfX);
    const double ty = std::clamp(p[1] / z, -kJacobianLimit * halfY, kJacobianLimit * halfY);
    const double ju[3] = {view.fx / z, 0, -view.fx * tx / z};
    const double jv[3] = {0, view.fy / z, -view.fy * ty / z};
    // M = J R^T Q diag(s), so the covariance on screen is M M^T.
    double wu[3], wv[3]; // J R^T: the Jacobian's rows in world axes
    for (std::size_t k = 0; k < 3; ++k) {
        wu[k] = ju[0] * R[k][0] + ju[1] * R[k][1] + ju[2] * R[k][2];
        wv[k] = jv[0] * R[k][0] + jv[1] * R[k][1] + jv[2] * R[k][2];
    }
    double xx = 0, xy = 0, yy = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const double s = cloud.scale[i * 3 + axis];
        const double mu = (wu[0] * Q[0][axis] + wu[1] * Q[1][axis] + wu[2] * Q[2][axis]) * s;
        const double mv = (wv[0] * Q[0][axis] + wv[1] * Q[1][axis] + wv[2] * Q[2][axis]) * s;
        xx += mu * mu;
        xy += mu * mv;
        yy += mv * mv;
    }
    const double before = std::max(xx * yy - xy * xy, 0.0);
    Projected out;
    out.xx = xx + kFilterVariance;
    out.xy = xy;
    out.yy = yy + kFilterVariance;
    const double after = out.xx * out.yy - out.xy * out.xy;
    out.u = view.fx * p[0] / z + view.cx;
    out.v = view.fy * p[1] / z + view.cy;
    out.depth = z;
    if (!(after > 0) || !std::isfinite(after) || !std::isfinite(out.u) || !std::isfinite(out.v))
        return std::nullopt;
    out.opacity = opacity * std::sqrt(before / after);
    if (!(out.opacity >= kMinAlpha))
        return std::nullopt;
    return out;
}

namespace {

const char *const kCancelled = "The splat render was cancelled.";

// What one band of rows gives to the contribution of a splat that reaches it.
struct Tally {
    std::uint32_t index; // in the cloud
    float seen, inside;
};

// A drawn splat's place in the cloud and its whole alpha on screen (the integral of its alpha over the plane, not cut at the
// frame): kept beside `drawn`, and only for a render that asks for the contribution, so a plain render's Drawn is as small as it was.
struct Whole {
    std::uint32_t index;
    float full;
};

// render()'s work; `width` and `height` are within the limit. It may throw (memory).
Frame draw(const Cloud &cloud, const view3d::Source &source, const view3d::Camera &camera, int width, int height,
           const Options &options) {
    Frame frame;
    frame.width = std::max(width, 0);
    frame.height = std::max(height, 0);
    const std::size_t pixels = std::size_t(frame.width) * std::size_t(frame.height);
    frame.rgb.assign(pixels * 3, 0.0f);
    frame.alpha.assign(pixels, 0.0f);
    for (std::size_t p = 0; p < pixels; ++p)
        for (std::size_t c = 0; c < 3; ++c)
            frame.rgb[p * 3 + c] = unit(options.background[c]);
    const bool tracked = options.mask != nullptr;
    if (tracked && options.mask->size() != pixels) {
        frame.error = "The mask is not the size of the picture.";
        return frame;
    }
    if (pixels == 0 || !source.valid() || !cloud.whole() || cloud.count() == 0)
        return frame;
    const int threads = std::clamp(options.threads > 0 ? options.threads : int(std::thread::hardware_concurrency()), 1, 256);
    const auto cancelled = [&] { return options.cancelled && options.cancelled->load(std::memory_order_relaxed); };
    const view3d::Pose pose = view3d::pose(camera, source);
    const view3d::Intrinsics view = frameIntrinsics(camera, source, width, height);
    const double nearest = view3d::kNear * source.pivot, furthest = view3d::kFar * source.pivot;

    // Project, in chunks that keep the cloud's order.
    constexpr std::size_t kChunk = 8192;
    std::vector<std::vector<Drawn>> chunks((cloud.count() + kChunk - 1) / kChunk);
    std::vector<std::vector<Whole>> wholes(tracked ? chunks.size() : 0);
    parallel(threads, chunks.size(), [&](std::size_t chunk) {
        if (cancelled())
            return;
        const std::size_t end = std::min(cloud.count(), (chunk + 1) * kChunk);
        chunks[chunk].reserve(end - chunk * kChunk);
        if (tracked)
            wholes[chunk].reserve(end - chunk * kChunk);
        for (std::size_t i = chunk * kChunk; i < end; ++i) {
            const std::optional<Projected> s = project(cloud, i, pose, view, nearest, furthest);
            if (!s)
                continue;
            const double det = s->xx * s->yy - s->xy * s->xy;
            const double limit = 2 * std::log(s->opacity / kMinAlpha);
            // The ellipse d^T V^-1 d <= limit reaches sqrt(limit * variance) along each axis.
            const double reachX = std::sqrt(limit * s->xx), reachY = std::sqrt(limit * s->yy);
            const double left = std::ceil(s->u - reachX), right = std::floor(s->u + reachX);
            const double top = std::ceil(s->v - reachY), bottom = std::floor(s->v + reachY);
            if (!(right >= 0 && bottom >= 0 && left <= width - 1 && top <= height - 1 && left <= right && top <= bottom))
                continue;
            Drawn d;
            d.u = float(s->u);
            d.v = float(s->v);
            d.a = float(s->yy / det);
            d.b = float(-s->xy / det);
            d.c = float(s->xx / det);
            d.limit = float(limit);
            d.opacity = float(s->opacity);
            d.red = unit(cloud.colour[i * 3]);
            d.green = unit(cloud.colour[i * 3 + 1]);
            d.blue = unit(cloud.colour[i * 3 + 2]);
            d.depth = float(s->depth);
            d.left = int(std::max(left, 0.0));
            d.right = int(std::min(right, width - 1.0));
            d.top = int(std::max(top, 0.0));
            d.bottom = int(std::min(bottom, height - 1.0));
            // A splat so large or far off that its numbers do not fit a float is left out.
            if (!(d.a > 0 && d.c > 0 && std::isfinite(d.a) && std::isfinite(d.b) && std::isfinite(d.c) && std::isfinite(d.u)
                  && std::isfinite(d.v) && std::isfinite(d.limit)))
                continue;
            chunks[chunk].push_back(d);
            if (tracked)
                wholes[chunk].push_back({std::uint32_t(i), float(s->opacity * 2 * kPi * std::sqrt(det))});
        }
    });
    if (cancelled()) {
        frame.error = kCancelled;
        return frame;
    }
    std::vector<Drawn> drawn;
    std::vector<Whole> whole; // beside `drawn`, when asked for
    std::size_t total = 0;
    for (const auto &chunk : chunks)
        total += chunk.size();
    drawn.reserve(total);
    for (auto &chunk : chunks) {
        drawn.insert(drawn.end(), chunk.begin(), chunk.end());
        std::vector<Drawn>().swap(chunk);
    }
    if (tracked) {
        whole.reserve(total);
        for (auto &chunk : wholes) {
            whole.insert(whole.end(), chunk.begin(), chunk.end());
            std::vector<Whole>().swap(chunk);
        }
    }

    // Front to back; then each band of rows gets the splats that reach it, as places in that order.
    std::vector<std::pair<float, std::uint32_t>> order(drawn.size());
    for (std::size_t i = 0; i < drawn.size(); ++i)
        order[i] = {drawn[i].depth, std::uint32_t(i)};
    std::sort(order.begin(), order.end());
    std::vector<std::vector<std::uint32_t>> bands(std::size_t((height + kBandRows - 1) / kBandRows));
    std::vector<std::uint32_t> tall; // those reaching more than kListedBands, for every band to read
    for (std::size_t k = 0; k < order.size(); ++k) {
        const Drawn &s = drawn[order[k].second];
        const int from = s.top / kBandRows, to = s.bottom / kBandRows;
        if (to - from >= kListedBands)
            tall.push_back(std::uint32_t(k));
        else
            for (int band = from; band <= to; ++band)
                bands[std::size_t(band)].push_back(std::uint32_t(k));
    }

    std::atomic<bool> tooMuch{false};
    std::vector<std::vector<Tally>> tallies(tracked ? bands.size() : 0); // per band, so that what is added up is the same for any thread count
    parallel(threads, bands.size(), [&](std::size_t band) {
        const int first = int(band) * kBandRows, last = std::min(first + kBandRows, height) - 1;
        std::vector<float> left(std::size_t(width) * kBandRows, 1.0f); // what still shows through each pixel
        std::vector<float> sum(std::size_t(width) * kBandRows * 3, 0.0f);
        std::size_t open = std::size_t(width) * std::size_t(last - first + 1); // pixels not yet opaque
        const std::uint64_t most = std::uint64_t(std::max(options.workPerPixel, 0)) * std::uint64_t(std::max(width, 256)) * kBandRows;
        std::uint64_t work = 0;
        const std::vector<std::uint32_t> &own = bands[band];
        std::size_t o = 0, t = 0;
        // The band's own list and the tall one, merged back into depth order, until nothing more can show.
        for (std::size_t step = 0; open > 0 && (o < own.size() || t < tall.size()); ++step) {
            if (step % 256 == 0 && (cancelled() || tooMuch.load(std::memory_order_relaxed)))
                return;
            const std::uint32_t k = t >= tall.size() || (o < own.size() && own[o] < tall[t]) ? own[o++] : tall[t++];
            const Drawn &s = drawn[order[k].second];
            double seen = 0, inside = 0;
            for (int y = std::max(s.top, first); y <= std::min(s.bottom, last); ++y) {
                ++work;
                // The row's part of the ellipse: a dx^2 + 2 b dy dx + c dy^2 - limit <= 0.
                const float dy = float(y) - s.v;
                const float half = s.b * dy;
                const float under = half * half - s.a * (s.c * dy * dy - s.limit);
                if (!(under >= 0))
                    continue;
                const double root = std::sqrt(double(under));
                const double low = std::ceil(double(s.u) + (-double(half) - root) / double(s.a));
                const double high = std::floor(double(s.u) + (-double(half) + root) / double(s.a));
                if (!std::isfinite(low) || !std::isfinite(high))
                    continue;
                const int from = int(std::clamp(low, double(s.left), s.right + 1.0));
                const int to = int(std::clamp(high, s.left - 1.0, double(s.right)));
                work += std::uint64_t(std::max(to - from + 1, 0));
                const std::size_t row = std::size_t(y - first) * std::size_t(width);
                for (int x = from; x <= to; ++x) {
                    const std::size_t p = row + std::size_t(x);
                    if (left[p] < float(kOpaque))
                        continue;
                    const float dx = float(x) - s.u;
                    const float m = s.a * dx * dx + 2 * half * dx + s.c * dy * dy;
                    const float alpha = std::min(s.opacity * std::exp(-0.5f * m), float(kMaxAlpha));
                    if (!(alpha >= float(kMinAlpha)))
                        continue;
                    const float weight = alpha * left[p];
                    if (tracked) {
                        const float in = (*options.mask)[std::size_t(y) * std::size_t(width) + std::size_t(x)];
                        seen += weight;
                        inside += double(weight) * in;
                    }
                    sum[p * 3] += s.red * weight;
                    sum[p * 3 + 1] += s.green * weight;
                    sum[p * 3 + 2] += s.blue * weight;
                    left[p] -= weight;
                    if (left[p] < float(kOpaque))
                        --open;
                }
            }
            if (tracked && seen > 0)
                tallies[band].push_back({whole[order[k].second].index, float(seen), float(inside)});
            if (work > most) {
                tooMuch.store(true);
                return;
            }
        }
        for (int y = first; y <= last; ++y)
            for (int x = 0; x < width; ++x) {
                const std::size_t p = std::size_t(y - first) * std::size_t(width) + std::size_t(x);
                const std::size_t out = std::size_t(y) * std::size_t(width) + std::size_t(x);
                frame.alpha[out] = unit(1.0f - left[p]);
                for (std::size_t c = 0; c < 3; ++c)
                    frame.rgb[out * 3 + c] = unit(sum[p * 3 + c] + unit(options.background[c]) * left[p]);
            }
    });
    if (cancelled())
        frame.error = kCancelled;
    else if (tooMuch.load())
        frame.error = "The splat is too heavy to render: too many large, faint Gaussians cover the picture.";
    else if (tracked) {
        // The bands in their order, so that the sums are the same whatever thread drew which band.
        std::vector<double> seen(cloud.count(), 0.0), inside(cloud.count(), 0.0);
        for (const std::vector<Tally> &band : tallies)
            for (const Tally &t : band) {
                seen[t.index] += t.seen;
                inside[t.index] += t.inside;
            }
        frame.contribution.seen.assign(seen.begin(), seen.end());
        frame.contribution.inside.assign(inside.begin(), inside.end());
        frame.contribution.full.assign(cloud.count(), 0.0f);
        for (const Whole &w : whole)
            frame.contribution.full[w.index] = w.full;
    }
    return frame;
}

} // namespace

view3d::Intrinsics frameIntrinsics(const view3d::Camera &camera, const view3d::Source &source, int width, int height) {
    const view3d::Intrinsics own = view3d::intrinsics(camera, source);
    const double scaleX = double(width) / source.width, scaleY = double(height) / source.height;
    return {width, height, own.fx * scaleX, own.fy * scaleY, (own.cx + 0.5) * scaleX - 0.5, (own.cy + 0.5) * scaleY - 0.5};
}

Frame render(const Cloud &cloud, const view3d::Source &source, const view3d::Camera &camera, int width, int height,
             const Options &options) {
    Frame frame;
    try {
        if (width > view3d::kMaxViewSide || height > view3d::kMaxViewSide)
            frame.error = "A splat render is at most " + std::to_string(view3d::kMaxViewSide) + " pixels a side.";
        else
            frame = draw(cloud, source, camera, width, height, options);
    } catch (const std::exception &) { // memory
        frame = Frame{};
        frame.error = "Not enough memory to render the splat.";
    }
    if (!frame.error.empty()) {
        std::vector<float>().swap(frame.rgb);
        std::vector<float>().swap(frame.alpha);
        frame.contribution = {};
    }
    return frame;
}

double uprightTurn(double yawDegrees) { return (180.0 - yawDegrees) * 3.14159265358979323846 / 180.0; }

Cloud upright(const Cloud &saved, double yawDegrees, double distance) {
    Cloud out = saved;
    if (!saved.whole())
        return out;
    // A turn about y by 180 - yaw degrees: x' = x cos t + z sin t, z' = -x sin t + z cos t.
    const double t = uprightTurn(yawDegrees);
    const double c = std::cos(t), s = std::sin(t);
    const double hw = std::cos(t / 2), hy = std::sin(t / 2); // the same turn as a quaternion (hw, 0, hy, 0)
    for (std::size_t i = 0; i < saved.count(); ++i) {
        const double x = saved.xyz[i * 3], z = saved.xyz[i * 3 + 2];
        out.xyz[i * 3] = float(c * x + s * z);
        out.xyz[i * 3 + 2] = float(-s * x + c * z + distance);
        const double w = saved.rotation[i * 4], qx = saved.rotation[i * 4 + 1], qy = saved.rotation[i * 4 + 2],
                     qz = saved.rotation[i * 4 + 3];
        out.rotation[i * 4] = float(hw * w - hy * qy);
        out.rotation[i * 4 + 1] = float(hw * qx + hy * qz);
        out.rotation[i * 4 + 2] = float(hw * qy + hy * w);
        out.rotation[i * 4 + 3] = float(hw * qz - hy * qx);
    }
    return out;
}

namespace {
constexpr float kHighlight[3] = {1.0f, 0.1f, 0.9f}; // what a selected Gaussian is tinted towards
constexpr float kTint = 0.75f;                      // ... at most this far
} // namespace

void tintRegion(Cloud &cloud) {
    if (!cloud.whole() || cloud.region.empty())
        return;
    for (std::size_t i = 0; i < cloud.count(); ++i)
        for (std::size_t c = 0; c < 3; ++c)
            cloud.colour[i * 3 + c] += (kHighlight[c] - cloud.colour[i * 3 + c]) * kTint * cloud.region[i];
}

} // namespace fugue::splats
