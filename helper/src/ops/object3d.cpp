// Op object3d (capability image.object3d): TripoSplat through ONNX Runtime on CUDA (spec 8.1), a picture of one object to a Gaussian splat.
// Registered in registry.cpp.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "json.hpp"
#include "stb_image.h"
#include "stb_image_write.h"

#include "op.h"
#include "onnx_support.h"
#ifdef FUGUE_HELPER_ONNX
#include "../object3d.h"
#include "../onnx_image.h"
#endif
#include "../restore.h"


namespace fugue_ops {
namespace {

// image.object3d: TripoSplat through ONNX Runtime on CUDA (spec 8.1); the pure parts are object3d.h.
#ifdef FUGUE_HELPER_ONNX
struct ObjectModels {
    std::array<fs::path, 5> path; // by fugue_helper::ObjectGraph
};

struct ObjectRequest {
    uint64_t seed = 42;
    int steps = 20;
    double guidance = 3.0;
    int gaussians = fugue_helper::kGaussiansMax;
};

struct ObjectOutputs {
    std::vector<float> camera, xyz, dc, opacity, scale, rotation;
};

// One of the five sessions. Each lives only while its step runs, so the card holds one at a time.
class ObjectSession {
public:
    ObjectSession(const fs::path &model, Ort::RunOptions &run, const Hooks &hooks) : m_file(model.filename().string()), m_run(run), m_hooks(hooks) {
        cancelled();
        Ort::SessionOptions options;
        options.DisableCpuMemArena();
        try {
            appendCuda(options);
        } catch (const Ort::Exception &e) {
            fail("input_invalid", std::string("ONNX Runtime's CUDA provider did not start here (") + fugue_helper::cappedReason(e.what()) + ")");
        }
        try {
            m_session = std::make_unique<Ort::Session>(*onnxRuntime().env, model.c_str(), options);
        } catch (const Ort::Exception &e) {
            failOnnx(e, "loading " + m_file);
        }
        cancelled(); // a cancel asked during the load is heard here
    }

    // A float input over `data`, which ONNX Runtime reads and does not copy.
    Ort::Value floats(std::vector<float> &data, std::initializer_list<int64_t> shape) {
        return Ort::Value::CreateTensor<float>(m_cpu, data.data(), data.size(), shape.begin(), shape.size());
    }

    Ort::Value integer(int64_t &value) {
        const int64_t one = 1;
        return Ort::Value::CreateTensor<int64_t>(m_cpu, &value, 1, &one, 1);
    }

    std::vector<Ort::Value> run(const std::vector<const char *> &names, std::vector<Ort::Value> &inputs,
                                const std::vector<const char *> &outputs) {
        cancelled();
        try {
            return m_session->Run(m_run, names.data(), inputs.data(), inputs.size(), outputs.data(), outputs.size());
        } catch (const Ort::Exception &e) {
            cancelled();
            failOnnx(e, "running " + m_file);
        }
    }

    // An output of exactly `shape`, as floats.
    std::vector<float> output(const Ort::Value &value, const char *name, std::initializer_list<int64_t> shape) const {
        if (value.GetTensorTypeAndShapeInfo().GetShape() != std::vector<int64_t>(shape))
            fail("model_unsupported", m_file + ": its output \"" + name + "\" has another shape than TripoSplat's");
        size_t need = 1;
        for (const int64_t d : shape)
            need *= size_t(d);
        return outputFloats(value, name, need, m_file);
    }

private:
    void cancelled() const {
        if (m_hooks.cancelled && m_hooks.cancelled())
            fail("cancelled", "object3d was cancelled");
    }

