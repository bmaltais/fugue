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
#include "../onnx_libraries.h"
#include "../onnx_stage.h"
#include "onnxruntime_cxx_api.h"
#include "op.h"

namespace fugue_ops {

struct OnnxRuntime {
    bool ok = false;
    std::string why;     // why not, when not
    std::string version; // the library's, when it opened
    std::string folder;  // the folder of the library, when it opened from a path (not the loader's search)
    bool bundled = false; // the library is the helper's own (src/onnx_libraries.h onnxRuntimeBundled)
    Ort::Env *env = nullptr; // never freed: the process ends with _Exit
};

inline bool fileThere(const std::string &file) {
    std::error_code none;
    return fs::exists(file, none);
}
// The folder of the helper binary, or empty.
inline std::string binaryDir() {
    std::error_code ec;
    const fs::path self = fs::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : self.parent_path().string();
}

inline const OnnxRuntime &onnxRuntime() {
    static const OnnxRuntime runtime = [] {
        OnnxRuntime r;
        const char *own = std::getenv("FUGUE_ONNXRUNTIME");
        const std::string dir = binaryDir();
        void *library = nullptr;
        std::string last, loaded;
        for (const std::string &name : fugue_helper::onnxRuntimeCandidates(own ? own : "", dir)) {
            if (name.find('/') != std::string::npos && !fileThere(name))
                continue;
            library = dlopen(name.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (library) {
                loaded = name;
                break;
            }
            const char *error = dlerror();
            last = error ? error : name;
        }
        if (!library) {
            r.why = "ONNX Runtime is not installed here (" + (last.empty() ? std::string("libonnxruntime.so.1 not found") : last) + ")";
            return r;
        }
        if (loaded.find('/') != std::string::npos)
            r.folder = fs::path(loaded).parent_path().string();
        r.bundled = fugue_helper::onnxRuntimeBundled(loaded, dir);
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
    if (const std::string plain = fugue_helper::plainCudaFailure(e.what(), onnxRuntime().bundled); !plain.empty())
        fail("input_invalid", what + ": " + plain + " (" + fugue_helper::cappedReason(e.what()) + ")");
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

// Why CUDA cannot start here, or empty. Once per process. The CUDA libraries beside the ONNX Runtime that opened (the CUDA tarball's lib/:
// NVRTC, cuRAND, cuDNN) open first, by full path, into the global scope (src/onnx_libraries.h cudaPreload); the provider then finds the rest
// through its RUNPATH ($ORIGIN), and the CUDA runtime and cuBLAS are the helper's own, loaded already. Where none is beside it (a system ONNX
// Runtime) cuDNN comes from the loader's search: Arch's onnxruntime-cuda 1.29.0-3 builds its provider without libcudnn.so.9 among its needed
// libraries, yet calls eight cuDNN functions directly (the backward convolutions), so loading it fails ("undefined symbol:
// cudnnGetConvolutionBackwardDataAlgorithm_v7") unless cuDNN is already in the global scope. Without cuDNN no model of the helper's runs on
// the card, so its absence is the reason.
inline const std::string &cudaLibrariesWhy() {
    static const std::string why = [] {
        const OnnxRuntime &runtime = onnxRuntime();
        std::vector<std::string> files;
        std::error_code ec;
        if (!runtime.folder.empty())
            for (const fs::directory_entry &entry : fs::directory_iterator(runtime.folder, ec))
                files.push_back(entry.path().filename().string());
        bool cudnn = false;
        for (const std::string &path : fugue_helper::cudaPreload(runtime.folder, files)) {
            if (!dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL)) {
                const char *error = dlerror();
                const std::string raw = error ? error : path;
                const std::string plain = fugue_helper::plainCudaFailure(raw, runtime.bundled);
                return (plain.empty() ? fs::path(path).filename().string() + " did not load; reinstall the CUDA helper, or use the processor" : plain) + " (" +
                       fugue_helper::cappedReason(raw) + ")";
            }
            cudnn = cudnn || path.find("/libcudnn.so.") != std::string::npos;
        }
        if (cudnn || dlopen("libcudnn.so.9", RTLD_NOW | RTLD_GLOBAL))
            return std::string();
        return fugue_helper::plainCudaFailure("dlopen failed for libcudnn.so.9", runtime.bundled);
    }();
    return why;
}

// The CUDA provider on `options`; throws Ort::Exception where it does not start.
inline void appendCuda(Ort::SessionOptions &options) {
    if (const std::string &why = cudaLibrariesWhy(); !why.empty())
        throw Ort::Exception(std::string(why), ORT_FAIL);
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
            const std::string plain = fugue_helper::plainCudaFailure(e.what(), onnxRuntime().bundled);
            if (cudaRequired)
                fail("input_invalid", plain.empty() ? std::string("ONNX Runtime's CUDA provider did not start here (") + fugue_helper::cappedReason(e.what()) +
                                                          "); Device auto or cpu runs on the processor"
                                                    : what + ": " + plain + " (" + fugue_helper::cappedReason(e.what()) + ")");
            std::fprintf(stderr, "fugue-helper: %s on the processor, ONNX Runtime's CUDA provider did not start: %s\n", what.c_str(),
                         plain.empty() ? e.what() : (plain + " (" + fugue_helper::cappedReason(e.what()) + ")").c_str());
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
    if (std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end()) {
        const std::string &why = cudaLibrariesWhy(); // a library missing or a driver too old: one plain sentence, not a Conv node's error later
        if (why.empty())
            return true;
        if (device == "cuda")
            fail("input_invalid", what + ": " + why);
        if (device == "auto" && cudaDeviceExists())
            std::fprintf(stderr, "fugue-helper: %s on the processor: %s\n", what.c_str(), why.c_str());
        return false;
    }
    if (device == "cuda")
        fail("input_invalid", what + ": this host's ONNX Runtime " + runtime.version +
                                  " has no CUDA provider; use Fugue's CUDA helper, which carries one, or point FUGUE_ONNXRUNTIME at an onnxruntime-gpu, or use the processor");
    if (device == "auto" && cudaDeviceExists())
        std::fprintf(stderr, "fugue-helper: %s on the processor: this host's ONNX Runtime %s has no CUDA provider (use Fugue's CUDA helper, or point FUGUE_ONNXRUNTIME at an onnxruntime-gpu, to use the card)\n",
                     what.c_str(), runtime.version.c_str());
    return false;
}

} // namespace fugue_ops
#endif
