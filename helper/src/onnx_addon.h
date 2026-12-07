// The ONNX CUDA add-on as the helper finds and loads it, and the plain words for a CUDA that cannot start. Pure: no ONNX Runtime, no
// dlopen, no driver (the caller reads the files and the driver and asks these). The load itself is in ops/onnx_support.h.
//
// The add-on (bin/package-onnx-cuda) is a folder with `lib/` (libonnxruntime.so.1, its CUDA provider, the NVIDIA libraries) and
// `manifest.json`. The helper finds it at FUGUE_ONNXRUNTIME (the library inside it) or at <folder of the helper binary>/onnx-cuda/.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <vector>

namespace fugue_helper {

// The add-on's library folder, for the FUGUE_ONNXRUNTIME file the caller gave and the folder of the helper binary. `exists` says whether
// a file does. Empty when there is no add-on: a library of another kind (the system's, the CPU one in the tarball's lib/) is not one.
// The mark of the add-on is its CUDA provider beside the core library.
template <class Exists>
inline std::string onnxAddonLib(const std::string &envLibrary, const std::string &binaryDir, Exists &&exists) {
    const auto marked = [&](const std::string &lib) { return exists(lib + "/libonnxruntime.so.1") && exists(lib + "/libonnxruntime_providers_cuda.so"); };
    if (!envLibrary.empty()) {
        const std::string::size_type slash = envLibrary.rfind('/');
        if (slash == std::string::npos)
            return {};
        const std::string lib = envLibrary.substr(0, slash);
        return exists(envLibrary) && exists(lib + "/libonnxruntime_providers_cuda.so") ? lib : std::string();
    }
    if (binaryDir.empty())
        return {};
    const std::string lib = binaryDir + "/onnx-cuda/lib";
    return marked(lib) ? lib : std::string();
}

// The CUDA major the add-on was built for, from its manifest.json ("cuda_major": 13); 0 when the text has none.
inline int onnxAddonCudaMajor(const std::string &manifest) {
    const std::string key = "\"cuda_major\"";
    std::string::size_type at = manifest.find(key);
    if (at == std::string::npos)
        return 0;
    at = manifest.find(':', at + key.size());
    if (at == std::string::npos)
        return 0;
    ++at;
    while (at < manifest.size() && std::isspace(static_cast<unsigned char>(manifest[at])))
        ++at;
    int value = 0;
    size_t digits = 0;
    for (; at < manifest.size() && std::isdigit(static_cast<unsigned char>(manifest[at])) && digits < 4; ++at, ++digits)
        value = value * 10 + (manifest[at] - '0');
    return value;
}

// The oldest NVIDIA driver (its major version) that runs CUDA `major`: 0 for a CUDA this helper knows nothing about.
inline int minDriverForCuda(int major) {
    switch (major) {
    case 12: return 525;
    case 13: return 580;
    default: return 0;
    }
}

// cuDriverGetVersion's number (12040 is CUDA 12.4) against the CUDA major the libraries need: the driver is too old when it speaks an older major.
inline bool driverTooOld(int driverApiVersion, int cudaMajor) { return cudaMajor > 0 && driverApiVersion > 0 && driverApiVersion / 1000 < cudaMajor; }

// The sentence for a driver too old for `cudaMajor`.
inline std::string driverTooOldText(int driverApiVersion, int cudaMajor) {
    const int need = minDriverForCuda(cudaMajor);
    return "the NVIDIA driver is too old for the ONNX CUDA add-on (it supports CUDA " + std::to_string(driverApiVersion / 1000) + "." +
           std::to_string(driverApiVersion % 1000 / 10) + ", the add-on needs CUDA " + std::to_string(cudaMajor) + ")" +
           (need ? "; update the driver to " + std::to_string(need) + " or newer" : std::string("; update the driver"));
}

// The libraries of the add-on to open, in order, by full path in `lib`, out of `files` (the names in its lib/): the runtime and the BLAS
// before cuDNN, which finds them loaded, and the provider last (ONNX Runtime opens it; its RUNPATH finds the rest here). Only the versioned
// names ("libcudnn.so.9"), never "libcudnn_graph" and the other parts, which cuDNN opens itself from where it sits.
// Names a CUDA does not need to be loaded by hand (nvrtc, nvJitLink, cuFFT) are left to the provider's own RUNPATH.
inline std::vector<std::string> onnxAddonPreload(const std::string &lib, const std::vector<std::string> &files) {
    static const char *const stems[] = {"libcudart.so.", "libcublasLt.so.", "libcublas.so.", "libcurand.so.", "libcudnn.so."};
    std::vector<std::string> order;
    for (const char *stem : stems) {
        const std::string prefix = stem;
        std::string best; // the shortest name with the stem: the soname ("libcudart.so.13"), not "libcudart.so.13.0.96"
        for (const std::string &file : files)
            if (file.compare(0, prefix.size(), prefix) == 0 && (best.empty() || file.size() < best.size()))
                best = file;
        if (!best.empty())
            order.push_back(lib + "/" + best);
    }
    return order;
}

// A CUDA failure from ONNX Runtime or the loader as one plain sentence: what is missing and what to do. Empty when the text is none of the
// known kinds (the caller keeps its own). `addon` says whether the ONNX CUDA add-on is the one in use (then the remedy is its install).
inline std::string plainCudaFailure(const std::string &raw, bool addon) {
    std::string text = raw;
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string fix = addon ? "reinstall the ONNX CUDA add-on" : "install the ONNX CUDA add-on";
    const auto has = [&](const char *part) { return text.find(part) != std::string::npos; };
    if (has("driver version is insufficient") || has("cuda driver version") || has("driver is too old") || has("cudaerrorinsufficientdriver"))
        return "the NVIDIA driver is too old for this CUDA; update the driver (580 or newer for CUDA 13), or use the processor";
    const struct {
        const char *needle;
        const char *name;
    } libraries[] = {{"libcudnn", "cuDNN"}, {"cudnn is unavailable", "cuDNN"}, {"libcublaslt", "cuBLAS"}, {"libcublas", "cuBLAS"},
                     {"libcudart", "the CUDA runtime"}, {"libcurand", "cuRAND"}, {"libnvrtc", "NVRTC"}, {"libnvjitlink", "nvJitLink"},
                     {"libcufft", "cuFFT"}};
    if (has("cannot open shared object file") || has("dlopen failed") || has("cudnn is unavailable") || has("failed to load library"))
        for (const auto &library : libraries)
            if (has(library.needle))
                return std::string(library.name) + " is missing for ONNX Runtime's CUDA provider; " + fix + ", or use the processor";
    return {};
}

} // namespace fugue_helper