    std::string m_file;
    Ort::RunOptions &m_run;
    const Hooks &m_hooks;
    Ort::MemoryInfo m_cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::unique_ptr<Ort::Session> m_session;
};

ObjectOutputs runTripoSplat(const ObjectModels &models, std::vector<float> image, const ObjectRequest &asked, const Hooks &hooks) {
    using namespace fugue_helper;
    const auto progress = [&hooks](double value) {
        if (hooks.progress)
            hooks.progress(value);
    };
    const auto path = [&models](ObjectGraph which) -> const fs::path & { return models.path[static_cast<size_t>(which)]; };
    auto since = std::chrono::steady_clock::now();
    const auto log = [&since](const char *step) {
        const auto now = std::chrono::steady_clock::now();
        std::fprintf(stderr, "fugue-helper: object3d %s: %.2f s\n", step, std::chrono::duration<double>(now - since).count());
        since = now;
    };
    constexpr int64_t side = kObjectSide, tokens = kObjectTokens, latents = kObjectLatents, channels = kObjectChannels;
    Ort::RunOptions run;
    const StopScope stop(hooks, run, "object3d");

    std::vector<float> feature1, feature2;
    {
        ObjectSession session(path(ObjectGraph::Dinov3), run, hooks);
        std::vector<Ort::Value> in;
        in.push_back(session.floats(image, {1, 3, side, side}));
        const auto out = session.run({"image"}, in, {"feature1"});
        feature1 = session.output(out[0], "feature1", {1, tokens, 1280});
    }
    log("dinov3");
    {
        ObjectSession session(path(ObjectGraph::Vae), run, hooks);
        std::vector<float> noise = gaussianNoise(asked.seed, Noise::Vae, kObjectNoise);
        std::vector<Ort::Value> in;
        in.push_back(session.floats(image, {1, 3, side, side}));
        in.push_back(session.floats(noise, {1, 32, 128, 128}));
        const auto out = session.run({"image", "noise"}, in, {"feature2"});
        feature2 = session.output(out[0], "feature2", {1, tokens, 128});
    }
    log("vae");
    progress(kObjectEncoded);

    FlowState x{gaussianNoise(asked.seed, Noise::Latent, size_t(latents) * channels),
                gaussianNoise(asked.seed, Noise::Camera, kObjectCamera)};
    {
        ObjectSession session(path(ObjectGraph::Flow), run, hooks);
        progress(kObjectFlowLoaded);
        log("flow loaded");
        std::vector<float> zero1(feature1.size(), 0.0f), zero2(feature2.size(), 0.0f), t(1);
        const int calls = asked.steps * (asked.guidance > 1 ? 2 : 1);
        int done = 0;
        sampleFlow(x, asked.steps, asked.guidance, [&](FlowState &at, float time, bool conditioned, FlowState &v) {
            t[0] = time;
            std::vector<Ort::Value> in;
            in.push_back(session.floats(at.latent, {1, latents, channels}));
            in.push_back(session.floats(at.camera, {1, 1, kObjectCamera}));
            in.push_back(session.floats(t, {1}));
            in.push_back(session.floats(conditioned ? feature1 : zero1, {1, tokens, 1280}));
            in.push_back(session.floats(conditioned ? feature2 : zero2, {1, tokens, 128}));
            const auto out = session.run({"latent", "camera", "t", "feature1", "feature2"}, in, {"v_latent", "v_camera"});
            v.latent = session.output(out[0], "v_latent", {1, latents, channels});
            v.camera = session.output(out[1], "v_camera", {1, 1, kObjectCamera});
            progress(kObjectFlowLoaded + (kObjectSampled - kObjectFlowLoaded) * ++done / calls);
            return true;
        });
    }
    log("sampling");
    const auto finite = [](float v) { return std::isfinite(v); };
    if (!std::all_of(x.latent.begin(), x.latent.end(), finite) || !std::all_of(x.camera.begin(), x.camera.end(), finite))
        fail("helper_failed", "the flow model's numbers are not finite");

    const int count = asked.gaussians / kGaussiansPerPoint;
    std::vector<float> points;
    {
        ObjectSession session(path(ObjectGraph::Octree), run, hooks);
        std::string error;
        const bool ok = octreePoints(
            [&](std::vector<float> &parents, int resolution, std::vector<float> &logits) {
                const int64_t n = int64_t(parents.size() / 3);
                int64_t level = resolution;
                std::vector<Ort::Value> in;
                in.push_back(session.floats(parents, {1, n, 3}));
                in.push_back(session.integer(level));
                in.push_back(session.floats(x.latent, {1, latents, channels}));
                const auto out = session.run({"points", "level", "latent"}, in, {"logits"});
                logits = session.output(out[0], "logits", {1, n, 8});
                return true;
            },
            uint32_t(count), asked.seed, points, error);
        if (!ok)
            fail("helper_failed", error);
    }
    log("octree");
    progress(kObjectOctree);

    ObjectOutputs result;
    result.camera = x.camera;
    {
        ObjectSession session(path(ObjectGraph::Gs), run, hooks);
        std::vector<Ort::Value> in;
        in.push_back(session.floats(points, {1, count, 3}));
        in.push_back(session.floats(x.latent, {1, latents, channels}));
        const auto out = session.run({"points", "latent"}, in, {"xyz", "f_dc", "opacity", "scale", "rotation"});
        const int64_t n = int64_t(count) * kGaussiansPerPoint;
        result.xyz = session.output(out[0], "xyz", {1, n, 3});
        result.dc = session.output(out[1], "f_dc", {1, n, 3});
        result.opacity = session.output(out[2], "opacity", {1, n, 1});
        result.scale = session.output(out[3], "scale", {1, n, 3});
        result.rotation = session.output(out[4], "rotation", {1, n, 4});
    }
    log("gaussians");
    progress(kObjectDecoded);
    return result;
}
#endif

json runObject3d(const json &request, ModelRoom &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot make a 3D object");
#else
    using namespace fugue_helper;
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot make a 3D object: " + runtime.why);
    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    if (std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") == providers.end())
        fail("input_invalid", "cannot make a 3D object: ONNX Runtime " + runtime.version + " here has no CUDA provider");
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());

    ObjectRequest asked;
    const auto integer = [&params](const char *name, long long fallback, long long least, long long most) {
        const json value = params.value(name, json(fallback));
        if (!value.is_number_integer() || value.get<double>() < double(least) || value.get<double>() > double(most))
            fail("input_invalid", std::string(name) + " must be a whole number from " + std::to_string(least) + " to " + std::to_string(most));
        return value.get<long long>();
    };
    asked.seed = uint64_t(integer("seed", 42, 0, std::numeric_limits<long long>::max()));
    asked.steps = int(integer("steps", 20, 1, kObjectStepsMax));
    asked.gaussians = roundedGaussians(int(integer("gaussians", kGaussiansMax, kGaussiansMin, kGaussiansMax)));
    const json guidance = params.value("guidance", json(3.0));
    if (!guidance.is_number() || !(guidance.get<double>() >= 1) || guidance.get<double>() > 20)
        fail("input_invalid", "guidance must be a number from 1 to 20");
    asked.guidance = guidance.get<double>();

    // The five model files, each checked before anything loads.
    static constexpr std::array<const char *, 5> keys{"dinov3_path", "vae_path", "flow_path", "octree_path", "gs_path"};
    ObjectModels models;
    uintmax_t largest = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
        const std::string model = context.value(keys[i], "");
        if (model.empty())
            fail("input_invalid", std::string("\"") + keys[i] + "\" is required for object3d");
        if (!isValidUtf8(model))
            fail("input_invalid", "a model path is not valid UTF-8");
        models.path[i] = model;
        uintmax_t weights = 0;
        OnnxGraph graph;
        checkModelFile(models.path[i], weights, graph,
                       [i](const OnnxGraph &g) { return objectGraphError(g, static_cast<ObjectGraph>(i)); });
        largest = std::max(largest, weights);
    }

