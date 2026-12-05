// image.object3d's pure parts (helper/src/object3d.h): the preprocessing against Pillow's bytes (Pillow 13), the
// sampler, the octree against the numpy reference of the spike (values copied here), the splat and its camera, and
// the checks of the .onnx files. No ONNX Runtime, no model, no GPU.
// Run: cmake --build build-helper-<backend> --target fugue-helper-object3d-test && ctest --test-dir build-helper-<backend> -R object3d

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "object3d.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

bool near(double a, double b, double tolerance = 1e-6) { return std::fabs(a - b) <= tolerance * std::max(1.0, std::fabs(b)); }

uint64_t fnv(const std::vector<uint8_t> &bytes) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const uint8_t b : bytes)
        h = (h ^ b) * 0x100000001b3ull;
    return h;
}

void preprocessing() {
    // 6 x 4 with a soft left edge, enlarged to 9 x 7 as Pillow does it (premultiplied).
    std::vector<uint8_t> small(6 * 4 * 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 6; ++x) {
            uint8_t *p = &small[(y * 6 + x) * 4];
            p[0] = uint8_t(x * 40 + y * 7);
            p[1] = uint8_t(x * 13 + y * 60);
            p[2] = uint8_t(200 - x * 20);
            p[3] = x == 0 ? 0 : x == 1 ? 90 : 255;
        }
    const std::vector<uint8_t> up = resizeLanczosRgba(small.data(), 6, 4, 9, 7);
    expect(up.size() == 9 * 7 * 4 && std::vector<uint8_t>(up.begin(), up.begin() + 12) == std::vector<uint8_t>{1, 0, 0, 0, 10, 0, 201, 24, 48, 12, 177, 121} &&
               std::vector<uint8_t>(up.end() - 4, up.end()) == std::vector<uint8_t>{225, 251, 99, 255},
           "Lanczos on RGBA gives Pillow's bytes");
    expect(resizeLanczosRgba(small.data(), 6, 4, 6, 4) == small, "the same size is a copy");

    // 64 x 48, an object touching the right with a half-transparent side: the crop reaches above and past the picture.
    std::vector<uint8_t> big(64 * 48 * 4, 0);
    for (int y = 0; y < 48; ++y)
        for (int x = 0; x < 64; ++x) {
            uint8_t *p = &big[(y * 64 + x) * 4];
            p[0] = uint8_t(x * 4);
            p[1] = uint8_t(y * 5);
            p[2] = uint8_t((x + y) * 3);
            p[3] = x >= 20 && x < 60 && y >= 5 && y < 44 ? (x >= 22 && x < 58 ? 255 : 128) : 0;
        }
    const ObjectInput in = objectInput(big.data(), 64, 48);
    expect(in.error.empty() && in.rgb.size() == 3u * 1024 * 1024 && fnv(in.rgb) == 0xa6177bb916e3d4a9ull,
           "preprocess_image: the 1024 square is Pillow's to the byte");
    const double sx = 64.0 / 1365, sy = 48.0 / 1024;
    expect(near(in.crop[0], 283 * sx) && near(in.crop[1], -47 * sy) && near(in.crop[2], 1421 * sx) && near(in.crop[3], 1091 * sy),
           "the crop square in the picture's pixels");
    expect(in.chw.size() == in.rgb.size() && in.chw[512 * 1024 + 512] == in.rgb[(512 * 1024 + 512) * 3] / 255.0f &&
               in.chw[2 * 1024 * 1024 + 512 * 1024 + 512] == in.rgb[(512 * 1024 + 512) * 3 + 2] / 255.0f,
           "planes of 0..1");

    for (std::size_t i = 3; i < big.size(); i += 4)
        big[i] = 255;
    expect(objectInput(big.data(), 64, 48).error.find("transparency") != std::string::npos, "an opaque picture is refused");
    for (std::size_t i = 3; i < big.size(); i += 4)
        big[i] = 0;
    expect(objectInput(big.data(), 64, 48).error.find("no object") != std::string::npos, "an empty one too");
    expect(objectImageError(4000, 3000).empty() && !objectImageError(0, 4).empty() && !objectImageError(20000, 20000).empty() &&
               !objectImageError(9000, 8000).empty() && !objectImageError(900, 100).empty() && objectImageError(800, 100).empty(),
           "the picture's limits");
}

