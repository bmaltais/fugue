#include "engine/view_render.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace fugue::view3d {

namespace {

// The largest square a point is drawn as, in the frame's pixels: the viewport's (point_cloud_item.cpp kMaxPointSize).
constexpr double kMaxPointSize = 64;

// One level of the push-pull pyramid: premultiplied colour (3 a pixel) and weight (0..1).
struct Level {
    int width = 0;
    int height = 0;
    std::vector<float> colour;
    std::vector<float> weight;
};

// `in` (`channels` a pixel) resized to `width` x `height`, bilinear with pixel centres aligned and the edges held
// (what Pillow's BILINEAR does when it enlarges, which the numpy version used).
std::vector<float> enlarged(const std::vector<float> &in, int inWidth, int inHeight, int channels, int width, int height) {
    std::vector<float> out(std::size_t(width) * height * channels);
    const auto taps = [](int to, int from, std::vector<int> &first, std::vector<float> &t) {
        first.resize(std::size_t(to));
        t.resize(std::size_t(to));
        for (int i = 0; i < to; ++i) {
            const double at = std::clamp((i + 0.5) * from / to - 0.5, 0.0, double(from - 1));
            first[std::size_t(i)] = std::min(int(std::floor(at)), from - 1);
            t[std::size_t(i)] = float(at - first[std::size_t(i)]);
        }
    };
    std::vector<int> x0, y0;
    std::vector<float> tx, ty;
    taps(width, inWidth, x0, tx);
    taps(height, inHeight, y0, ty);
    for (int y = 0; y < height; ++y) {
        const int ya = y0[std::size_t(y)], yb = std::min(ya + 1, inHeight - 1);
        const float fy = ty[std::size_t(y)];
        for (int x = 0; x < width; ++x) {
            const int xa = x0[std::size_t(x)], xb = std::min(xa + 1, inWidth - 1);
            const float fx = tx[std::size_t(x)];
            for (int c = 0; c < channels; ++c) {
                const auto at = [&](int px, int py) { return in[(std::size_t(py) * inWidth + px) * channels + c]; };
                const float top = at(xa, ya) * (1 - fx) + at(xb, ya) * fx;
                const float bottom = at(xa, yb) * (1 - fx) + at(xb, yb) * fx;
                out[(std::size_t(y) * width + x) * channels + c] = top * (1 - fy) + bottom * fy;
            }
        }
    }
    return out;
}

// The squared distance transform of one line (Felzenszwalb and Huttenlocher): `f` in, the result over it.
void distanceLine(std::vector<float> &f, std::vector<float> &d, std::vector<int> &v, std::vector<float> &z, int n) {
    const auto meet = [&](int q, int p) { // where the parabolas of q and p cross
        return ((f[std::size_t(q)] + float(q) * q) - (f[std::size_t(p)] + float(p) * p)) / (2.0f * float(q - p));
    };
    int k = 0;
    v[0] = 0;
    z[0] = -std::numeric_limits<float>::infinity();
    z[1] = std::numeric_limits<float>::infinity();
    for (int q = 1; q < n; ++q) {
        float s = meet(q, v[std::size_t(k)]);
        while (s <= z[std::size_t(k)]) { // z[0] is minus infinity, so this stops at k = 0
            --k;
            s = meet(q, v[std::size_t(k)]);
        }
        ++k;
        v[std::size_t(k)] = q;
        z[std::size_t(k)] = s;
        z[std::size_t(k) + 1] = std::numeric_limits<float>::infinity();
    }
    k = 0;
    for (int q = 0; q < n; ++q) {
        while (z[std::size_t(k) + 1] < q)
            ++k;
        const int p = v[std::size_t(k)];
        d[std::size_t(q)] = float(q - p) * (q - p) + f[std::size_t(p)];
    }
}

} // namespace

