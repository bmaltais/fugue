#include "engine/splat_file.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <locale>
#include <new>
#include <sstream>

namespace fugue::splats {

namespace {

// The properties read, in the order the writer writes them (the normals apart).
constexpr int kRead = 14;
const char *const kNames[kRead] = {"x",       "y",       "z",       "f_dc_0", "f_dc_1", "f_dc_2", "opacity",
                                   "scale_0", "scale_1", "scale_2", "rot_0",  "rot_1",  "rot_2",  "rot_3"};
constexpr float kRegionSlack = 1e-6f; // how far a region value may lie outside 0..1 (a float's rounding) and still be a weight
constexpr int kWritten = 17; // with nx, ny, nz after z, and one more for the region when there is one

bool fail(std::string *error, const std::string &message) {
    if (error)
        *error = message;
    return false;
}

bool startsWith(const std::string &line, const std::string &prefix) { return line.compare(0, prefix.size(), prefix) == 0; }

// The header's lines up to and with end_header; at most 256 lines or 64 KB, so another file is not read whole.
bool headerLines(std::ifstream &in, std::vector<std::string> &lines) {
    std::size_t bytes = 0;
    std::string line;
    for (int c; bytes < 65536 && lines.size() < 256 && (c = in.get()) != std::char_traits<char>::eof();) {
        ++bytes;
        if (c != '\n') {
            line.push_back(char(c));
            continue;
        }
        if (!line.empty() && line.back() == '\r')
            return false; // a binary PLY's header ends lines with \n alone
        lines.push_back(line);
        if (line == "end_header")
            return true;
        line.clear();
    }
    return false;
}

// The bytes of a PLY scalar type, 0 for a name that is none.
int scalarBytes(const std::string &type) {
    if (type == "char" || type == "uchar" || type == "int8" || type == "uint8")
        return 1;
    if (type == "short" || type == "ushort" || type == "int16" || type == "uint16")
        return 2;
    if (type == "int" || type == "uint" || type == "float" || type == "int32" || type == "uint32" || type == "float32")
        return 4;
    if (type == "double" || type == "float64")
        return 8;
    return 0;
}

float floatAt(const unsigned char *b) {
    const std::uint32_t word = std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16 | std::uint32_t(b[3]) << 24;
    float value = 0;
    std::memcpy(&value, &word, 4);
    return value;
}

void putFloat(unsigned char *b, float value) {
    std::uint32_t word = 0;
    std::memcpy(&word, &value, 4);
    for (int i = 0; i < 4; ++i)
        b[i] = static_cast<unsigned char>(word >> (8 * i));
}

} // namespace

namespace {

Cloud readFile(const std::string &path, std::string *error, std::uint64_t most) {
    Cloud cloud;
    std::error_code ignored;
    if (!std::filesystem::is_regular_file(path, ignored)) // a pipe or a device would block or never end
        return fail(error, "Cannot open the splat " + path + "."), cloud;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return fail(error, "Cannot open the splat " + path + "."), cloud;
    const std::string bad = "The splat " + path + " is not a Gaussian splat PLY";
    std::vector<std::string> lines;
    if (!headerLines(in, lines) || lines.size() < 3)
        return fail(error, bad + "."), cloud;
    if (lines[0] != "ply" || lines[1] != "format binary_little_endian 1.0")
        return fail(error, bad + ": not a little-endian binary PLY."), cloud;
    const std::uint64_t offset = std::uint64_t(in.tellg());
    std::uint64_t count = 0;
    std::size_t stride = 0;
    bool vertex = false;
    std::array<std::ptrdiff_t, kRead> at;
    at.fill(-1);
    std::ptrdiff_t regionAt = -1;
    int regions = 0; // properties named region: one float is the selection, anything else is a scalar like any other
    for (std::size_t i = 2; i + 1 < lines.size(); ++i) {
        const std::string &line = lines[i];
        if (startsWith(line, "comment") || startsWith(line, "obj_info"))
            continue;
        std::istringstream words(line);
        words.imbue(std::locale::classic());
        std::string key, first, second, extra;
        words >> key >> first >> second;
        const bool more = bool(words >> extra);
        if (key == "element") {
            const bool digits = !second.empty() && second.size() <= 12 && second.find_first_not_of("0123456789") == std::string::npos;
            if (vertex || first != "vertex" || !digits || more) // the splats must be the file's only element
                return fail(error, bad + ": it must have one element, the vertices."), cloud;
            count = std::stoull(second);
            if (count > std::min(most, kMaxSplats))
                return fail(error, "The splat " + path + " has more than " + std::to_string(std::min(most, kMaxSplats) >> 20)
                                       + " million Gaussians."),
                       cloud;
            vertex = true;
        } else if (key == "property" && vertex) {
            const int bytes = scalarBytes(first);
            if (bytes == 0 || second.empty() || more) // a list, or a type PLY does not have
                return fail(error, bad + ": it has a property that is not a number (" + line + ")."), cloud;
            if (startsWith(second, "f_rest_"))
                return fail(error, "The splat " + path
                                       + " has view-dependent colour (spherical harmonics above degree 0), which Fugue does not draw."),
                       cloud;
            for (int p = 0; p < kRead; ++p)
                if (second == kNames[p]) {
                    if (first != "float" && first != "float32")
                        return fail(error, bad + ": " + second + " is not a float."), cloud;
                    if (at[std::size_t(p)] >= 0)
                        return fail(error, bad + ": " + second + " is there twice."), cloud;
                    at[std::size_t(p)] = std::ptrdiff_t(stride);
                }
            if (second == "region") {
                ++regions;
                if (first == "float" || first == "float32")
                    regionAt = std::ptrdiff_t(stride);
            }
            stride += std::size_t(bytes);
            if (stride > kMaxVertexBytes)
                return fail(error, bad + ": its vertices have too many properties."), cloud;
        } else {
            return fail(error, bad + "."), cloud;
        }
    }
    if (!vertex)
        return fail(error, bad + ": no vertex count."), cloud;
    for (int p = 0; p < kRead; ++p)
        if (at[std::size_t(p)] < 0)
            return fail(error, bad + ": no " + std::string(kNames[p]) + "."), cloud;
    if (regions != 1)
        regionAt = -1; // twice is not a selection
    in.seekg(0, std::ios::end);
    if (std::uint64_t(in.tellg()) != offset + count * stride)
        return fail(error, "The splat " + path + " is cut short or has extra bytes."), cloud;
    in.seekg(std::streamoff(offset));
    cloud.xyz.resize(count * 3);
    cloud.scale.resize(count * 3);
    cloud.rotation.resize(count * 4);
    cloud.opacity.resize(count);
    cloud.colour.resize(count * 3);
    if (regionAt >= 0)
        cloud.region.resize(count);
    bool shares = regionAt >= 0; // every `region` value is 0..1: else the column is some other label, not a weight
    constexpr std::size_t kBlock = 4096; // vertices read at a time
    std::vector<unsigned char> bytes(kBlock * stride);
    for (std::size_t i = 0; i < count; ++i) {
        if (i % kBlock == 0 && !in.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(std::min<std::size_t>(kBlock, count - i) * stride)))
            return fail(error, "Cannot read the splat " + path + "."), Cloud{};
        float v[kRead];
        for (int p = 0; p < kRead; ++p)
            v[p] = floatAt(bytes.data() + (i % kBlock) * stride + at[std::size_t(p)]);
        for (std::size_t c = 0; c < 3; ++c) {
            cloud.xyz[i * 3 + c] = v[c];
            cloud.colour[i * 3 + c] = float(0.5 + kShC0 * v[3 + c]);
            cloud.scale[i * 3 + c] = std::exp(v[7 + c]);
        }
        cloud.opacity[i] = float(1.0 / (1.0 + std::exp(-double(v[6]))));
        const double length = std::sqrt(double(v[10]) * v[10] + double(v[11]) * v[11] + double(v[12]) * v[12] + double(v[13]) * v[13]);
        for (std::size_t c = 0; c < 4; ++c)
            cloud.rotation[i * 4 + c] = length > 0 && std::isfinite(length) ? float(v[10 + c] / length) : 0.0f;
        if (shares) {
            const float share = floatAt(bytes.data() + (i % kBlock) * stride + regionAt);
            shares = share >= -kRegionSlack && share <= 1.0f + kRegionSlack; // not a number fails both
            cloud.region[i] = std::clamp(share, 0.0f, 1.0f);
        }
    }
    if (!shares)
        cloud.region.clear();
    return cloud;
}

} // namespace

