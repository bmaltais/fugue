#include "nodes/detail_ops.h"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace fugue::nodes {

std::optional<std::vector<Corners>> parseBoxes(const std::string &text, std::string *problem) {
    std::vector<Corners> boxes;
    std::istringstream lines(text);
    std::string line;
    int number = 0;
    while (std::getline(lines, line)) {
        ++number;
        if (line.find_first_not_of(" \t\r\v\f") == std::string::npos) // only a blank line is skipped
            continue;
        std::istringstream words(line);
        double v[4];
        std::string rest;
        if (!(words >> v[0] >> v[1] >> v[2] >> v[3]) || (words >> rest) || !std::isfinite(v[0] + v[1] + v[2] + v[3]) ||
            !std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2]) || !std::isfinite(v[3])) {
            if (problem)
                *problem = "line " + std::to_string(number) + " is not four finite numbers (x1 y1 x2 y2)";
            return std::nullopt;
        }
        boxes.push_back({v[0], v[1], v[2], v[3]});
    }
    return boxes;
}

namespace {
// Far outside any picture: a value this large is held here before it is rounded or added to.
constexpr double kFar = 1e9;
double held(double v) { return std::clamp(v, -kFar, kFar); }
} // namespace

std::vector<std::string> boxLines(const std::string &text) {
    std::vector<std::string> lines;
    std::istringstream stream(text);
    std::string line;
    constexpr const char *white = " \t\r\v\f";
    while (std::getline(stream, line)) {
        const size_t first = line.find_first_not_of(white);
        if (first != std::string::npos)
            lines.push_back(line.substr(first, line.find_last_not_of(white) - first + 1));
    }
    return lines;
}

std::optional<KeptBoxes> keepBoxes(const std::string &text, const Pixels &mask, double overlap, int most, std::string *problem) {
    const std::optional<std::vector<Corners>> boxes = parseBoxes(text, problem);
    if (!boxes)
        return std::nullopt;
    KeptBoxes kept;
    if (boxes->empty() || mask.width <= 0 || mask.height <= 0)
        return kept;
    // The white inside any rectangle in four reads: sums[y][x] counts the white pixels above and left of (x, y).
    const size_t stride = size_t(mask.width) + 1;
    std::vector<std::uint32_t> sums(stride * (size_t(mask.height) + 1), 0);
    for (int y = 0; y < mask.height; ++y) {
        std::uint32_t row = 0;
        for (int x = 0; x < mask.width; ++x) {
            row += mask.at(x, y, 0) >= 0.5f ? 1u : 0u;
            sums[size_t(y + 1) * stride + size_t(x + 1)] = sums[size_t(y) * stride + size_t(x + 1)] + row;
        }
    }
    const double whole = sums.back();
    const std::vector<std::string> lines = boxLines(text);
    const auto cut = [](double v, int limit) { return int(std::clamp<long long>(std::llround(held(v)), 0, limit)); };
    struct Passed {
        size_t line;
        int left, top, right, bottom;
        double area, inside; // of the box, and of the white in it
    };
    std::vector<Passed> passed;
    for (size_t i = 0; i < boxes->size() && whole > 0 && passed.size() < kMaxKeptBoxes; ++i) {
        const Corners &box = (*boxes)[i];
        const int left = cut(std::min(box.x1, box.x2), mask.width), right = cut(std::max(box.x1, box.x2), mask.width);
        const int top = cut(std::min(box.y1, box.y2), mask.height), bottom = cut(std::max(box.y1, box.y2), mask.height);
        const auto at = [&](int x, int y) { return double(sums[size_t(y) * stride + size_t(x)]); };
        const double inside = at(right, bottom) - at(left, bottom) - at(right, top) + at(left, top);
        const double area = double(right - left) * double(bottom - top);
        if (inside > 0 && inside + 1e-9 >= overlap * std::min(area, whole))
            passed.push_back({i, left, top, right, bottom, area, inside});
    }
    // A box around everything gives way to the thing inside it. A small box has none five times smaller in it, so one always stays.
    const double picture = double(mask.width) * double(mask.height);
    const auto givesWay = [&](const Passed &big) {
        const bool around = big.inside * 2 < big.area || big.area >= 0.95 * picture;
        return std::any_of(passed.begin(), passed.end(), [&](const Passed &small) {
            if (small.area * 5 > big.area || (!around && small.line > big.line))
                return false;
            const double w = std::min(small.right, big.right) - std::max(small.left, big.left);
            const double h = std::min(small.bottom, big.bottom) - std::max(small.top, big.top);
            return w > 0 && h > 0 && w * h >= 0.9 * small.area;
        });
    };
    for (const Passed &box : passed) {
        if (givesWay(box))
            continue;
        kept.text += (kept.count ? "\n" : "") + lines[box.line];
        if (++kept.count == most)
            break;
    }
    return kept;
}

