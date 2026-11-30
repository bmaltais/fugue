#pragma once

// The file of a `fugue/points` value (spec 2.6): a point cloud made from a photo, and the photo's camera
// (view_camera.h's Source). It is a binary PLY that any 3D tool opens (Blender, MeshLab, CloudCompare), with the
// camera in its header's comments:
//
//   ply
//   format binary_little_endian 1.0
//   comment fugue points 1
//   comment fugue source <width> <height> <fx> <fy> <cx> <cy>
//   comment fugue pivot <depth>
//   element vertex <count>
//   property float x
//   property float y
//   property float z
//   property uchar red
//   property uchar green
//   property uchar blue
//   end_header
//   <count x 15 bytes: x, y, z as little-endian float32, then red, green, blue>
//
// Points are in the photo's camera's axes (x right, y down, z forward, the camera at the origin); see view_camera.h.
// The reader takes exactly this layout (the lines in this order, nothing else), so the writer is the contract.
// Plain C++17: the helper can write it with the same code.

#include "engine/view_camera.h"

#include <cstdint>
#include <string>
#include <vector>

namespace fugue::points {

constexpr int kFormatVersion = 1;
constexpr std::uint64_t kMaxPoints = 64ull * 1024 * 1024; // a 64-megapixel photo; more is refused, not read
constexpr int kBytesPerPoint = 15;

struct Cloud {
    view3d::Source source;
    std::vector<float> xyz;          // 3 per point
    std::vector<std::uint8_t> rgb;   // 3 per point
    std::size_t count() const { return xyz.size() / 3; }
};

// What the header says, without the points: the source camera and the count.
struct Header {
    view3d::Source source;
    std::uint64_t count = 0;
    std::size_t dataOffset = 0; // where the points start
};

// Empty `error` on success; else a plain sentence for a person.
Header readHeader(const std::string &path, std::string *error);
Cloud read(const std::string &path, std::string *error);
bool write(const std::string &path, const Cloud &cloud, std::string *error);

} // namespace fugue::points
