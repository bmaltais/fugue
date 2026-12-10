#include "canvas/splat_data.h"

#include <QObject>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <new>

namespace fugue {

namespace {

constexpr double kPi = 3.14159265358979323846;
// A deviation over this many pivot depths is not a thing in the scene, and its square would not fit the shader's floats.
constexpr double kLargestScale = 1e4;

double number(const QVariantMap &map, const char *name, double otherwise) {
    bool ok = false;
    const double value = map.value(QLatin1String(name)).toDouble(&ok);
    return ok && std::isfinite(value) ? value : otherwise;
}

} // namespace

bool SplatSpec::valid() const {
    return !file.isEmpty() && source.valid() && source.width <= 1 << 16 && source.height <= 1 << 16 && std::isfinite(source.pivot);
}

SplatSpec splatSpec(const QVariantMap &map) {
    SplatSpec spec;
    spec.file = map.value(QStringLiteral("file")).toString();
    spec.yaw = number(map, "yaw", 0);
    view3d::Source &s = spec.source;
    s.width = int(std::clamp(number(map, "width", 0), 0.0, 1e6));
    s.height = int(std::clamp(number(map, "height", 0), 0.0, 1e6));
    s.fx = number(map, "fx", 0);
    s.fy = number(map, "fy", s.fx);
    s.cx = number(map, "cx", (s.width - 1) / 2.0);
    s.cy = number(map, "cy", (s.height - 1) / 2.0);
    s.pivot = number(map, "distance", 0);
    s.pitch = std::clamp(number(map, "pitch", 0), -90.0, 90.0);
    return spec;
}

namespace {

void fill(SplatData &out, const splats::Cloud &cloud) {
    const std::size_t count = cloud.count();
    const double largest = kLargestScale * out.source.pivot;
    constexpr std::size_t kRowFloats = std::size_t(kSplatRow) * 4 * kSplatTexels;
    const auto rows = [](std::size_t n) { return (n + kSplatRow - 1) / kSplatRow; };
    out.texels.reserve(rows(count) * kRowFloats); // at once: no second copy of it is ever made
    out.reach.reserve(count * 2);
    for (std::size_t i = 0; i < count; ++i) {
        const float *at = &cloud.xyz[i * 3], *q = &cloud.rotation[i * 4];
        std::array<float, 3> s{cloud.scale[i * 3], cloud.scale[i * 3 + 1], cloud.scale[i * 3 + 2]};
        const double w = q[0], x = q[1], y = q[2], z = q[3];
        // What project() never draws, and numbers the shader's floats cannot hold.
        if (!(cloud.opacity[i] >= splats::kMinAlpha) || !(w * w + x * x + y * y + z * z > 0.5)
            || !std::isfinite(at[0]) || !std::isfinite(at[1]) || !std::isfinite(at[2])
            || !(s[0] >= 0 && s[0] <= largest && s[1] >= 0 && s[1] <= largest && s[2] >= 0 && s[2] <= largest))
            continue;
        const double Q[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                                {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                                {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}};
        out.texels.insert(out.texels.end(), {at[0], at[1], at[2], std::min(cloud.opacity[i], 1.0f)});
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const float c = cloud.colour[i * 3 + axis];
            out.texels.insert(out.texels.end(), {float(Q[0][axis] * s[axis]), float(Q[1][axis] * s[axis]), float(Q[2][axis] * s[axis]),
                                                 c > 0 ? std::min(c, 1.0f) : 0.0f});
        }
        std::sort(s.begin(), s.end());
        out.reach.insert(out.reach.end(), {s[2], s[1]});
    }
    out.texels.resize(rows(out.count()) * kRowFloats, 0.0f);
}

} // namespace

std::shared_ptr<SplatData> loadSplat(const SplatSpec &spec, std::uint64_t most) {
    auto out = std::make_shared<SplatData>();
    if (!spec.valid()) {
        out->error = QObject::tr("The splat has no camera to see it from.");
        return out;
    }
    out->source = spec.source;
    try {
        std::string error;
        splats::Cloud cloud = splats::read(spec.file.toStdString(), &error, most);
        if (!error.empty()) {
            out->error = QString::fromStdString(error);
            return out;
        }
        cloud = splats::upright(cloud, spec.yaw, spec.source.pivot);
        splats::tintRegion(cloud); // a selection (Select Splat Region's region output) shows tinted
        fill(*out, cloud);
    } catch (const std::bad_alloc &) {
        out = std::make_shared<SplatData>();
        out->error = QObject::tr("Not enough memory to show the splat.");
    }
    return out;
}

std::shared_ptr<SplatOrder> sortSplats(const SplatData &data, const view3d::Camera &camera, const view3d::Source &source, int width,
                                       int height, int workPerPixel) {
    auto out = std::make_shared<SplatOrder>();
    const std::size_t count = data.count();
    if (count == 0 || !source.valid() || width <= 0 || height <= 0)
        return out;
    const view3d::Pose pose = view3d::pose(camera, source);
    const view3d::Intrinsics view = splats::frameIntrinsics(camera, source, width, height);
    const double nearest = view3d::kNear * source.pivot, furthest = view3d::kFar * source.pivot;
    const auto &R = pose.rotation;
    const double pixels = double(width) * height;

    // The depth of each centre as the processor render keeps it (a float), turned into bits that order as it does; and
    // the pixels it can cover.
    struct Item {
        std::uint32_t key, index;
    };
    std::vector<Item> items(count), spare(count);
    std::vector<float> area(count, 0.0f);
    for (std::size_t i = 0; i < count; ++i) {
        const float *t = &data.texels[i * 4 * kSplatTexels];
        const double d[3] = {t[0] - pose.centre[0], t[1] - pose.centre[1], t[2] - pose.centre[2]};
        const double z = R[0][2] * d[0] + R[1][2] * d[1] + R[2][2] * d[2];
        const float depth = float(z);
        std::uint32_t bits = 0;
        std::memcpy(&bits, &depth, 4);
        items[i] = {bits & 0x80000000u ? ~bits : bits | 0x80000000u, std::uint32_t(i)};
        if (!(z > nearest && z < furthest))
            continue;
        const double u = view.fx * (R[0][0] * d[0] + R[1][0] * d[1] + R[2][0] * d[2]) / z + view.cx;
        const double v = view.fy * (R[0][1] * d[0] + R[1][1] * d[1] + R[2][1] * d[2]) / z + view.cy;
        const double a = view.fx * data.reach[i * 2] / z, b = view.fy * data.reach[i * 2 + 1] / z;
        const double limit = 2 * std::log(std::max(double(t[3]) / splats::kMinAlpha, 1.0));
        const double reach = std::sqrt(limit * (a * a + splats::kFilterVariance));
        if (u < -reach || v < -reach || u > width + reach || v > height + reach)
            continue; // off the picture: the GPU clips it
        area[i] = float(std::min(pixels, kPi * limit * std::sqrt((a * a + splats::kFilterVariance) * (b * b + splats::kFilterVariance))));
    }

    // A stable radix sort, nearest first: equal depths keep the cloud's order, as the processor render's sort does.
    constexpr int kBits = 11, kBuckets = 1 << kBits;
    std::vector<std::uint32_t> places(kBuckets);
    for (int shift = 0; shift < 32; shift += kBits) {
        std::fill(places.begin(), places.end(), 0u);
        for (const Item &item : items)
            ++places[(item.key >> shift) & (kBuckets - 1)];
        std::uint32_t next = 0;
        for (std::uint32_t &place : places) {
            const std::uint32_t here = place;
            place = next;
            next += here;
        }
        for (const Item &item : items)
            spare[places[(item.key >> shift) & (kBuckets - 1)]++] = item;
        items.swap(spare);
    }

    // From the front, as many as the work allows; they are blended from the back.
    const double most = double(workPerPixel) * std::max(pixels, 256.0 * 256.0);
    double work = 0;
    std::size_t kept = 0;
    for (; kept < count; ++kept) {
        const double next = work + area[items[kept].index];
        if (next > most) {
            out->partial = true;
            break;
        }
        work = next;
    }
    out->work = work / pixels;
    out->indices.resize(kept);
    for (std::size_t k = 0; k < kept; ++k)
        out->indices[k] = float(items[kept - 1 - k].index);
    return out;
}

} // namespace fugue