void sampler() {
    const std::vector<double> t = flowSchedule(4);
    expect(t.size() == 5 && near(t[0], 1) && near(t[1], 0.9) && near(t[2], 0.75) && near(t[3], 0.5) && near(t[4], 0),
           "the shifted schedule");
    // A velocity of 2 conditioned and 1 not: guidance 3 gives 4, over a total time of 1.
    FlowState x{{10, 20}, {5}};
    std::vector<float> times;
    int calls = 0;
    const bool done = sampleFlow(x, 4, 3.0, [&](FlowState &at, float time, bool conditioned, FlowState &v) {
        ++calls;
        if (conditioned)
            times.push_back(time);
        v.latent.assign(at.latent.size(), conditioned ? 2.0f : 1.0f);
        v.camera.assign(at.camera.size(), conditioned ? 2.0f : 1.0f);
        return true;
    });
    expect(done && calls == 8 && times == std::vector<float>{1000, 900, 750, 500} && near(x.latent[0], 6) && near(x.latent[1], 16) &&
               near(x.camera[0], 1),
           "Euler steps with guidance");
    calls = 0;
    sampleFlow(x, 2, 1.0, [&](FlowState &at, float, bool, FlowState &v) {
        ++calls;
        v = at;
        return true;
    });
    expect(calls == 2, "guidance 1 asks for no second velocity");
    expect(!sampleFlow(x, 2, 1.0, [](FlowState &, float, bool, FlowState &) { return false; }), "a stopped run");

    const std::vector<float> a = gaussianNoise(42, Noise::Latent, 100001);
    double sum = 0, squares = 0;
    for (const float v : a) {
        sum += v;
        squares += double(v) * v;
    }
    expect(a == gaussianNoise(42, Noise::Latent, 100001) && a != gaussianNoise(43, Noise::Latent, 100001) &&
               a != gaussianNoise(42, Noise::Vae, 100001) && std::fabs(sum / a.size()) < 0.02 && std::fabs(squares / a.size() - 1) < 0.02,
           "seeded normal noise");
}

void octree() {
    // The reference's made-up logits, in float as numpy computes them.
    const auto logits = [](std::vector<float> &parents, int resolution, std::vector<float> &out) {
        for (std::size_t i = 0; i < parents.size(); i += 3)
            for (int k = 0; k < 8; ++k) {
                const float sum = ((parents[i] * 7.0f + parents[i + 1] * 3.0f) + parents[i + 2] * 5.0f) + float(k * 0.37);
                float m = std::fmod(sum * float(resolution), 3.0f);
                if (m < 0)
                    m += 3.0f;
                out.push_back(m - 1.0f);
            }
        return true;
    };
    std::vector<float> points;
    std::string error;
    const bool ok = octreePoints(logits, 50, 42, points, error);
    double sum = 0;
    for (const float v : points)
        sum += v;
    const float first[9] = {0.30997323989868164f, 0.338285356760025f,   0.40752261877059937f, 0.984331488609314f, 0.0394597128033638f,
                            0.0017086949665099382f, 0.7631818056106567f, 0.1180790364742279f,  0.26293662190437317f};
    expect(ok && points.size() == 150 && std::equal(first, first + 9, points.begin()) && points.back() == 0.9894476532936096f &&
               near(sum, 77.7337894665543, 1e-9),
           "the octree's points are the reference's");
    std::vector<float> again;
    octreePoints(logits, 50, 43, again, error);
    expect(again.size() == 150 && again != points, "another seed, other points");
    expect(!octreePoints(
               [](std::vector<float> &, int, std::vector<float> &out) {
                   out.assign(8, NAN);
                   return true;
               },
               4, 1, points, error) &&
               !error.empty(),
           "logits that are not numbers are refused");
    const float even[8] = {};
    const auto split = splitCounts(even, 16, 0.5f);
    expect(split == std::array<uint32_t, 8>{2, 2, 2, 2, 2, 2, 2, 2}, "equal logits split evenly");
    expect(roundedGaussians(262144) == 262144 && roundedGaussians(32768 + 15) == 32768 && roundedGaussians(32768 + 17) == 32800,
           "multiples of 32");
}

