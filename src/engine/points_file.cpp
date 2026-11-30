#include "engine/points_file.h"

#include <cmath>
#include <cstring>
#include <fstream>
#include <locale>
#include <sstream>

namespace fugue::points {

namespace {

bool fail(std::string *error, const std::string &message) {
    if (error)
        *error = message;
    return false;
}

// The header's lines in order, up to and with end_header; `offset` is where the data starts.
bool headerLines(std::ifstream &in, std::vector<std::string> &lines, std::size_t &offset) {
    std::string line;
    while (lines.size() < 32 && std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            return false; // a binary PLY's header ends lines with \n alone
        lines.push_back(line);
        if (line == "end_header") {
            offset = std::size_t(in.tellg());
            return true;
        }
    }
    return false;
}

// The numbers after `prefix` on a line, exactly `count` of them, all finite.
bool numbers(const std::string &line, const std::string &prefix, std::size_t count, std::vector<double> &out) {
    if (line.compare(0, prefix.size(), prefix) != 0)
        return false;
    std::istringstream stream(line.substr(prefix.size()));
    stream.imbue(std::locale::classic());
    out.clear();
    double value = 0;
    while (stream >> value) {
        if (!std::isfinite(value))
            return false;
        out.push_back(value);
    }
    return stream.eof() && out.size() == count;
}

std::string text(double value) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream.precision(17);
    stream << value;
    return stream.str();
}

const char *const kProperties[] = {"property float x", "property float y", "property float z",
                                   "property uchar red", "property uchar green", "property uchar blue"};

} // namespace

Header readHeader(const std::string &path, std::string *error) {
    Header header;
    if (error)
        error->clear();
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return fail(error, "Cannot open the point cloud " + path + "."), header;
    std::vector<std::string> lines;
    std::size_t offset = 0;
    const std::string bad = "The point cloud " + path + " is not a Fugue point cloud (binary PLY with its camera)";
    if (!headerLines(in, lines, offset) || lines.size() != 13)
        return fail(error, bad + "."), header;
    std::vector<double> v;
    if (lines[0] != "ply" || lines[1] != "format binary_little_endian 1.0")
        return fail(error, bad + ": not a little-endian binary PLY."), header;
    if (!numbers(lines[2], "comment fugue points ", 1, v) || v[0] != kFormatVersion)
        return fail(error, bad + ": an unknown version."), header;
    if (!numbers(lines[3], "comment fugue source ", 6, v))
        return fail(error, bad + ": no source camera."), header;
    header.source.width = int(v[0]);
    header.source.height = int(v[1]);
    header.source.fx = v[2];
    header.source.fy = v[3];
    header.source.cx = v[4];
    header.source.cy = v[5];
    if (v[0] != std::floor(v[0]) || v[1] != std::floor(v[1]) || v[0] > 1e6 || v[1] > 1e6)
        return fail(error, bad + ": the picture size is not whole pixels."), header;
    if (!numbers(lines[4], "comment fugue pivot ", 1, v))
        return fail(error, bad + ": no pivot depth."), header;
    header.source.pivot = v[0];
    if (!header.source.valid())
        return fail(error, bad + ": its camera has no size, focal length or pivot."), header;
    if (!numbers(lines[5], "element vertex ", 1, v) || v[0] < 0 || v[0] != std::floor(v[0]))
        return fail(error, bad + ": no point count."), header;
    if (v[0] > double(kMaxPoints))
        return fail(error, "The point cloud " + path + " has more than 64 million points."), header;
    header.count = std::uint64_t(v[0]);
    for (int i = 0; i < 6; ++i)
        if (lines[size_t(6 + i)] != kProperties[i])
            return fail(error, bad + ": its points are not x, y, z and red, green, blue."), header;
    header.dataOffset = offset;
    in.seekg(0, std::ios::end);
    const std::uint64_t size = std::uint64_t(in.tellg());
    if (size != offset + header.count * kBytesPerPoint)
        return fail(error, "The point cloud " + path + " is cut short or has extra bytes."), header;
    return header;
}

Cloud read(const std::string &path, std::string *error) {
    std::string problem;
    const Header header = readHeader(path, &problem);
    Cloud cloud;
    if (!problem.empty())
        return fail(error, problem), cloud;
    std::ifstream in(path, std::ios::binary);
    in.seekg(std::streamoff(header.dataOffset));
    std::vector<unsigned char> bytes(header.count * kBytesPerPoint);
    if (!in.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(bytes.size())))
        return fail(error, "Cannot read the point cloud " + path + "."), cloud;
    cloud.source = header.source;
    cloud.xyz.resize(header.count * 3);
    cloud.rgb.resize(header.count * 3);
    for (std::size_t i = 0; i < header.count; ++i) {
        const unsigned char *p = bytes.data() + i * kBytesPerPoint;
        for (int axis = 0; axis < 3; ++axis) {
            const unsigned char *b = p + axis * 4;
            const std::uint32_t word = std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16 | std::uint32_t(b[3]) << 24;
            float value = 0;
            std::memcpy(&value, &word, 4);
            cloud.xyz[i * 3 + size_t(axis)] = value;
        }
        std::memcpy(&cloud.rgb[i * 3], p + 12, 3);
    }
    if (error)
        error->clear();
    return cloud;
}

bool write(const std::string &path, const Cloud &cloud, std::string *error) {
    const std::size_t count = cloud.count();
    if (cloud.xyz.size() != count * 3 || cloud.rgb.size() != count * 3 || !cloud.source.valid() || count > kMaxPoints)
        return fail(error, "The point cloud to write is not whole (points, colours and camera).");
    const view3d::Source &s = cloud.source;
    std::string head = "ply\nformat binary_little_endian 1.0\ncomment fugue points " + std::to_string(kFormatVersion) + "\n";
    head += "comment fugue source " + std::to_string(s.width) + " " + std::to_string(s.height) + " " + text(s.fx) + " "
            + text(s.fy) + " " + text(s.cx) + " " + text(s.cy) + "\n";
    head += "comment fugue pivot " + text(s.pivot) + "\n";
    head += "element vertex " + std::to_string(count) + "\n";
    for (const char *property : kProperties)
        head += std::string(property) + "\n";
    head += "end_header\n";
    std::vector<unsigned char> bytes(count * kBytesPerPoint);
    for (std::size_t i = 0; i < count; ++i) {
        unsigned char *p = bytes.data() + i * kBytesPerPoint;
        for (int axis = 0; axis < 3; ++axis) {
            std::uint32_t word = 0;
            std::memcpy(&word, &cloud.xyz[i * 3 + size_t(axis)], 4);
            for (int b = 0; b < 4; ++b)
                p[axis * 4 + b] = static_cast<unsigned char>(word >> (8 * b));
        }
        std::memcpy(p + 12, &cloud.rgb[i * 3], 3);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(head.data(), std::streamsize(head.size()));
    out.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    out.close();
    if (!out)
        return fail(error, "Cannot write the point cloud " + path + ".");
    if (error)
        error->clear();
    return true;
}

} // namespace fugue::points