std::optional<CropBox> detailCrop(const Corners &box, int padding, int imageWidth, int imageHeight) {
    const long long pad = std::clamp(padding, 0, 1 << 20);
    const long long left = std::llround(held(std::min(box.x1, box.x2))) - pad;
    const long long top = std::llround(held(std::min(box.y1, box.y2))) - pad;
    const long long right = std::llround(held(std::max(box.x1, box.x2))) + pad;
    const long long bottom = std::llround(held(std::max(box.y1, box.y2))) + pad;
    const int x1 = int(std::clamp<long long>(left, 0, imageWidth));
    const int y1 = int(std::clamp<long long>(top, 0, imageHeight));
    const int x2 = int(std::clamp<long long>(right, 0, imageWidth));
    const int y2 = int(std::clamp<long long>(bottom, 0, imageHeight));
    if (x2 - x1 < kMinCropSide || y2 - y1 < kMinCropSide)
        return std::nullopt;
    return CropBox{x1, y1, x2 - x1, y2 - y1};
}

CropBox widenThin(const CropBox &crop, int targetSize, int imageWidth, int imageHeight) {
    CropBox out = crop;
    const bool wide = crop.width >= crop.height;
    const int longSide = wide ? crop.width : crop.height;
    // The short side must still be kMinShortSide once the long side is the target.
    const int need = int(std::ceil(double(kMinShortSide) * longSide / std::max(1, targetSize)));
    int &shortSide = wide ? out.height : out.width;
    int &shortStart = wide ? out.y : out.x;
    const int limit = wide ? imageHeight : imageWidth;
    if (shortSide >= need || shortSide >= limit)
        return out;
    const int grown = std::min(need, limit);
    shortStart = std::clamp(shortStart - (grown - shortSide) / 2, 0, limit - grown);
    shortSide = grown;
    return out;
}

double clampedArea(const Corners &box, int imageWidth, int imageHeight) {
    const auto inside = [](double a, double b, int limit) {
        return std::max(0.0, std::min(std::max(held(a), held(b)), double(limit)) - std::max(std::min(held(a), held(b)), 0.0));
    };
    return inside(box.x1, box.x2, imageWidth) * inside(box.y1, box.y2, imageHeight);
}

CropSize detailSize(const CropBox &crop, int targetSize, int multiple) {
    multiple = std::max(1, multiple);
    const auto stepped = [&](double side) { return std::max(multiple, int(std::lround(side / multiple)) * multiple); };
    const int longSide = stepped(targetSize);
    const bool wide = crop.width >= crop.height;
    const double scale = double(longSide) / (wide ? crop.width : crop.height);
    const int shortSide = std::min(longSide, std::max(stepped(kMinShortSide), stepped((wide ? crop.height : crop.width) * scale)));
    return wide ? CropSize{longSide, shortSide} : CropSize{shortSide, longSide};
}

double scaledDenoise(double base, DenoiseScale scale, double boxArea, double imageArea) {
    if (scale == DenoiseScale::Fixed)
        return base;
    const double ratio = std::clamp(boxArea / imageArea, 0.01, 0.5) / 0.5;
    const double factor = scale == DenoiseScale::SmallerLess ? 0.4 + 0.6 * ratio : 1.0 - 0.6 * ratio;
    return std::round(std::clamp(base * factor, 0.05, 1.0) * 1000.0) / 1000.0;
}

std::int64_t detailSeed(std::int64_t seed, std::int64_t shift, int index) {
    const std::uint64_t sum = std::uint64_t(seed) + std::uint64_t(shift) * 100000u + std::uint64_t(index);
    return std::int64_t(sum);
}

Pixels featherWeights(int width, int height, int feather, FeatherEdges edges) {
    Pixels weights(width, height, 1, 1.0f);
    const int f = std::max(0, std::min({feather, height / 2, width / 2}));
    if (f == 0)
        return weights;
    const auto ramp = [&](int i) { return f > 1 ? float(i) / float(f - 1) : 0.0f; };
    for (int i = 0; i < f; ++i) {
        const float r = ramp(i);
        for (int x = 0; x < width; ++x) {
            if (edges.top)
                weights.at(x, i, 0) *= r;
            if (edges.bottom)
                weights.at(x, height - 1 - i, 0) *= r;
        }
        for (int y = 0; y < height; ++y) {
            if (edges.left)
                weights.at(i, y, 0) *= r;
            if (edges.right)
                weights.at(width - 1 - i, y, 0) *= r;
        }
    }
    return weights;
}

void pasteFeathered(Pixels &canvas, const CropBox &box, const Pixels &redrawn, int feather) {
    // No ramp where the crop meets the picture's own border: there is no seam to hide.
    const FeatherEdges edges{box.x > 0, box.y > 0, box.x + box.width < canvas.width, box.y + box.height < canvas.height};
    const Pixels weights = featherWeights(box.width, box.height, feather, edges);
    const int channels = std::min({canvas.channels, redrawn.channels, 3}); // colour only: alpha stays
    for (int y = 0; y < box.height; ++y)
        for (int x = 0; x < box.width; ++x) {
            const float w = weights.at(x, y, 0);
            for (int c = 0; c < channels; ++c) {
                float &dst = canvas.at(box.x + x, box.y + y, c);
                dst = dst * (1.0f - w) + redrawn.at(x, y, c) * w;
            }
        }
}

} // namespace fugue::nodes
