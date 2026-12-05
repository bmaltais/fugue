#pragma once

// A 3D Gaussian splat in a file (spec 14.7): the PLY that TripoSplat saves and that 3DGS tools read, one vertex a
// Gaussian, colour of spherical harmonics degree 0 only:
//
//   ply
//   format binary_little_endian 1.0
//   element vertex <count>
//   property float x, y, z                    centre
//   property float nx, ny, nz                 unused (zeros)
//   property float f_dc_0, f_dc_1, f_dc_2     colour: 0.5 + 0.28209479 * f_dc
//   property float opacity                    logit: opacity = 1 / (1 + exp(-v))
//   property float scale_0, scale_1, scale_2  natural logarithm of the standard deviation along each of its axes
//   property float rot_0, rot_1, rot_2, rot_3 quaternion w, x, y, z, any length
//   end_header
//
// (each `property` on a line of its own). The writer writes exactly this. The reader takes the properties in any order,
// needs no normals, skips comments and further scalar properties, and refuses a file with view-dependent colour
// (f_rest_*), a list property, another element, or a length that does not match. Plain C++17, no Qt.

#include <cstdint>
#include <string>
#include <vector>

namespace fugue::splats {

constexpr std::uint64_t kMaxSplats = 16ull * 1024 * 1024; // about 1.1 GB of file; more is refused, not read
constexpr double kShC0 = 0.28209479177387814;             // the degree 0 spherical harmonic

// The Gaussians as they are drawn: the file's activations applied.
struct Cloud {
    std::vector<float> xyz;      // 3 per splat: the centre
    std::vector<float> scale;    // 3 per splat: standard deviations along its own axes (> 0)
    std::vector<float> rotation; // 4 per splat: unit quaternion w, x, y, z, own axes to the cloud's (all 0: a bad one)
    std::vector<float> opacity;  // 1 per splat, 0..1
    std::vector<float> colour;   // 3 per splat: red, green, blue; 0..1 is black to white, the renderer holds it there
    std::size_t count() const { return opacity.size(); }
    bool whole() const {
        const std::size_t n = count();
        return xyz.size() == n * 3 && scale.size() == n * 3 && rotation.size() == n * 4 && colour.size() == n * 3;
    }
};

// Empty `error` on success; else a plain sentence for a person.
Cloud read(const std::string &path, std::string *error);
// Opacity 0 and 1 and scale 0 have no finite logarithm: they are written as the nearest value that has one.
bool write(const std::string &path, const Cloud &cloud, std::string *error);

} // namespace fugue::splats
