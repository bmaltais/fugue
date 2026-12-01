#include "nodes/canvas_region_ops.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <vector>

#include "nodes/mask_ops.h"

namespace fugue::nodes {

std::optional<CropBox> rectBox(int x, int y, int width, int height, int canvasWidth, int canvasHeight) {
    const long long left = std::clamp(x, 0, canvasWidth);
    const long long top = std::clamp(y, 0, canvasHeight);
    const long long right = width > 0 ? std::min<long long>(canvasWidth, (long long)x + width) : canvasWidth;
    const long long bottom = height > 0 ? std::min<long long>(canvasHeight, (long long)y + height) : canvasHeight;
    if (right <= left || bottom <= top)
        return std::nullopt;
    return CropBox{int(left), int(top), int(right - left), int(bottom - top)};
}

Pixels boxMask(const CropBox &box, int canvasWidth, int canvasHeight) {
    Pixels mask(canvasWidth, canvasHeight, 1);
    for (int y = box.y; y < box.y + box.height; ++y)
        std::fill_n(&mask.data[size_t(y) * canvasWidth + box.x], box.width, 1.0f);
    return mask;
}

Pixels placedMask(const Pixels &mask, const CropBox &box, int canvasWidth, int canvasHeight) {
    Pixels placed(canvasWidth, canvasHeight, 1, 0.0f);
    const Pixels fitted = maskResized(mask, box.width, box.height);
    for (int y = 0; y < box.height; ++y)
        std::copy_n(&fitted.data[size_t(y) * box.width], box.width, &placed.data[size_t(box.y + y) * canvasWidth + box.x]);
    return placed;
}

namespace {

int snapped(double value, int step, bool down) {
    const double steps = value / step;
    return std::max(1, int(down ? std::floor(steps) : std::lround(steps))) * step;
}

} // namespace

namespace {

struct Point {
    double x, y;
};

std::optional<std::vector<Point>> parsePoints(const std::string &text, const char *what, std::string *problem) {
    std::vector<Point> points;
    std::istringstream lines(text);
    std::string line;
    for (int number = 1; std::getline(lines, line); ++number) {
        if (line.find_first_not_of(" \t\r\v\f") == std::string::npos)
            continue;
        std::istringstream words(line);
        Point point;
        std::string rest;
        if (!(words >> point.x >> point.y) || (words >> rest) || !std::isfinite(point.x) || !std::isfinite(point.y)) {
            if (problem)
                *problem = std::string(what) + " line " + std::to_string(number) + " is not two finite numbers (x y)";
            return std::nullopt;
        }
        points.push_back(point);
    }
    return points;
}

// 412 or 412.5, never 412.000.
std::string number(double value) {
    char buffer[40];
    std::snprintf(buffer, sizeof buffer, "%.3f", value);
    std::string text = buffer;
    while (text.back() == '0')
        text.pop_back();
    if (text.back() == '.')
        text.pop_back();
    return text == "-0" ? "0" : text;
}

} // namespace

std::optional<MappedPoints> pointsInRegion(const std::string &include, const std::string &exclude, const CropBox &box, const CropSize &size,
                                           std::string *problem) {
    const auto included = parsePoints(include, "Include", problem);
    if (!included)
        return std::nullopt;
    const auto excluded = parsePoints(exclude, "Exclude", problem);
    if (!excluded)
        return std::nullopt;
    MappedPoints out;
    const auto map = [&](const std::vector<Point> &points, std::string &text, int &count) {
        for (const Point &point : points) {
            if (!(point.x >= box.x && point.x < double(box.x) + box.width && point.y >= box.y && point.y < double(box.y) + box.height)) {
                ++out.dropped;
                continue;
            }
            const double x = (point.x + 0.5 - box.x) * size.width / box.width - 0.5;
            const double y = (point.y + 0.5 - box.y) * size.height / box.height - 0.5;
            text += (text.empty() ? "" : "\n") + number(std::clamp(x, 0.0, double(size.width - 1))) + ' ' + number(std::clamp(y, 0.0, double(size.height - 1)));
            ++count;
        }
    };
    map(*included, out.include, out.includeCount);
    map(*excluded, out.exclude, out.excludeCount);
    return out;
}

int paddingFor(int padding, int feather) {
    return std::max(padding, std::max(0, feather) + kMinBlendRoom);
}

CropSize regionSize(const CropBox &box, double scale, double capMegapixels, int multiple, double targetMegapixels) {
    const int step = std::max(1, multiple);
    double width = box.width * (scale > 0 ? scale : 1.0);
    double height = box.height * (scale > 0 ? scale : 1.0);
    if (targetMegapixels > 0) { // Crop to Mask's rule, not a second copy of it
        const CropSize target = cropSizeFor(box, targetMegapixels, step);
        width = target.width;
        height = target.height;
    }
    bool capped = false;
    if (capMegapixels > 0 && width * height > capMegapixels * 1e6) {
        const double shrink = std::sqrt(capMegapixels * 1e6 / (width * height));
        width *= shrink;
        height *= shrink;
        capped = true;
    }
    if (const double longest = std::max(width, height); longest > kMaxCropSide) {
        width *= kMaxCropSide / longest;
        height *= kMaxCropSide / longest;
        capped = true;
    }
    // With step 1 nothing is lost to rounding down, and a size under one pixel is one.
    return {snapped(width, step, capped), snapped(height, step, capped)};
}

Pixels placedLayer(int canvasWidth, int canvasHeight, const CropBox &box, const Pixels &redrawn, const Pixels &mask, int blend) {
    const bool same = redrawn.width == box.width && redrawn.height == box.height;
    const Pixels fitted = same ? redrawn : resample(redrawn, box.width, box.height, ResizeMethod::Lanczos);
    const Pixels feathered = featherMask(mask, std::max(0, blend), FeatherDirection::Outward);
    Pixels layer(canvasWidth, canvasHeight, 4);
    for (int y = 0; y < box.height; ++y)
        for (int x = 0; x < box.width; ++x) {
            float alpha = std::clamp(feathered.at(box.x + x, box.y + y, 0), 0.0f, 1.0f);
            if (fitted.channels == 4)
                alpha *= fitted.at(x, y, 3);
            if (alpha < 0.5f / 255.0f)
                continue;
            for (int c = 0; c < 3; ++c)
                layer.at(box.x + x, box.y + y, c) = fitted.at(x, y, std::min(c, fitted.channels - 1));
            layer.at(box.x + x, box.y + y, 3) = alpha;
        }
    return layer;
}

PlacedLayer placedLayerWithMask(int canvasWidth, int canvasHeight, const CropBox &box, const Pixels &redrawn, const Pixels &mask, int blend) {
    const bool same = redrawn.width == box.width && redrawn.height == box.height;
    const Pixels fitted = same ? redrawn : resample(redrawn, box.width, box.height, ResizeMethod::Lanczos);
    const Pixels feathered = featherMask(mask, std::max(0, blend), FeatherDirection::Outward);
    PlacedLayer out{Pixels(canvasWidth, canvasHeight, 4), Pixels(canvasWidth, canvasHeight, 1)};
    for (int y = 0; y < box.height; ++y)
        for (int x = 0; x < box.width; ++x) {
            for (int c = 0; c < 3; ++c)
                out.layer.at(box.x + x, box.y + y, c) = fitted.at(x, y, std::min(c, fitted.channels - 1));
            out.layer.at(box.x + x, box.y + y, 3) = fitted.channels == 4 ? std::clamp(fitted.at(x, y, 3), 0.0f, 1.0f) : 1.0f;
            out.mask.at(box.x + x, box.y + y, 0) = std::clamp(feathered.at(box.x + x, box.y + y, 0), 0.0f, 1.0f);
        }
    return out;
}

Pixels layerWithPicture(const Pixels &old, const PlacedLayer &placed) {
    Pixels out = old;
    for (int y = 0; y < old.height; ++y)
        for (int x = 0; x < old.width; ++x) {
            const float m = std::clamp(placed.mask.at(x, y, 0), 0.0f, 1.0f);
            if (m <= 0)
                continue;
            const float pictureAlpha = std::clamp(placed.layer.at(x, y, 3), 0.0f, 1.0f);
            const float oldAlpha = old.at(x, y, 3) * (1 - m), newAlpha = pictureAlpha * m;
            const float alpha = oldAlpha + newAlpha;
            for (int c = 0; c < 3; ++c)
                out.at(x, y, c) = alpha <= 0 ? 0.0f : std::clamp((old.at(x, y, c) * oldAlpha + placed.layer.at(x, y, c) * newAlpha) / alpha, 0.0f, 1.0f);
            out.at(x, y, 3) = std::clamp(alpha, 0.0f, 1.0f);
        }
    return out;
}

} // namespace fugue::nodes
