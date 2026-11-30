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

// The header's lines in order, up to and with end_header; `offset` is where the data starts. A header longer than
// 64 lines or 64 KB is not one of ours.
bool headerLines(std::ifstream &in, std::vector<std::string> &lines, std::size_t &offset) {
    constexpr std::size_t kMost = 65536; // the header's bytes at most: a file with no line end is not read whole
    std::size_t bytes = 0;
    while (lines.size() < 64 && bytes < kMost) {
        std::string line;
        bool ended = false;
        for (int c; bytes + line.size() < kMost && (c = in.get()) != std::char_traits<char>::eof();) {
            if (c == '\n') {
                ended = true;
                break;
            }
            line.push_back(char(c));
        }
        if (!ended)
            return false; // the file ended, or the line ran past the most a header may take
        if (!line.empty() && line.back() == '\r')
            return false; // a binary PLY's header ends lines with \n alone
        bytes += line.size() + 1;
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

bool startsWith(const std::string &line, const std::string &prefix) { return line.compare(0, prefix.size(), prefix) == 0; }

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
    if (!headerLines(in, lines, offset) || lines.size() < 3)
        return fail(error, bad + "."), header;
    if (lines[0] != "ply" || lines[1] != "format binary_little_endian 1.0")
        return fail(error, bad + ": not a little-endian binary PLY."), header;
    std::vector<double> v;
    bool version = false, source = false, pivot = false, vertex = false;
    int stride = 0;
    int x = -1, y = -1, z = -1, red = -1, green = -1, blue = -1, confidence = -1; // byte offsets in a point
    for (std::size_t i = 2; i + 1 < lines.size(); ++i) {
        const std::string &line = lines[i];
        if (startsWith(line, "comment fugue points ")) {
            if (!numbers(line, "comment fugue points ", 1, v) || v[0] != kFormatVersion)
                return fail(error, bad + ": an unknown version."), header;
            version = true;
        } else if (startsWith(line, "comment fugue source ")) {
            if (!numbers(line, "comment fugue source ", 6, v))
                return fail(error, bad + ": no source camera."), header;
            if (v[0] != std::floor(v[0]) || v[1] != std::floor(v[1]) || v[0] < 1 || v[1] < 1 || v[0] > 1e6 || v[1] > 1e6)
                return fail(error, bad + ": the picture size is not whole pixels."), header;
            header.source.width = int(v[0]);
            header.source.height = int(v[1]);
            header.source.fx = v[2];
            header.source.fy = v[3];
            header.source.cx = v[4];
            header.source.cy = v[5];
            source = true;
        } else if (startsWith(line, "comment fugue pivot ")) {
            if (!numbers(line, "comment fugue pivot ", 1, v))
                return fail(error, bad + ": no pivot depth."), header;
            header.source.pivot = v[0];
            pivot = true;
        } else if (startsWith(line, "comment") || startsWith(line, "obj_info")) {
            continue; // another tool's note, or the maker's (`comment fugue reconstruct {...}`)
        } else if (startsWith(line, "element ")) {
            if (vertex) // the points must be the file's only element
                return fail(error, bad + ": it has more than points."), header;
            if (!numbers(line, "element vertex ", 1, v) || v[0] < 0 || v[0] != std::floor(v[0]))
                return fail(error, bad + ": no point count."), header;
            if (v[0] > double(kMaxPoints))
                return fail(error, "The point cloud " + path + " has more than 64 million points."), header;
            header.count = std::uint64_t(v[0]);
            vertex = true;
        } else if (startsWith(line, "property ") && vertex) {
            std::istringstream words(line.substr(9));
            std::string type, name, extra;
            words >> type >> name;
            const int bytes = scalarBytes(type);
            if (bytes == 0 || name.empty() || (words >> extra)) // a list, or a type PLY does not have
                return fail(error, bad + ": its points have a property that is not a number (" + line.substr(9) + ")."), header;
            const bool isFloat = type == "float" || type == "float32", isByte = type == "uchar" || type == "uint8";
            int *at = name == "x" && isFloat ? &x : name == "y" && isFloat ? &y : name == "z" && isFloat ? &z
                      : name == "red" && isByte ? &red : name == "green" && isByte ? &green : name == "blue" && isByte ? &blue
                      : name == "confidence" && isFloat ? &confidence : nullptr;
            if (at && *at < 0)
                *at = stride;
            stride += bytes;
        } else {
            return fail(error, bad + "."), header;
        }
    }
    if (!version)
        return fail(error, bad + ": no \"comment fugue points 1\" line."), header;
    if (!source)
        return fail(error, bad + ": no source camera."), header;
    if (!pivot)
        return fail(error, bad + ": no pivot depth."), header;
    if (!header.source.valid())
        return fail(error, bad + ": its camera has no size, focal length or pivot."), header;
    if (!vertex)
        return fail(error, bad + ": no point count."), header;
    if (x < 0 || y < 0 || z < 0 || red < 0 || green < 0 || blue < 0)
        return fail(error, bad + ": its points are not x, y, z (float) and red, green, blue (uchar)."), header;
    header.stride = stride;
    header.x = x;
    header.y = y;
    header.z = z;
    header.red = red;
    header.green = green;
    header.blue = blue;
    header.confidence = confidence;
    header.dataOffset = offset;
    in.seekg(0, std::ios::end);
    const std::uint64_t size = std::uint64_t(in.tellg());
    if (size != offset + header.count * std::uint64_t(stride))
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
    const std::size_t stride = std::size_t(header.stride);
    std::vector<unsigned char> bytes(header.count * stride);
    if (!in.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(bytes.size())))
        return fail(error, "Cannot read the point cloud " + path + "."), cloud;
    const auto floatAt = [](const unsigned char *b) {
        const std::uint32_t word = std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16 | std::uint32_t(b[3]) << 24;
        float value = 0;
        std::memcpy(&value, &word, 4);
        return value;
    };
    cloud.source = header.source;
    cloud.xyz.resize(header.count * 3);
    cloud.rgb.resize(header.count * 3);
    if (header.confidence >= 0)
        cloud.confidence.resize(header.count);
    const int axes[3] = {header.x, header.y, header.z}, colours[3] = {header.red, header.green, header.blue};
    for (std::size_t i = 0; i < header.count; ++i) {
        const unsigned char *p = bytes.data() + i * stride;
        for (int c = 0; c < 3; ++c) {
            cloud.xyz[i * 3 + size_t(c)] = floatAt(p + axes[c]);
            cloud.rgb[i * 3 + size_t(c)] = p[colours[c]];
        }
        if (header.confidence >= 0)
            cloud.confidence[i] = floatAt(p + header.confidence);
    }
    if (header.count > 0) // a cloud made on a coarser grid than the photo's pixels: each point stands for more of them
        cloud.source.spacing = std::sqrt(double(cloud.source.width) * cloud.source.height / double(header.count));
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