Frame render(const points::Cloud &cloud, const Camera &camera, int width, int height) {
    Frame frame;
    frame.width = std::max(width, 0);
    frame.height = std::max(height, 0);
    const std::size_t pixels = std::size_t(frame.width) * frame.height;
    frame.rgb.assign(pixels * 3, 0.0f);
    frame.blank.assign(pixels, 1);
    const Source &source = cloud.source;
    if (pixels == 0 || !source.valid())
        return frame;
    const Pose at = pose(camera, source);
    const Intrinsics view = intrinsics(camera, source);
    const double scaleX = double(width) / source.width, scaleY = double(height) / source.height;
    const double nearest = kNear * source.pivot, furthest = kFar * source.pivot;
    std::vector<float> depth(pixels, std::numeric_limits<float>::infinity());
    const bool rated = cloud.confidence.size() == cloud.count();
    for (std::size_t i = 0; i < cloud.count(); ++i) {
        if (rated && !(cloud.confidence[i] > 0))
            continue;
        const Vec3 point{cloud.xyz[i * 3], cloud.xyz[i * 3 + 1], cloud.xyz[i * 3 + 2]};
        const std::optional<Projected> seen = project(at, view, point);
        if (!seen || !(seen->z > nearest) || !(seen->z < furthest))
            continue;
        // The photo's pixel (u, v) in the frame's pixels, centres on whole numbers in both.
        const double x = (seen->u + 0.5) * scaleX - 0.5, y = (seen->v + 0.5) * scaleY - 0.5;
        const double size = std::clamp(pointSize(camera, source, point[2], seen->z, width) * kPointScale, 1.0, kMaxPointSize);
        if (!std::isfinite(x) || !std::isfinite(y) || x + size < 0 || y + size < 0 || x - size > width || y - size > height)
            continue;
        // The pixels whose centres the square [x - size/2, x + size/2) covers, as the GPU rasterizes a point.
        const int left = std::max(int(std::ceil(x - size / 2)), 0), right = std::min(int(std::ceil(x + size / 2)) - 1, width - 1);
        const int top = std::max(int(std::ceil(y - size / 2)), 0), bottom = std::min(int(std::ceil(y + size / 2)) - 1, height - 1);
        const float z = float(seen->z);
        const float r = cloud.rgb[i * 3] / 255.0f, g = cloud.rgb[i * 3 + 1] / 255.0f, b = cloud.rgb[i * 3 + 2] / 255.0f;
        for (int py = top; py <= bottom; ++py)
            for (int px = left; px <= right; ++px) {
                const std::size_t p = std::size_t(py) * width + px;
                if (!(z < depth[p]))
                    continue;
                depth[p] = z;
                frame.rgb[p * 3] = r;
                frame.rgb[p * 3 + 1] = g;
                frame.rgb[p * 3 + 2] = b;
                frame.blank[p] = 0;
            }
    }
    return frame;
}

std::vector<std::uint8_t> grown(const std::vector<std::uint8_t> &mask, int width, int height, int radius) {
    std::vector<std::uint8_t> out(mask.size());
    for (std::size_t i = 0; i < mask.size(); ++i)
        out[i] = mask[i] ? 1 : 0;
    if (radius <= 0 || width <= 0 || height <= 0)
        return out;
    // A square is a row then a column: each pass marks a pixel within `radius` of a marked one, counting along the line.
    std::vector<std::uint8_t> across(out.size());
    for (int y = 0; y < height; ++y) {
        const std::uint8_t *row = out.data() + std::size_t(y) * width;
        int last = -radius - 1; // the last marked pixel to the left
        for (int x = 0; x < width; ++x) {
            if (row[x])
                last = x;
            across[std::size_t(y) * width + x] = x - last <= radius;
        }
        last = width + radius + 1;
        for (int x = width - 1; x >= 0; --x) {
            if (row[x])
                last = x;
            across[std::size_t(y) * width + x] |= last - x <= radius;
        }
    }
    for (int x = 0; x < width; ++x) {
        int last = -radius - 1;
        for (int y = 0; y < height; ++y) {
            if (across[std::size_t(y) * width + x])
                last = y;
            out[std::size_t(y) * width + x] = y - last <= radius;
        }
        last = height + radius + 1;
        for (int y = height - 1; y >= 0; --y) {
            if (across[std::size_t(y) * width + x])
                last = y;
            out[std::size_t(y) * width + x] |= last - y <= radius;
        }
    }
    return out;
}

