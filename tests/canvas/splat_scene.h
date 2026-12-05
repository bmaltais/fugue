#pragma once

// A made-up splat for the viewport's tests (test_viewport_splat.cpp, test_viewport_gpu.cpp): flat, long and round
// Gaussians of every turn around (0, 0, 4), the same on every run.

#include "engine/splat_file.h"

#include <cmath>
#include <random>

namespace splat_scene {

inline fugue::splats::Cloud make(int count) {
    fugue::splats::Cloud cloud;
    std::mt19937 random(7);
    const auto between = [&](float low, float high) { return low + (high - low) * float(random() % 100000) / 100000.0f; };
    for (int i = 0; i < count; ++i) {
        // The file's frame (-y up), centred on the origin: upright() puts it before the camera.
        cloud.xyz.insert(cloud.xyz.end(), {between(-1, 1), between(-0.8f, 0.8f), between(-0.6f, 0.6f)});
        cloud.scale.insert(cloud.scale.end(), {between(0.04f, 0.2f), between(0.01f, 0.06f), between(0.002f, 0.02f)});
        float q[4] = {between(-1, 1), between(-1, 1), between(-1, 1), between(-1, 1)};
        const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        for (float &v : q)
            v /= length > 0 ? length : 1;
        cloud.rotation.insert(cloud.rotation.end(), q, q + 4);
        cloud.opacity.push_back(between(0.2f, 1));
        // Colour by side, so a mirrored or turned picture shows.
        cloud.colour.insert(cloud.colour.end(), {cloud.xyz[std::size_t(i) * 3] > 0 ? 0.9f : 0.1f,
                                                 cloud.xyz[std::size_t(i) * 3 + 1] > 0 ? 0.8f : 0.2f, between(0, 1)});
    }
    return cloud;
}

} // namespace splat_scene