void splatAndCamera() {
    // A Gaussian elongated along the model's x, turned 90 degrees about its z (long axis then along model y).
    const float h = float(std::sqrt(0.5));
    const splats::Cloud cloud = objectCloud({1, 2, 3}, {1, 0, -1}, {0.25f}, {0.5f, 0.1f, 0.1f}, {2 * h, 0, 0, 2 * h});
    expect(cloud.xyz == std::vector<float>{1, -3, 2}, "the saved frame: (x, -z, y)");
    // Its long axis in the file: R(q) applied to (1, 0, 0) is the model's y, which is the file's z.
    const float w = cloud.rotation[0], x = cloud.rotation[1], y = cloud.rotation[2], z = cloud.rotation[3];
    expect(near(1 - 2 * (y * y + z * z), 0, 1e-5) && near(2 * (x * y + w * z), 0, 1e-5) && near(2 * (x * z - w * y), 1, 1e-5),
           "the quaternion turns with it");
    expect(near(cloud.colour[0], 0.5 + 0.28209479177387814) && near(cloud.colour[1], 0.5), "colour from the coefficient");

    // The trial's teacup: camera.json's raw numbers and its predicted camera.
    const float raw[5] = {0.9507702589035034f, 0.0005828142166137695f, 0.3319462537765503f, 0.2453463077545166f, 0.941987931728363f};
    const ObjectCamera camera = objectCamera(raw);
    expect(near(camera.yaw, 89.96487817077055, 1e-5) && near(camera.pitch, 19.24582931407064, 1e-5) &&
               near(camera.distance, 4.0758714045966355, 1e-5) && near(camera.fov, 26.02666042598101, 1e-5),
           "the predicted camera");
    const float far[5] = {0, 1, 0, 0, 1};
    expect(near(objectCamera(far).distance, 1000) && near(objectCamera(far).yaw, 0), "an orthographic one");

    const std::string path = (std::filesystem::temp_directory_path() / "fugue-object3d-test.ply").string();
    std::string error;
    const std::string comment = objectComment(camera, 640, 480, {-1, 2, 300, 303}, 7, 20, 3.0);
    expect(splats::write(path, cloud, &error, {comment}), "the splat is written " + error);
    const splats::Cloud back = splats::read(path, &error);
    expect(error.empty() && back.count() == 1 && back.xyz == cloud.xyz, "and read back with the comment in its header");
    std::FILE *file = std::fopen(path.c_str(), "rb");
    char head[1024] = {};
    const std::size_t got = file ? std::fread(head, 1, sizeof head - 1, file) : 0;
    if (file)
        std::fclose(file);
    const std::string text(head, got);
    const std::size_t at = text.find("comment fugue splat ");
    const nlohmann::json line = at == std::string::npos
                                    ? nlohmann::json()
                                    : nlohmann::json::parse(text.substr(at + 20, text.find('\n', at) - at - 20), nullptr, false);
    expect(line.is_object() && line.value("fugue_splat", 0) == 1 && line.value("seed", 0) == 7 && line["crop"].size() == 4 &&
               near(line["camera"].value("yaw", 0.0), camera.yaw),
           "the camera and the crop in the header");
    expect(!splats::write(path, cloud, &error, {"two\nlines"}), "a comment is one line");
    std::filesystem::remove(path);
}

void graphs() {
    const auto good = [](ObjectGraph which) {
        OnnxGraph graph;
        graph.ok = true;
        for (const WantedValue &v : wantedGraph(which).inputs)
            graph.inputs.push_back({v.name, v.elemType, v.dims});
        for (const char *name : wantedGraph(which).outputs)
            graph.outputs.push_back({name, 1, {}});
        return graph;
    };
    bool all = true;
    for (int i = 0; i < 5; ++i)
        all = all && objectGraphError(good(ObjectGraph(i)), ObjectGraph(i)).empty();
    expect(all, "the five graphs");
    expect(!objectGraphError(good(ObjectGraph::Dinov3), ObjectGraph::Flow).empty() &&
               !objectGraphError(good(ObjectGraph::Gs), ObjectGraph::Octree).empty() && !objectGraphError({}, ObjectGraph::Vae).empty(),
           "another file is refused");
    OnnxGraph flow = good(ObjectGraph::Flow);
    flow.inputs[0].dims = {-1, 8192, 16};
    expect(objectGraphError(flow, ObjectGraph::Flow).empty(), "a dynamic batch fits");
    flow.inputs[0].dims = {1, 4096, 16};
    expect(!objectGraphError(flow, ObjectGraph::Flow).empty(), "another size does not");
    flow = good(ObjectGraph::Flow);
    flow.outputs.pop_back();
    expect(objectGraphError(flow, ObjectGraph::Flow).find("v_camera") != std::string::npos, "a missing output is named");
}

} // namespace

int main() {
    preprocessing();
    sampler();
    octree();
    splatAndCamera();
    graphs();
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
