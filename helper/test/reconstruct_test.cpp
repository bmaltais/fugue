// image.reconstruct's pure parts (helper/src/reconstruct.h): Pillow's bicubic resize and alpha composite (the
// expected bytes are Pillow 13's), VGGT's input square, the camera from the pose encoding, the points and their
// intrinsics in source pixels, the PLY file, and the check of an .onnx file's inputs and outputs. No ONNX Runtime,
// no model, no GPU.
// Run: cmake --build build-helper-<backend> --target fugue-helper-reconstruct-test && ctest --test-dir build-helper-<backend> -R reconstruct

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

#include "onnx_stage.h"
#include "reconstruct.h"

using namespace fugue_helper;
using json = nlohmann::json;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

bool near(double a, double b, double tolerance = 1e-6) { return std::fabs(a - b) <= tolerance * std::max(1.0, std::fabs(b)); }

// ---- a protobuf writer for hand-made .onnx files ----
std::string varint(uint64_t v) {
    std::string s;
    do {
        uint8_t byte = v & 0x7f;
        v >>= 7;
        if (v)
            byte |= 0x80;
        s += char(byte);
    } while (v);
    return s;
}
std::string field(uint32_t number, const std::string &bytes) { return varint((uint64_t(number) << 3) | 2) + varint(bytes.size()) + bytes; }
std::string number(uint32_t n, uint64_t v) { return varint(uint64_t(n) << 3) + varint(v); }

// ValueInfoProto of a tensor: dims of -1 are named ("N").
std::string value(const std::string &name, int elemType, const std::vector<int64_t> &dims) {
    std::string shape;
    for (int64_t d : dims)
        shape += field(1, d < 0 ? field(2, "N") : number(1, uint64_t(d)));
    const std::string tensor = number(1, uint64_t(elemType)) + field(2, shape);
    return field(1, name) + field(2, field(1, tensor));
}
std::string externalInitializer(const std::string &name, const std::string &location) {
    std::string t = number(1, 4) + number(2, 10) + field(8, name);
    t += field(13, field(1, "location") + field(2, location));
    t += field(13, field(1, "offset") + field(2, "0"));
    t += number(14, 1);
    return t;
}
// A ModelProto: ir_version, an opset, a producer, then the graph.
std::string model(const std::string &graph) {
    return number(1, 8) + field(2, "test") + field(8, field(1, "") + number(2, 17)) + field(7, graph);
}
OnnxGraph read(const std::string &bytes) {
    std::istringstream in(bytes);
    return readOnnxGraph(in, bytes.size());
}
std::string vggtGraph(const std::string &extra = {}) {
    std::string g = field(1, "node bytes, skipped") + field(2, "main_graph");
    g += field(11, value("input_images", 1, {-1, 3, 518, 518}));
    for (const char *name : {"pose_enc", "depth", "depth_conf", "world_points", "world_points_conf", "images"})
        g += field(12, value(name, 10, {-1, 1, 518, 518}));
    g += field(5, externalInitializer("aggregator.weight", "vggt_fp16.onnx_data"));
    g += field(5, externalInitializer("head.weight", "vggt_fp16.onnx_data"));
    return g + extra;
}

} // namespace

