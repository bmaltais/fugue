#include "nodes/panorama_projection.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <thread>
#include <vector>

namespace fugue::nodes {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Catmull-Rom weights of the four taps around a position `t` (0..1) between the middle two.
std::array<float, 4> weights(float t) {
    const float t2 = t * t, t3 = t2 * t;
    return {0.5f * (-t3 + 2 * t2 - t), 0.5f * (3 * t3 - 5 * t2 + 2), 0.5f * (-3 * t3 + 4 * t2 + t), 0.5f * (t3 - t2)};
}

// The texel (x, y) of the picture, x wrapped round, and a row beyond a pole read as the one beside it on the far side.
const float *texel(const Pixels &p, long x, long y) {
    if (y < 0) {
        y = -y - 1;
        x += p.width / 2;
    } else if (y >= p.height) {
        y = 2L * p.height - 1 - y;
        x += p.width / 2;
    }
    y = std::clamp(y, 0L, long(p.height) - 1);
    x %= p.width;
    if (x < 0)
        x += p.width;
    return &p.data[(size_t(y) * p.width + size_t(x)) * p.channels];
}

} // namespace

float panoramaSample(const Pixels &p, double longitude, double latitude, int channel) {
    const double u = (longitude / (2 * kPi) + 0.5) * p.width - 0.5, v = (0.5 - latitude / kPi) * p.height - 0.5;
    const double fu = std::floor(u), fv = std::floor(v);
    const auto wx = weights(float(u - fu)), wy = weights(float(v - fv));
    float sum = 0;
    for (int j = 0; j < 4; ++j) {
        float row = 0;
        for (int i = 0; i < 4; ++i)
            row += wx[i] * texel(p, long(fu) - 1 + i, long(fv) - 1 + j)[channel];
        sum += wy[j] * row;
    }
    return sum;
}

double upsampling(int viewLongSide, double focal, int panoramaWidth) {
    const double viewPerRadian = viewLongSide * focal / panorama::kSensorLongSide;
    const double sourcePerRadian = panoramaWidth / (2 * kPi);
    return viewPerRadian / sourcePerRadian;
}

Pixels panoramaView(const Pixels &source, const panorama::Camera &camera, int width, int height) {
    Pixels out(width, height, 3);
    if (source.width < 2 || source.height < 2 || width < 1 || height < 1)
        return out;
    const panorama::Mat3 turn = panorama::rotation(camera);
    const auto angles = [&](double px, double py) {
        const auto ray = panorama::rayOf(camera.focal, width, height, px, py);
        return panorama::longitudeLatitude(panorama::direction(turn, ray[0], ray[1]));
    };
    const double perRadianAcross = source.width / (2 * kPi), perRadianDown = source.height / kPi;
    const auto turned = [](double a, double b) { // the angle between two longitudes
        double d = std::fabs(a - b);
        return d > kPi ? 2 * kPi - d : d;
    };

    const auto rows = [&](int from, int to) {
        for (int y = from; y < to; ++y)
            for (int x = 0; x < width; ++x) {
                // The pixel's footprint in the source's pixels: how far a step of one view pixel goes.
                const auto here = angles(x, y), right = angles(x + 1, y), below = angles(x, y + 1);
                const double across = std::max(turned(here[0], right[0]), turned(here[0], below[0])) * perRadianAcross;
                const double down = std::max(std::fabs(here[1] - right[1]), std::fabs(here[1] - below[1])) * perRadianDown;
                const int n = std::clamp(int(std::ceil(std::max(across, down) - 0.25)), 1, kMaxSamples);
                float sum[3] = {0, 0, 0};
                for (int j = 0; j < n; ++j)
                    for (int i = 0; i < n; ++i) {
                        const auto at = n == 1 ? here : angles(x + (i + 0.5) / n - 0.5, y + (j + 0.5) / n - 0.5);
                        for (int c = 0; c < 3; ++c)
                            sum[c] += std::clamp(panoramaSample(source, at[0], at[1], c), 0.0f, 1.0f);
                    }
                for (int c = 0; c < 3; ++c)
                    out.at(x, y, c) = sum[c] / float(n * n);
            }
    };

    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, height);
    std::vector<std::thread> workers;
    for (int t = 1; t < threads; ++t)
        workers.emplace_back(rows, height * t / threads, height * (t + 1) / threads);
    rows(0, height / threads);
    for (std::thread &worker : workers)
        worker.join();
    return out;
}

} // namespace fugue::nodes