void fillCracks(Frame &frame, int radius) {
    const int width = frame.width, height = frame.height;
    const std::size_t pixels = std::size_t(std::max(width, 0)) * std::max(height, 0);
    if (pixels == 0 || radius <= 0)
        return;
    // The wide blank areas: what an opening (shrunk by `radius`, grown back) keeps of them.
    std::vector<std::uint8_t> filled(pixels);
    for (std::size_t i = 0; i < pixels; ++i)
        filled[i] = frame.blank[i] ? 0 : 1;
    std::vector<std::uint8_t> core = grown(filled, width, height, radius);
    for (auto &c : core)
        c = c ? 0 : 1;
    const std::vector<std::uint8_t> wide = grown(core, width, height, radius);
    std::vector<std::uint8_t> crack(pixels);
    bool any = false;
    for (std::size_t i = 0; i < pixels; ++i) {
        crack[i] = frame.blank[i] && !wide[i];
        any = any || crack[i];
    }
    // The cracks filled from their filled neighbours (8 around), a ring at a time; a crack is at most 2 * radius wide.
    std::vector<float> sum(pixels * 3);
    std::vector<int> count(pixels);
    for (int ring = 0; any && ring < 2 * radius + 2; ++ring) {
        std::fill(sum.begin(), sum.end(), 0.0f);
        std::fill(count.begin(), count.end(), 0);
        any = false;
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const std::size_t p = std::size_t(y) * width + x;
                if (!crack[p])
                    continue;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx, ny = y + dy;
                        if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= width || ny >= height)
                            continue;
                        const std::size_t n = std::size_t(ny) * width + nx;
                        if (frame.blank[n])
                            continue;
                        for (int c = 0; c < 3; ++c)
                            sum[p * 3 + std::size_t(c)] += frame.rgb[n * 3 + std::size_t(c)];
                        ++count[p];
                    }
            }
        for (std::size_t p = 0; p < pixels; ++p) {
            if (!crack[p])
                continue;
            if (count[p] == 0) {
                any = true;
                continue;
            }
            for (int c = 0; c < 3; ++c)
                frame.rgb[p * 3 + std::size_t(c)] = sum[p * 3 + std::size_t(c)] / float(count[p]);
            frame.blank[p] = 0;
            crack[p] = 0;
        }
    }
}

std::vector<float> distanceToFilled(const std::vector<std::uint8_t> &blank, int width, int height) {
    const std::size_t pixels = std::size_t(std::max(width, 0)) * std::max(height, 0);
    if (pixels == 0)
        return {};
    if (std::all_of(blank.begin(), blank.end(), [](std::uint8_t b) { return b != 0; }))
        return std::vector<float>(pixels, 1e4f);
    const float far = 1e20f;
    std::vector<float> squared(pixels);
    for (std::size_t i = 0; i < pixels; ++i)
        squared[i] = blank[i] ? far : 0.0f;
    const int longest = std::max(width, height);
    std::vector<float> f(static_cast<std::size_t>(longest)), d(static_cast<std::size_t>(longest)), z(static_cast<std::size_t>(longest) + 1);
    std::vector<int> v(static_cast<std::size_t>(longest));
    for (int x = 0; x < width; ++x) { // down each column, then along each row
        for (int y = 0; y < height; ++y)
            f[std::size_t(y)] = squared[std::size_t(y) * width + x];
        distanceLine(f, d, v, z, height);
        for (int y = 0; y < height; ++y)
            squared[std::size_t(y) * width + x] = d[std::size_t(y)];
    }
    for (int y = 0; y < height; ++y) {
        float *row = squared.data() + std::size_t(y) * width;
        std::copy(row, row + width, f.begin());
        distanceLine(f, d, v, z, width);
        std::copy(d.begin(), d.begin() + width, row);
    }
    std::vector<float> out(pixels);
    for (std::size_t i = 0; i < pixels; ++i)
        out[i] = std::sqrt(squared[i]);
    return out;
}