Cloud read(const std::string &path, std::string *error, std::uint64_t most) {
    if (error)
        error->clear();
    try {
        return readFile(path, error, most);
    } catch (const std::bad_alloc &) {
        fail(error, "Not enough memory to read the splat " + path + ".");
        return {};
    }
}

bool write(const std::string &path, const Cloud &cloud, std::string *error, const std::vector<std::string> &comments) {
    const std::size_t count = cloud.count();
    if (!cloud.whole() || count > kMaxSplats)
        return fail(error, "The splat to write is not whole.");
    // The reader takes 256 header lines and 64 KB: the rest of the header is 21 lines (22 with a region) and under 600 bytes.
    const bool regional = !cloud.region.empty();
    if (comments.size() > std::size_t(256 - 21 - (regional ? 1 : 0)))
        return fail(error, "The splat to write has too many comments.");
    std::string head = "ply\nformat binary_little_endian 1.0\n";
    for (const std::string &comment : comments) {
        if (comment.size() >= 16384 || comment.find_first_of("\r\n") != std::string::npos)
            return fail(error, "A comment of the splat to write is not one short line.");
        head += "comment " + comment + "\n";
    }
    if (head.size() > 60000)
        return fail(error, "The comments of the splat to write are too long.");
    head += "element vertex " + std::to_string(count) + "\n";
    for (int p = 0; p < kRead; ++p) {
        head += "property float " + std::string(kNames[p]) + "\n";
        if (p == 2)
            head += "property float nx\nproperty float ny\nproperty float nz\n";
    }
    if (regional)
        head += "property float region\n";
    head += "end_header\n";
    const std::size_t written = std::size_t(kWritten) + (regional ? 1 : 0);
    std::vector<unsigned char> bytes(count * written * 4);
    for (std::size_t i = 0; i < count; ++i) {
        float v[kWritten + 1] = {}; // x y z, nx ny nz, f_dc, opacity, scale, rot, region
        for (std::size_t c = 0; c < 3; ++c) {
            v[c] = cloud.xyz[i * 3 + c];
            v[6 + c] = float((cloud.colour[i * 3 + c] - 0.5) / kShC0);
            v[10 + c] = std::log(std::max(cloud.scale[i * 3 + c], 1e-12f));
        }
        const double o = std::clamp(double(cloud.opacity[i]), 1e-6, 1.0 - 1e-6);
        v[9] = float(std::log(o / (1 - o)));
        for (std::size_t c = 0; c < 4; ++c)
            v[13 + c] = cloud.rotation[i * 4 + c];
        if (regional)
            v[kWritten] = cloud.region[i];
        for (std::size_t p = 0; p < written; ++p)
            putFloat(bytes.data() + (i * written + p) * 4, v[p]);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(head.data(), std::streamsize(head.size()));
    out.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    out.close();
    if (!out)
        return fail(error, "Cannot write the splat " + path + ".");
    if (error)
        error->clear();
    return true;
}

} // namespace fugue::splats
