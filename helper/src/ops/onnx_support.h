// ONNX Runtime as the ops share it: the library opened on first use (dlopen), a session on the processor or CUDA, the checks of a model
// file, the way a run is stopped. Only where the helper was built with ONNX Runtime's headers (FUGUE_HELPER_ONNX); the op files include
// it and compile either way (without it an op fails its job with a plain message). The pure parts of each model are the headers beside
// (birefnet.h, sam.h, reconstruct.h, object3d.h).
#pragma once

#ifdef FUGUE_HELPER_ONNX
#include <dlfcn.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "../engine_error.h"
#include "../onnx_stage.h"
#include "onnxruntime_cxx_api.h"
#include "op.h"

namespace fugue_ops {

struct OnnxRuntime {
    bool ok = false;
    std::string why;     // why not, when not
    std::string version; // the library's, when it opened
    Ort::Env *env = nullptr; // never freed: the process ends with _Exit
};

inline const OnnxRuntime &onnxRuntime() {
    static const OnnxRuntime runtime = [] {
        OnnxRuntime r;
        std::vector<std::string> names;
        if (const char *own = std::getenv("FUGUE_ONNXRUNTIME"); own && *own)
            names.push_back(own);
        std::error_code ec;
        const fs::path self = fs::read_symlink("/proc/self/exe", ec);
        if (!ec) { // beside the binary, then in its lib/, where the portable tarballs carry a CPU build (bin/package-helper)
            names.push_back((self.parent_path() / "libonnxruntime.so.1").string());
            names.push_back((self.parent_path() / "lib" / "libonnxruntime.so.1").string());
        }
        names.push_back("libonnxruntime.so.1");
        names.push_back("libonnxruntime.so");
        void *library = nullptr;
        std::string last;
        for (const std::string &name : names) {
            if (name.find('/') != std::string::npos && !fs::exists(name, ec))
                continue;
            library = dlopen(name.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (library)
                break;
            const char *error = dlerror();
            last = error ? error : name;
        }
        if (!library) {
            r.why = "ONNX Runtime is not installed here (" + (last.empty() ? std::string("libonnxruntime.so.1 not found") : last) + ")";
            return r;
        }
        using GetApiBase = const OrtApiBase *(*)();
        const auto getBase = reinterpret_cast<GetApiBase>(dlsym(library, "OrtGetApiBase"));
        const OrtApiBase *base = getBase ? getBase() : nullptr;
        if (!base) {
            r.why = "the ONNX Runtime library has no OrtGetApiBase";
            return r;
        }
        r.version = base->GetVersionString();
        const OrtApi *api = base->GetApi(ORT_API_VERSION);
        if (!api) {
            r.why = "ONNX Runtime " + r.version + " is older than this helper was built for (API " + std::to_string(ORT_API_VERSION) + ")";
            return r;
        }
        Ort::InitApi(api);
        try {
            r.env = new Ort::Env(ORT_LOGGING_LEVEL_WARNING, "fugue-helper");
        } catch (const Ort::Exception &e) {
            r.why = std::string("ONNX Runtime did not start: ") + e.what();
            return r;
        }
        r.ok = true;
        return r;
    }();
    return runtime;
}

inline std::string lowered(std::string text) {
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// An ONNX Runtime failure as the helper's error: a device allocation that failed is out_of_memory.
[[noreturn]] inline void failOnnx(const Ort::Exception &e, const std::string &what) {
    const std::string text = lowered(e.what());
    if (text.find("out of memory") != std::string::npos || text.find("failed to allocate memory") != std::string::npos)
        fail("out_of_memory", what + ": the GPU ran out of memory (" + fugue_helper::cappedReason(e.what()) + ")");
    fail("helper_failed", what + ": " + fugue_helper::cappedReason(e.what()));
}

// An output as floats (the fp16 export's are float16), at least `need` of them: the first image's.
inline std::vector<float> outputFloats(const Ort::Value &value, const char *name, size_t need, const std::string &file) {
    const Ort::TensorTypeAndShapeInfo info = value.GetTensorTypeAndShapeInfo();
    if (info.GetElementCount() < need)
        fail("model_unsupported", file + ": its output \"" + name + "\" has " + std::to_string(info.GetElementCount()) + " values, not " +
                                      std::to_string(need));
    std::vector<float> out(need);
    if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        std::memcpy(out.data(), value.GetTensorData<float>(), need * sizeof(float));
    } else if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
        const Ort::Float16_t *half = value.GetTensorData<Ort::Float16_t>();
        for (size_t i = 0; i < need; ++i)
            out[i] = half[i].ToFloat();
    } else {
        fail("model_unsupported", file + ": its output \"" + name + "\" is not float");
    }
    return out;
}

// The CUDA provider on `options`; throws Ort::Exception where it does not start.
inline void appendCuda(Ort::SessionOptions &options) {
    // Arch's onnxruntime-cuda 1.29.0-3 builds libonnxruntime_providers_cuda.so without libcudnn.so.9 among its needed libraries,
    // yet calls eight cuDNN functions directly (the backward convolutions), so loading it fails ("undefined symbol:
    // cudnnGetConvolutionBackwardDataAlgorithm_v7") unless cuDNN is already in the process's global scope. Loading it first
    // changes nothing for a provider that links it, and its absence is the provider's own error below.
    static void *const cudnn = dlopen("libcudnn.so.9", RTLD_NOW | RTLD_GLOBAL);
    (void)cudnn;
    const OrtApi &api = Ort::GetApi();
    OrtCUDAProviderOptionsV2 *raw = nullptr;
    Ort::ThrowOnError(api.CreateCUDAProviderOptions(&raw));
    std::unique_ptr<OrtCUDAProviderOptionsV2, void (*)(OrtCUDAProviderOptionsV2 *)> cudaOptions(raw, api.ReleaseCUDAProviderOptions);
    // The arena grows by what is asked, not in doubling steps (a 24 GB card holds other models); the convolution
    // algorithms by cuDNN's heuristics, not a timed search on every new session (the session lives for one job; on VGGT
    // the exhaustive search gave the same depth to the bit and no faster run).
    const char *keys[] = {"device_id", "arena_extend_strategy", "cudnn_conv_algo_search"};
    const char *values[] = {"0", "kSameAsRequested", "HEURISTIC"};
    Ort::ThrowOnError(api.UpdateCUDAProviderOptions(cudaOptions.get(), keys, values, 3));
    options.AppendExecutionProvider_CUDA_V2(*cudaOptions);
}

// A model file ready to load, `graph` its inputs and outputs: it is there, `check` accepts its graph, and the weights
// files it names are beside it. `weights` grows by their sizes.
template <class Check> inline void checkModelFile(const fs::path &path, uintmax_t &weights, fugue_helper::OnnxGraph &graph, Check &&check) {
    const std::string file = path.filename().string();
    std::error_code ec;
    if (!fs::is_regular_file(path, ec))
        fail("model_missing", "no model file " + path.string());
    // Its inputs and outputs, read from the file before anything loads (a few kilobytes are read; the weights are skipped).
    {
        std::ifstream in(path, std::ios::binary);
        graph = fugue_helper::readOnnxGraph(in, fs::file_size(path, ec));
    }
    if (const std::string why = check(graph); !why.empty())
        fail("model_unsupported", file + ": " + why);
    weights += fs::file_size(path, ec);
    for (const std::string &location : graph.externalFiles) {
        if (!fugue_helper::safeExternalLocation(location))
            fail("model_unsupported", file + ": its weights are named outside its folder (" + location + ")");
        const fs::path data = path.parent_path() / location;
        if (!fs::is_regular_file(data, ec))
            fail("model_missing", location + " (the model's weights) is not beside " + file);
        weights += fs::file_size(data, ec);
    }
}

// Tells the server how to stop `run`, and makes it forget that before `run` goes, however the job ends.
class StopScope {
public:
    StopScope(const Hooks &hooks, Ort::RunOptions &run, const std::string &what) : m_hooks(hooks) {
        if (m_hooks.runningStop && !m_hooks.runningStop([&run] { run.SetTerminate(); }))
            fail("cancelled", what + " was cancelled");
    }
    ~StopScope() {
        if (m_hooks.runningStop)
            m_hooks.runningStop({});
    }
    StopScope(const StopScope &) = delete;
    StopScope &operator=(const StopScope &) = delete;

private:
    const Hooks &m_hooks;
};

// A session on `model`, on CUDA when `cuda` (`device` says where it ended up: cuda or cpu). A CUDA provider that does not start is
// an error when `cudaRequired`, else the processor's, said in the log. Released by the caller's unique_ptr: the card is the next model's.
struct OnnxSession {
    std::unique_ptr<Ort::Session> session;
    std::string device;
};

inline OnnxSession openOnnxSession(const fs::path &model, bool cuda, bool cudaRequired, const std::string &what) {
    Ort::SessionOptions options;
    options.DisableCpuMemArena(); // the arena keeps every size it grew to: GBs on a model this big
    options.DisableMemPattern();
    OnnxSession out;
    out.device = "cpu";
    if (cuda) {
        try {
            appendCuda(options);
            out.device = "cuda";
        } catch (const Ort::Exception &e) {
            if (cudaRequired)
                fail("input_invalid", std::string("ONNX Runtime's CUDA provider did not start here (") + fugue_helper::cappedReason(e.what()) +
                                          "); Device auto or cpu runs on the processor");
            std::fprintf(stderr, "fugue-helper: %s on the processor, ONNX Runtime's CUDA provider did not start: %s\n", what.c_str(), e.what());
        }
    }
    try {
        out.session = std::make_unique<Ort::Session>(*onnxRuntime().env, model.c_str(), options);
    } catch (const Ort::Exception &e) {
        failOnnx(e, "loading " + model.filename().string());
    }
    return out;
}

// Whether the NVIDIA driver loads and shows a device (CUDA_VISIBLE_DEVICES is the driver's own business). Cheap: no context
// is made and nothing of CUDA's toolkit or cuDNN is loaded.
inline bool cudaDeviceExists() {
    void *driver = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!driver)
        return false;
    const auto init = reinterpret_cast<int (*)(unsigned int)>(dlsym(driver, "cuInit"));
    const auto count = reinterpret_cast<int (*)(int *)>(dlsym(driver, "cuDeviceGetCount"));
    int devices = 0;
    return init && count && init(0) == 0 && count(&devices) == 0 && devices > 0; // 0: CUDA_SUCCESS; the driver stays loaded
}

// Whether this ONNX Runtime has a CUDA provider. `device` cuda without one is `input_invalid` with what to do about it; `auto` runs on the
// processor and says why in the log, once per job, where a card shows (a host with no card needs no explaining).
inline bool cudaProviderOrFail(const OnnxRuntime &runtime, const std::string &device, const std::string &what) {
    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    if (std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end())
        return true;
    if (device == "cuda")
        fail("input_invalid", what + ": this host's ONNX Runtime " + runtime.version +
                                  " has no CUDA provider; install onnxruntime-gpu and point FUGUE_ONNXRUNTIME at it, or use the processor");
    if (device == "auto" && cudaDeviceExists())
        std::fprintf(stderr, "fugue-helper: %s on the processor: this host's ONNX Runtime %s has no CUDA provider (install onnxruntime-gpu and point FUGUE_ONNXRUNTIME at it to use the card)\n",
                     what.c_str(), runtime.version.c_str());
    return false;
}

} // namespace fugue_ops
#endif