std::vector<float> pushPull(const Frame &frame, int levels) {
    std::vector<Level> pyramid(1);
    Level &base = pyramid.front();
    base.width = frame.width;
    base.height = frame.height;
    const std::size_t pixels = std::size_t(frame.width) * frame.height;
    base.colour.resize(pixels * 3);
    base.weight.resize(pixels);
    for (std::size_t i = 0; i < pixels; ++i) {
        const float w = frame.blank[i] ? 0.0f : 1.0f;
        base.weight[i] = w;
        for (int c = 0; c < 3; ++c)
            base.colour[i * 3 + std::size_t(c)] = frame.rgb[i * 3 + std::size_t(c)] * w;
    }
    if (pixels == 0)
        return {};
    // Push: each level the weighted mean of the 2 x 2 blocks of the one below (an odd edge padded with nothing), its
    // weight their total weight held at 1, and its colour kept times that weight.
    for (int l = 1; l < levels; ++l) {
        const Level &below = pyramid.back();
        if (std::min(below.width, below.height) < 2)
            break;
        Level up;
        up.width = (below.width + 1) / 2;
        up.height = (below.height + 1) / 2;
        up.colour.assign(std::size_t(up.width) * up.height * 3, 0.0f);
        up.weight.assign(std::size_t(up.width) * up.height, 0.0f);
        for (int y = 0; y < up.height; ++y)
            for (int x = 0; x < up.width; ++x) {
                float total = 0, sum[3] = {0, 0, 0};
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx) {
                        const int bx = 2 * x + dx, by = 2 * y + dy;
                        if (bx >= below.width || by >= below.height)
                            continue;
                        const std::size_t b = std::size_t(by) * below.width + bx;
                        total += below.weight[b];
                        for (int c = 0; c < 3; ++c)
                            sum[c] += below.colour[b * 3 + std::size_t(c)];
                    }
                const std::size_t u = std::size_t(y) * up.width + x;
                const float held = std::min(total, 1.0f);
                up.weight[u] = held;
                for (int c = 0; c < 3; ++c)
                    up.colour[u * 3 + std::size_t(c)] = sum[c] / std::max(total, 1e-6f) * held;
            }
        pyramid.push_back(std::move(up));
    }
    // Pull: the coarsest level's mean colour, then down a level at a time, each level's gaps filled from the one above
    // in proportion to what it lacks. The pulled colour and its weight travel together (4 channels).
    const Level &top = pyramid.back();
    int width = top.width, height = top.height;
    std::vector<float> pulled(std::size_t(width) * height * 4);
    for (std::size_t i = 0; i < std::size_t(width) * height; ++i) {
        for (int c = 0; c < 3; ++c)
            pulled[i * 4 + std::size_t(c)] = top.colour[i * 3 + std::size_t(c)] / std::max(top.weight[i], 1e-6f);
        pulled[i * 4 + 3] = top.weight[i];
    }
    for (int l = int(pyramid.size()) - 2; l >= 0; --l) {
        const Level &level = pyramid[std::size_t(l)];
        // Enlarged premultiplied, so a coarse pixel with nothing in it (weight 0, colour 0) does not darken its neighbours'
        // colours on the way down (the numpy version enlarged the colour alone and did).
        for (std::size_t i = 0; i < std::size_t(width) * height; ++i)
            for (int c = 0; c < 3; ++c)
                pulled[i * 4 + std::size_t(c)] *= pulled[i * 4 + 3];
        std::vector<float> under = enlarged(pulled, width, height, 4, level.width, level.height);
        for (std::size_t i = 0; i < std::size_t(level.width) * level.height; ++i)
            for (int c = 0; c < 3; ++c)
                under[i * 4 + std::size_t(c)] /= std::max(under[i * 4 + 3], 1e-6f);
        width = level.width;
        height = level.height;
        pulled.assign(std::size_t(width) * height * 4, 0.0f);
        for (std::size_t i = 0; i < std::size_t(width) * height; ++i) {
            const float w = level.weight[i], uw = under[i * 4 + 3];
            const float total = w + (1 - w) * uw;
            for (int c = 0; c < 3; ++c)
                pulled[i * 4 + std::size_t(c)] =
                    (level.colour[i * 3 + std::size_t(c)] + under[i * 4 + std::size_t(c)] * uw * (1 - w)) / std::max(total, 1e-6f);
            pulled[i * 4 + 3] = total;
        }
    }
    std::vector<float> out(pixels * 3);
    for (std::size_t i = 0; i < pixels; ++i)
        for (int c = 0; c < 3; ++c)
            out[i * 3 + std::size_t(c)] = pulled[i * 4 + std::size_t(c)];
    return out;
}

void smoothBlanks(Frame &frame, double sigma) {
    const std::size_t pixels = std::size_t(frame.width) * frame.height;
    if (pixels == 0 || std::all_of(frame.blank.begin(), frame.blank.end(), [](std::uint8_t b) { return b != 0; }))
        return; // nothing to spread: black stays black
    const std::vector<float> filled = pushPull(frame);
    const std::vector<float> distance = distanceToFilled(frame.blank, frame.width, frame.height);
    const double s = std::max(sigma, 1e-6);
    for (std::size_t i = 0; i < pixels; ++i) {
        if (!frame.blank[i])
            continue;
        const float fade = float(std::exp(-(distance[i] / s) * (distance[i] / s)));
        for (int c = 0; c < 3; ++c)
            frame.rgb[i * 3 + std::size_t(c)] = filled[i * 3 + std::size_t(c)] * fade;
    }
}

} // namespace fugue::view3d