    // The picture: its size is read before it is decoded.
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    if (!stbi_info(input.c_str(), &width, &height, &channels))
        fail("input_invalid", "cannot read the image " + input);
    if (const std::string why = objectImageError(width, height); !why.empty())
        fail("input_invalid", why);
    ObjectInput prepared;
    {
        std::unique_ptr<unsigned char, void (*)(void *)> pixels(stbi_load(input.c_str(), &width, &height, &channels, 4), stbi_image_free);
        if (!pixels)
            fail("input_invalid", "cannot read the image " + input);
        if (const std::string why = objectImageError(width, height); !why.empty())
            fail("input_invalid", why);
        prepared = objectInput(pixels.get(), width, height);
    }
    if (!prepared.error.empty())
        fail("input_invalid", prepared.error);
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "object3d was cancelled");
    if (hooks.progress)
        hooks.progress(kObjectChecked);

    // A second try starts over: the bar stays where the first one got to.
    Hooks forward = hooks;
    if (hooks.progress)
        forward.progress = [&hooks, reached = std::make_shared<double>(0.0)](double value) {
            hooks.progress(*reached = std::max(*reached, value));
        };

    // Room for the largest of the sessions: its weights and about 3 GB of work (measured: 4.1 GB at the peak).
    contexts.makeRoom(static_cast<size_t>(largest) + (size_t(3) << 30));
    ObjectOutputs outputs;
    try {
        outputs = runTripoSplat(models, prepared.chw, asked, forward);
    } catch (const Failure &failure) {
        // The engine's loaded models may hold the memory it needs: free them, and try once more.
        if (failure.code != "out_of_memory" || !contexts.dropAll())
            throw;
        outputs = runTripoSplat(models, prepared.chw, asked, forward);
    }

    const splats::Cloud cloud = objectCloud(outputs.xyz, outputs.dc, outputs.opacity, outputs.scale, outputs.rotation);
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    std::string error;
    if (!splats::write(part, cloud, &error,
                       {objectComment(objectCamera(outputs.camera.data()), width, height, prepared.crop, asked.seed, asked.steps,
                                      asked.guidance)})) {
        removeQuietly(part);
        fail("helper_failed", error);
    }
    std::error_code ec;
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"splat", out}}})}};
#endif
}

} // namespace

const OpSpec &object3dOp() {
    static const OpSpec spec = [] {
        OpSpec s;
        s.op = "object3d";
        s.capability = "image.object3d";
        s.outputFile = "splat.ply";
        s.needs = Needs::OnnxRuntimeCuda;
        s.outputs = {{"splat", "ply"}};
        s.modelFolders = {{"vae_path", {"triposplat-parts"}, true},
                          {"dinov3_path", {"triposplat-parts", "clip_vision"}, false},
                          {"flow_path", {"triposplat", "diffusion_models"}, false},
                          {"octree_path", {"triposplat-parts", "vae"}, false},
                          {"gs_path", {"triposplat-parts", "vae"}, false}};
        s.contextKeys = {"dinov3_path", "flow_path", "octree_path", "gs_path"};
        s.run = runObject3d;
        return s;
    }();
    return spec;
}

} // namespace fugue_ops