// A graph in one folder and its weights in another are put side by side in a folder of their own, once.
void stageTest() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path() / ("fugue-stage-test-" + std::to_string(::getpid()));
    fs::remove_all(base, ec);
    fs::create_directories(base / "models", ec);
    fs::create_directories(base / "cache" / "vggt", ec);
    const auto write = [](const fs::path &file, const std::string &text) { std::ofstream(file, std::ios::binary) << text; };
    write(base / "models" / "g.onnx", "graph");
    write(base / "cache" / "vggt" / "g.onnx_data", "weights");
    OnnxGraph graph;
    graph.externalFiles = {"g.onnx_data"};
    expect(weightsMissingBeside(base / "models" / "g.onnx", graph) == std::vector<std::string>{"g.onnx_data"}, "the weights are not beside the graph");
    expect(weightsMissingBeside(base / "cache" / "vggt" / "g.onnx", graph).empty(), "beside it, none is missing");
    std::string why;
    const std::vector<std::pair<std::string, fs::path>> weights{{"g.onnx_data", base / "cache" / "vggt" / "g.onnx_data"}};
    const std::string staged = stageOnnx(base / "cache" / ".staged", base / "models" / "g.onnx", weights, why);
    expect(!staged.empty() && why.empty(), "a staged graph");
    expect(weightsMissingBeside(staged, graph).empty(), "its weights are beside it");
    expect(fs::file_size(fs::path(staged).parent_path() / "g.onnx_data", ec) == 7 && fs::file_size(staged, ec) == 5, "both are whole");
    expect(!fs::is_symlink(fs::path(staged).parent_path() / "g.onnx_data", ec), "a link that stays in its folder, never a symlink out of it");
    expect(stageOnnx(base / "cache" / ".staged", base / "models" / "g.onnx", weights, why) == staged, "the same files find their folder again");
    write(base / "cache" / "vggt" / "g.onnx_data", "other weights");
    const std::string again = stageOnnx(base / "cache" / ".staged", base / "models" / "g.onnx", weights, why);
    expect(!again.empty() && again != staged, "a changed weights file gets a folder of its own");
    // A folder not used for a while is removed with the next staging.
    fs::last_write_time(fs::path(staged).parent_path(), fs::file_time_type::clock::now() - std::chrono::hours(24 * 30), ec);
    stageOnnx(base / "cache" / ".staged", base / "models" / "g.onnx", weights, why);
    expect(!fs::exists(staged, ec), "a folder unused for a week is removed");
    // A weights file that cannot be read: the reason is kept in the message.
    std::string failWhy;
    fs::remove(base / "cache" / "vggt" / "g.onnx_data", ec);
    expect(stageOnnx(base / "cache" / ".staged2", base / "models" / "g.onnx", weights, failWhy).empty() && failWhy.find("No such file") != std::string::npos,
           "a failed placing keeps its cause");
    fs::remove_all(base, ec);
}

