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
// (each `property` on a line of its own), and after rot_3, when the Cloud has a `region`, one more:
//
//   property float region                     the share of the Gaussian that belongs to a selected region, 0..1
//
// (Select Splat Region, spec 14.7; a reader that does not know it skips it, as any other scalar property). This reader takes it only as one
// float property whose values all lie in 0..1 (to 1e-6); a `region` of another type, one that is there twice, or one with a value outside 0..1 or not a number is some other
// file's label, not a weight: it is skipped like any scalar and the Cloud's `region` stays empty. The writer writes exactly this. The reader takes the properties in any order,
// needs no normals, skips comments (the writer adds those it is given after the format line) and further scalar properties, and refuses a file with view-dependent colour
// (f_rest_*), a list property, another element, a vertex of more than kMaxVertexBytes, a length that does not match and
// a path that is not a regular file. Plain C++17, no Qt.

#include <cstdint>
#include <string>
#include <vector>

namespace fugue::splats {

// More Gaussians, or more bytes a vertex, are refused: 16 million are 1.1 GB of the written file (68 bytes each) and
// about 1 GB as a Cloud. The file is read a block at a time, so only the Cloud is held.
constexpr std::uint64_t kMaxSplats = 16ull * 1024 * 1024;
constexpr std::size_t kMaxVertexBytes = 256;
constexpr double kShC0 = 0.28209479177387814;             // the degree 0 spherical harmonic

// The Gaussians as they are drawn: the file's activations applied.
struct Cloud {
    std::vector<float> xyz;      // 3 per splat: the centre
    std::vector<float> scale;    // 3 per splat: standard deviations along its own axes (> 0)
    std::vector<float> rotation; // 4 per splat: unit quaternion w, x, y, z, own axes to the cloud's (all 0: a bad one)
    std::vector<float> opacity;  // 1 per splat, 0..1
    std::vector<float> colour;   // 3 per splat: red, green, blue; 0..1 is black to white, the renderer holds it there
    std::vector<float> region;   // empty (no selection), or 1 per splat, 0..1: the file's `region` property
    std::size_t count() const { return opacity.size(); }
    bool whole() const {
        const std::size_t n = count();
        return xyz.size() == n * 3 && scale.size() == n * 3 && rotation.size() == n * 4 && colour.size() == n * 3
            && (region.empty() || region.size() == n);
    }
};

// Empty `error` on success; else a plain sentence for a person. A file of more than `most` Gaussians (at most kMaxSplats)
// is refused before anything is allocated for it.
Cloud read(const std::string &path, std::string *error, std::uint64_t most = kMaxSplats);
// Opacity 0 and 1 and scale 0 have no finite logarithm: they are written as the nearest value that has one. Each of
// `comments` is a `comment ` line of the header (one line of ASCII or UTF-8, under 16 KB; the header is 64 KB at most).
bool write(const std::string &path, const Cloud &cloud, std::string *error, const std::vector<std::string> &comments = {});

} // namespace fugue::splats
