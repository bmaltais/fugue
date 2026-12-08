// Where the helper finds ONNX Runtime, in which order it opens the CUDA libraries beside it, and the plain sentence for a CUDA that cannot
// start (helper/src/onnx_libraries.h). Pure: no ONNX Runtime, no card, no files.
// Run: cmake --build build-helper-<backend> --target fugue-helper-onnx-libraries-test && ctest --test-dir build-helper-<backend> -R onnx-libraries

#include <cstdio>
#include <string>
#include <vector>

#include "onnx_libraries.h"

using namespace fugue_helper;

namespace {

int failures = 0;
void expect(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}
bool has(const std::string &text, const char *part) { return text.find(part) != std::string::npos; }

} // namespace

int main() {
    // where ONNX Runtime is: the tarball's lib/ before any system one, FUGUE_ONNXRUNTIME before all
    const std::vector<std::string> plain{"/h/libonnxruntime.so.1", "/h/lib/libonnxruntime.so.1", "libonnxruntime.so.1", "libonnxruntime.so"};
    expect(onnxRuntimeCandidates("", "/h") == plain, "beside the binary, then its lib/, then the system's");
    expect(onnxRuntimeCandidates("/e/libonnxruntime.so.1", "/h").front() == "/e/libonnxruntime.so.1", "FUGUE_ONNXRUNTIME is tried first");
    expect(onnxRuntimeCandidates("", "").front() == "libonnxruntime.so.1", "no binary folder: the system's");
    expect(onnxRuntimeBundled("/h/lib/libonnxruntime.so.1", "/h") && onnxRuntimeBundled("/h/libonnxruntime.so.1", "/h"), "the tarball's library is the helper's own");
    expect(!onnxRuntimeBundled("/usr/lib/libonnxruntime.so.1", "/h") && !onnxRuntimeBundled("libonnxruntime.so.1", "/h") && !onnxRuntimeBundled("/lib/libonnxruntime.so.1", ""),
           "a system or FUGUE_ONNXRUNTIME library is not");

    // the load order: the libraries beside ONNX Runtime by full path, NVRTC and cuRAND before cuDNN, only the soname names
    const std::vector<std::string> lib{"libonnxruntime.so.1", "libcudnn.so.9", "libcudnn.so.9.29.0", "libcudnn_graph.so.9", "libcublas.so.13",
                                       "libcudart.so.13", "libcurand.so.10", "libcurand.so.10.4.0.35", "libnvrtc.so.13", "libnvrtc.alt.so.13"};
    const std::vector<std::string> want{"/h/lib/libnvrtc.so.13", "/h/lib/libcurand.so.10", "/h/lib/libcudnn.so.9"};
    expect(cudaPreload("/h/lib", lib) == want, "NVRTC, cuRAND, cuDNN last, by full path");
    expect(cudaPreload("/l", {"libonnxruntime.so.1"}).empty(), "a folder without them gives nothing to open (a CPU build, or a system cuDNN)");
    expect(cudaPreload("/l", {"libcudnn_graph.so.9"}).empty(), "cuDNN's parts are not opened by hand");

    // the plain sentences
    const std::string noCudnn = plainCudaFailure("running depth.onnx: Non-zero status code returned while running Conv node. cuDNN is unavailable or disabled for CUDA Execution Provider: dlopen failed for libcudnn.so: Permission denied", true);
    expect(has(noCudnn, "cuDNN is missing") && has(noCudnn, "reinstall the CUDA helper") && has(noCudnn, "processor") && noCudnn.size() < 200, "a Conv failure for cuDNN is one short sentence: " + noCudnn);
    const std::string system = plainCudaFailure("Failed to load library /x/libonnxruntime_providers_cuda.so with error: libcublasLt.so.13: cannot open shared object file: No such file or directory", false);
    expect(has(system, "cuBLAS is missing") && has(system, "cudnn") && !has(system, "reinstall"), "a system ONNX Runtime's advice fits a system CUDA: " + system);
    expect(plainCudaFailure("cuDNN is unavailable or disabled for CUDA Execution Provider", true).empty(), "'cuDNN is unavailable' alone is not read as missing");
    expect(has(plainCudaFailure("CUDA failure 35: CUDA driver version is insufficient for CUDA runtime version", true), "driver is too old"), "the driver too old for the runtime is named");
    expect(plainCudaFailure("Non-zero status code returned while running Add node", true).empty(), "a failure of another kind is not rewritten");
    expect(plainCudaFailure("", false).empty(), "an empty text gives nothing");

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