int main() {
    // ---- Pillow's bicubic resize (Image.resize(size, BICUBIC) on this 7 x 5 picture, Pillow 13.0.0) ----
    const std::vector<uint8_t> src = {0, 0, 5, 37, 255, 5, 74, 0, 5, 111, 255, 5, 148, 0, 5, 185, 255, 5, 222, 0, 5, 11, 255, 5, 48, 0, 34, 85, 255, 63, 122, 0, 92, 159, 255, 121, 196, 0, 150, 233, 255, 179, 22, 0, 5, 59, 255, 63, 96, 0, 121, 133, 255, 179, 170, 0, 237, 207, 255, 39, 244, 0, 97, 33, 255, 5, 70, 0, 92, 107, 255, 179, 144, 0, 10, 181, 255, 97, 218, 0, 184, 255, 255, 15, 44, 0, 5, 81, 255, 121, 118, 0, 237, 155, 255, 97, 192, 0, 213, 229, 255, 73, 10, 0, 189};
    expect(resizeBicubic(src.data(), 7, 5, 3, 2) ==
               std::vector<uint8_t>{36, 126, 23, 120, 128, 79, 207, 126, 90, 62, 126, 78, 148, 128, 141, 196, 126, 120},
           "a reduction matches Pillow byte for byte");
    expect(resizeBicubic(src.data(), 7, 5, 11, 8) ==
               std::vector<uint8_t>{0, 0, 5, 12, 118, 4, 39, 255, 3, 63, 35, 1, 86, 70, 0, 110, 255, 0, 134, 70, 0, 157, 35, 0, 181, 255, 0, 208, 118, 0, 224, 0, 0, 3, 114, 4, 17, 127, 9, 44, 141, 16, 68, 119, 22, 91, 122, 29, 115, 141, 35, 139, 122, 40, 162, 119, 51, 186, 141, 66, 213, 127, 75, 229, 114, 79, 9, 252, 3, 25, 136, 17, 52, 9, 39, 76, 206, 58, 99, 177, 78, 123, 3, 98, 147, 177, 118, 170, 206, 135, 194, 9, 147, 221, 136, 169, 237, 252, 183, 15, 59, 2, 32, 123, 23, 59, 193, 58, 83, 84, 88, 106, 100, 127, 130, 196, 171, 154, 100, 218, 177, 84, 186, 201, 193, 70, 228, 123, 94, 244, 59, 136, 22, 59, 1, 38, 123, 29, 65, 193, 78, 89, 84, 126, 112, 100, 140, 136, 196, 137, 160, 100, 191, 183, 84, 180, 207, 193, 82, 239, 123, 60, 255, 59, 62, 29, 252, 0, 45, 136, 36, 72, 9, 99, 96, 206, 170, 119, 177, 125, 143, 3, 14, 167, 177, 58, 190, 206, 129, 214, 9, 184, 245, 136, 88, 255, 252, 1, 37, 114, 0, 53, 127, 44, 80, 141, 122, 104, 119, 208, 127, 122, 166, 151, 141, 54, 175, 122, 121, 202, 119, 160, 228, 141, 127, 158, 127, 117, 101, 114, 115, 42, 0, 0, 58, 118, 48, 85, 255, 135, 109, 35, 228, 132, 70, 199, 156, 255, 103, 180, 70, 188, 210, 35, 190, 236, 255, 69, 93, 118, 136, 0, 0, 211},
           "an enlargement matches Pillow, the negative lobes clipped");
    expect(resizeBicubic(src.data(), 7, 5, 7, 3) ==
               std::vector<uint8_t>{4, 106, 5, 41, 149, 15, 78, 106, 26, 115, 149, 44, 152, 106, 54, 189, 149, 64, 226, 106, 82, 22, 126, 5, 59, 129, 63, 96, 126, 121, 133, 129, 125, 170, 126, 183, 207, 129, 102, 254, 126, 97, 40, 106, 5, 77, 149, 111, 114, 106, 216, 151, 149, 58, 188, 106, 164, 225, 149, 120, 112, 106, 112},
           "only the side that changes is resampled");
    expect(resizeBicubic(src.data(), 7, 5, 7, 5) == src, "the same size is the same picture");

    // Alpha over white: Image.alpha_composite(white, rgba).convert("RGB"), as (value, alpha) -> result.
    const int alpha[][3] = {{0, 0, 255}, {200, 0, 255}, {10, 1, 254}, {128, 128, 191}, {255, 77, 255}, {3, 254, 4}, {77, 255, 77}, {250, 3, 255}};
    bool composited = true;
    for (const auto &c : alpha) {
        const uint8_t px[4] = {uint8_t(c[0]), uint8_t(c[0]), uint8_t(c[0]), uint8_t(c[1])};
        composited = composited && overWhite(px, 1)[0] == c[2];
    }
    expect(composited, "a transparent part is white as Pillow composites it");

    // ---- the input square ----
    const VggtGrid wide = vggtGrid(832, 480);
    expect(wide.width == 518 && wide.height == 294 && wide.left == 0 && wide.top == 112, "832 x 480 is 518 x 294, 112 white rows above");
    const VggtGrid tall = vggtGrid(480, 832);
    expect(tall.width == 294 && tall.height == 518 && tall.left == 112 && tall.top == 0, "a portrait the same, turned");
    const VggtGrid thin = vggtGrid(4000, 10);
    expect(thin.width == 518 && thin.height == 14 && thin.top == 252, "a sliver keeps one patch of rows");
    const VggtGrid square = vggtGrid(1000, 1000);
    expect(square.width == 518 && square.height == 518 && square.left == 0 && square.top == 0, "a square fills the square");

    std::vector<uint8_t> picture(20 * 10 * 3);
    for (size_t i = 0; i < picture.size(); ++i)
        picture[i] = uint8_t(i * 7 % 256);
    const VggtInput in = vggtInput(picture.data(), 20, 10);
    const size_t plane = 518 * 518;
    expect(in.grid.width == 518 && in.grid.height == 252 && in.grid.top == 133, "20 x 10 is 518 x 252: 18.5 patches round half to even, as Python's round");
    expect(in.chw.size() == plane * 3 && in.chw[0] == 1.0f && in.chw[plane * 2 + 132 * 518 + 517] == 1.0f &&
               in.chw[plane * 3 - 1] == 1.0f,
           "the margins are white (1.0)");
    expect(in.chw[plane + 133 * 518 + 3] == float(in.rgb[3 * 3 + 1]) / 255.0f, "the picture is its resized bytes over 255, channel-first");
    expect(in.rgb.size() == size_t(518) * 252 * 3, "the points' colours are the resized picture");

    // ---- the camera and the points ----
    float pose[9] = {0, 0, 0, 0, 0, 0, 1, 0.6543f, 0.6562f}; // fov_h, fov_w in radians (the nook photo's)
    double fx = 0, fy = 0;
    vggtFocal(pose, fx, fy);
    expect(near(fx, 259.0 / std::tan(0.6562f / 2.0)) && near(fy, 259.0 / std::tan(0.6543f / 2.0)), "fx from fov_w, fy from fov_h");

    std::vector<float> depth(plane, 2.0f), conf(plane, 3.0f);
    depth[(133 + 1) * 518 + 0] = std::nanf(""); // grid (1, 0)
    depth[(133 + 2) * 518 + 0] = -1.0f;         // grid (2, 0)
    depth[(133 + 3) * 518 + 0] = 8.0f;          // grid (3, 0)
    depth[(133 + 4) * 518 + 0] = 0.5f;          // grid (4, 0)
    depth[132 * 518] = 100.0f;                  // a margin pixel: not a point
    for (int i = 100; i < 151; ++i)             // the middle fifth of the 518 x 252 grid on each axis: the pivot's depth
        for (int j = 207; j < 310; ++j)
            depth[size_t(i + 133) * 518 + j] = 3.0f;
    const PointCloud cloud = vggtPoints(in, depth.data(), conf.data(), pose, 20, 10);
    expect(cloud.gridWidth == 518 && cloud.gridHeight == 252 && cloud.confidence.size() == size_t(518) * 252 &&
               cloud.xyz.size() == cloud.confidence.size() * 3,
           "one point per pixel of the grid, margins left out");
    expect(cloud.invalid == 2 && cloud.confidence[518] == 0.0f && cloud.confidence[2 * 518] == 0.0f && cloud.xyz[518 * 3 + 2] == 1.0f,
           "a depth that is not a finite positive number stays on the grid at depth 1 with confidence 0");
    expect(cloud.depthMin == 0.5 && cloud.depthMax == 8.0 && cloud.depthMedian == 2.0, "the depth range leaves the margins and bad depths out");
    expect(cloud.pivot == 3.0, "the pivot is the median depth of the middle of the picture");
    // The point at grid (row 0, column 0): u = 0, v = 133 in the square, depth 2.
    expect(near(cloud.xyz[0], (0 - 259.0) / fx * 2) && near(cloud.xyz[1], (133 - 259.0) / fy * 2) && cloud.xyz[2] == 2.0f,
           "a point is its depth unprojected with the square's camera (x right, y down, z forward)");
    // The intrinsics in the source's pixels: each point projects onto the source pixel its grid pixel was sampled at.
    const double sx = 20.0 / 518, sy = 10.0 / 252;
    expect(near(cloud.fx, fx * sx) && near(cloud.fy, fy * sy), "fx, fy scaled to the source");
    bool projects = true;
    for (const auto &[i, j] : std::vector<std::pair<int, int>>{{0, 0}, {10, 300}, {251, 517}, {126, 259}}) {
        const size_t p = size_t(i) * 518 + j;
        const double u = cloud.fx * cloud.xyz[p * 3] / cloud.xyz[p * 3 + 2] + cloud.cx;
        const double v = cloud.fy * cloud.xyz[p * 3 + 1] / cloud.xyz[p * 3 + 2] + cloud.cy;
        projects = projects && near(u, (j + 0.5) * sx - 0.5, 1e-4) && near(v, (i + 0.5) * sy - 0.5, 1e-4);
    }
    expect(projects, "a point projects onto (j + 0.5) * width / grid_width - 0.5 with the header's camera");
    expect(cloud.rgb[0] == in.rgb[0] && cloud.confidence[0] == 3.0f, "colour and confidence of the grid pixel");

    // ---- the PLY ----
    const std::string ply = pointCloudPly(cloud, "cuda");
    const size_t end = ply.find("end_header\n");
    expect(ply.rfind("ply\nformat binary_little_endian 1.0\ncomment fugue points 1\ncomment fugue source 20 10 ", 0) == 0 && end != std::string::npos,
           "a binary little-endian PLY that starts as the fugue/points file");
    expect(ply.find("\ncomment fugue pivot 3\ncomment fugue reconstruct {") != std::string::npos, "the pivot, then the reconstruct line");
    double fxRead = 0, cxRead = 0;
    int wRead = 0, hRead = 0;
    expect(std::sscanf(ply.c_str() + ply.find("comment fugue source "), "comment fugue source %d %d %lf %*f %lf", &wRead, &hRead, &fxRead, &cxRead) == 4 &&
               wRead == 20 && hRead == 10 && fxRead == cloud.fx && cxRead == cloud.cx,
           "the source line carries the camera exactly (17 digits)");
    expect(ply.size() == end + 11 + cloud.confidence.size() * 19, "19 bytes a point after the header");
    const size_t line = ply.find("comment fugue reconstruct ") + 26;
    const json header = json::parse(ply.substr(line, ply.find('\n', line) - line), nullptr, false);
    expect(header.is_object() && header["width"] == 20 && header["height"] == 10 && header["grid_width"] == 518 && header["grid_height"] == 252 &&
               header["points"] == 518 * 252 && header["device"] == "cuda" && near(header["fx"].get<double>(), cloud.fx) &&
               near(header["cx"].get<double>(), cloud.cx) && header["depth_max"] == 8.0 && header["pose_encoding"].size() == 9 &&
               header["pivot"] == 3.0,
           "the header line is the JSON of the cloud");
    expect(ply.find("element vertex 130536\nproperty float x\nproperty float y\nproperty float z\nproperty uchar red\nproperty uchar green\n"
                    "property uchar blue\nproperty float confidence\nend_header\n") != std::string::npos,
           "the vertex layout");
    float x0 = 0, c1 = 0;
    std::memcpy(&x0, ply.data() + end + 11, 4);
    std::memcpy(&c1, ply.data() + end + 11 + 19 + 15, 4);
    expect(x0 == cloud.xyz[0] && c1 == cloud.confidence[1] && uint8_t(ply[end + 11 + 12]) == cloud.rgb[0], "the vertices in grid order");

    // ---- the .onnx check ----
    const OnnxGraph good = read(model(vggtGraph()));
    expect(good.ok && good.inputs.size() == 1 && good.inputs[0].name == "input_images" && good.inputs[0].dims == std::vector<int64_t>{-1, 3, 518, 518} &&
               good.outputs.size() == 6 && good.outputs[1].name == "depth" && good.outputs[1].elemType == 10,
           "the inputs and outputs of a VGGT export, read from its protobuf");
    expect(good.externalFiles == std::vector<std::string>{"vggt_fp16.onnx_data"}, "its weights file, named once");
    expect(vggtGraphError(good).empty(), "a VGGT export passes");

    // An older exporter lists the weights among the inputs.
    const OnnxGraph listed = read(model(vggtGraph(field(11, value("aggregator.weight", 10, {4})))));
    expect(listed.inputs.size() == 1 && vggtGraphError(listed).empty(), "an initializer listed as an input is not an input");

    std::string other = field(11, value("pixel_values", 1, {1, 3, 1024, 1024})) + field(12, value("mask", 1, {1, 1, 1024, 1024}));
    const std::string otherError = vggtGraphError(read(model(other)));
    expect(otherError.find("not a VGGT model") == 0 && otherError.find("pixel_values") != std::string::npos, "another model's input is named");
    other = field(11, value("input_images", 1, {-1, 3, 518, 518})) + field(12, value("depth", 1, {-1}));
    expect(vggtGraphError(read(model(other))) == "not a VGGT model: it has no output pose_enc, depth_conf", "missing outputs are listed");
    other = field(11, value("input_images", 7, {-1, 3, 518, 518}));
    expect(!vggtGraphError(read(model(other))).empty(), "integer images are not VGGT's");
    expect(vggtGraphError(read("this is not a protobuf at all")).find("not an ONNX model") == 0, "a text file is not an ONNX model");
    expect(vggtGraphError(read(model(vggtGraph()).substr(0, 60))).find("not an ONNX model") == 0, "a cut file is not either");
    expect(vggtGraphError(read(std::string("\x0a\xff\xff\xff\xff\x0f", 6))).find("not an ONNX model") == 0, "a length past the end is refused");

    expect(safeExternalLocation("vggt_fp16.onnx_data") && safeExternalLocation("weights/part1.bin"), "a name or a path inside the folder");
    expect(!safeExternalLocation("/etc/passwd") && !safeExternalLocation("../x") && !safeExternalLocation("a/../../x") &&
               !safeExternalLocation("") && !safeExternalLocation("a//b"),
           "an absolute path or one that climbs out is refused");

    // ---- the file names and a graph's weights in one folder ----
    expect(isOnnxFileName("a/M.ONNX") && isOnnxFileName("w.Onnx.Data") && isOnnxFileName("w.onnx_DATA") && isOnnxFileName("v.onnx_data"),
           "an ONNX name in any letter case");
    expect(!isOnnxFileName("m.safetensors") && !isOnnxFileName(".onnx") && !isOnnxFileName("m.onnx.bak"), "another name or a bare extension is not");
    expect(isOnnxGraphName("x/M.ONNX") && !isOnnxGraphName("m.onnx_data"), "a graph is .onnx only");
    stageTest();

    expect(reconstructImageError(832, 480).empty() && reconstructImageError(1, 1).empty(), "any picture up to the limit");
    expect(!reconstructImageError(16385, 10).empty() && !reconstructImageError(0, 5).empty(), "an empty or too large picture is refused");

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
