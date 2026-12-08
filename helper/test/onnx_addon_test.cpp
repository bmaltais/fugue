// Where the helper finds the ONNX CUDA add-on, in which order it opens its libraries, and the plain sentence for a CUDA that cannot start
// (helper/src/onnx_addon.h). Pure: no ONNX Runtime, no card, no files.
// Run: cmake --build build-helper-<backend> --target fugue-helper-onnx-addon-test && ctest --test-dir build-helper-<backend> -R onnx-addon

#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "onnx_addon.h"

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
    const std::set<std::string> files{"/h/onnx-cuda/lib/libonnxruntime.so.1", "/h/onnx-cuda/lib/libonnxruntime_providers_cuda.so", "/h/onnx-cuda/manifest.json",
                                      "/e/lib/libonnxruntime.so.1", "/e/lib/libonnxruntime_providers_cuda.so", "/e/manifest.json",
                                      "/usr/lib/libonnxruntime.so.1", "/usr/lib/libonnxruntime_providers_cuda.so", "/cpu/lib/libonnxruntime.so.1",
                                      "/cpu/onnx-cuda/lib/libonnxruntime.so.1", "/cpu/onnx-cuda/lib/libonnxruntime_providers_cuda.so"};
    const auto exists = [&](const std::string &path) {
        const std::string::size_type up = path.find("/lib/../");
        return files.count(up == std::string::npos ? path : path.substr(0, up) + "/" + path.substr(up + 8)) > 0;
    };
    const auto read = [&](const std::string &path) {
        return path == "/h/onnx-cuda/lib/../manifest.json" || path == "/e/lib/../manifest.json" ? std::string("{\n  \"addon\": \"onnx-cuda\",\n  \"cuda_major\": 13\n}")
                                                                                              : std::string();
    };

    // where the add-on is
    expect(onnxAddonLib("", "/h", exists, read) == "/h/onnx-cuda/lib", "the add-on beside the binary is found at onnx-cuda/lib");
    expect(onnxAddonLib("/e/lib/libonnxruntime.so.1", "/h", exists, read) == "/e/lib", "FUGUE_ONNXRUNTIME at an add-on's library wins, and is the add-on");
    expect(onnxAddonLib("/usr/lib/libonnxruntime.so.1", "/h", exists, read).empty(), "FUGUE_ONNXRUNTIME at a GPU folder with no manifest (Arch's /usr/lib) is a system ONNX Runtime, not the add-on");
    expect(onnxAddonLib("", "/cpu", exists, read).empty(), "an onnx-cuda folder with no manifest is not the add-on");
    expect(onnxAddonLib("/cpu/lib/libonnxruntime.so.1", "/h", exists, read).empty(), "FUGUE_ONNXRUNTIME at a CPU library is no add-on, and the folder beside the binary is not looked at");
    expect(onnxAddonLib("/nowhere/libonnxruntime.so.1", "/h", exists, read).empty(), "FUGUE_ONNXRUNTIME at a file that is not there is no add-on");
    expect(onnxAddonLib("", "/none", exists, read).empty(), "no onnx-cuda folder: no add-on (the system's or the tarball's CPU library as before)");
    expect(onnxAddonLib("", "", exists, read).empty(), "no binary folder: no add-on");
    expect(onnxAddonLib("libonnxruntime.so.1", "/h", exists, read).empty(), "a bare library name is the loader's, not an add-on");
    expect(onnxAddonManifest("{\"addon\":\"onnx-cuda\"}") && !onnxAddonManifest("{\"addon\": \"other\"}") && !onnxAddonManifest("{}"), "the manifest names the add-on");

    // the manifest
    expect(onnxAddonCudaMajor("{\n  \"addon\": \"onnx-cuda\",\n  \"cuda_major\": 13,\n  \"onnxruntime\": \"1.32.0\"\n}") == 13, "the CUDA major is read from the manifest");
    expect(onnxAddonCudaMajor("{\"cuda_major\":12}") == 12, "... without spaces");
    expect(onnxAddonCudaMajor("{\"cuda_major\": \"x\"}") == 0, "... and 0 for a value that is no number");
    expect(onnxAddonCudaMajor("{}") == 0, "... and 0 where it has none");

    // the driver
    expect(driverTooOld(12040, 13), "a CUDA 12.4 driver is too old for the CUDA 13 add-on");
    expect(!driverTooOld(13000, 13), "a CUDA 13.0 driver (580) is enough");
    expect(!driverTooOld(13010, 13), "a newer one is enough");
    expect(!driverTooOld(0, 13) && !driverTooOld(12040, 0), "an unknown driver or add-on is not called too old");
    const std::string old = driverTooOldText(12040, 13);
    expect(has(old, "too old") && has(old, "CUDA 12.4") && has(old, "needs CUDA 13") && has(old, "580 or newer"), "the driver sentence says what it has, what is needed and what to do: " + old);

    // the load order: the add-on's own libraries by full path, cuRAND before cuDNN, only the soname names; an add-on 1's cudart and
    // cuBLAS are not opened (the helper's are)
    const std::vector<std::string> lib{"libonnxruntime.so.1", "libcudnn.so.9", "libcudnn.so.9.29.0", "libcudnn_graph.so.9", "libcublas.so.13",
                                       "libcublas.so.13.1.0.3", "libcublasLt.so.13", "libcublasLt.so.13.1.0.3", "libcudart.so.13",
                                       "libcudart.so.13.0.96", "libcurand.so.10", "libcurand.so.10.4.0.35", "libnvrtc.so.13", "libcufft.so.12"};
    const std::vector<std::string> order = onnxAddonPreload("/h/onnx-cuda/lib", lib);
    const std::vector<std::string> want{"/h/onnx-cuda/lib/libnvrtc.so.13", "/h/onnx-cuda/lib/libcurand.so.10", "/h/onnx-cuda/lib/libcudnn.so.9"};
    expect(order == want, "the add-on's libraries load by full path: NVRTC, cuRAND, cuDNN last");
    // the helper's own runtime and BLAS, by soname of the add-on's CUDA major
    const std::vector<std::string> fromHelper{"libcudart.so.13", "libcublasLt.so.13", "libcublas.so.13"};
    expect(onnxAddonHelperLibraries(13) == fromHelper, "cudart, cuBLASLt and cuBLAS of the add-on's CUDA major come from the helper");
    expect(onnxAddonHelperLibraries(0).empty(), "an add-on that names no CUDA major asks the helper for nothing");
    const std::string oldHelper = helperCudaMissingText("libcublas.so.13", 13);
    expect(has(oldHelper, "libcublas.so.13") && has(oldHelper, "CUDA 13 helper") && has(oldHelper, "update the helper"), "an older helper is named plainly: " + oldHelper);
    expect(onnxAddonPreload("/l", {"libonnxruntime.so.1"}).empty(), "a lib/ without them gives nothing to open (the provider's own error follows)");
    expect(onnxAddonPreload("/l", {"libcudnn_graph.so.9"}).empty(), "cuDNN's parts are not opened by hand");

    // the plain sentences
    const std::string noCudnn = plainCudaFailure("running depth.onnx: Non-zero status code returned while running Conv node. cuDNN is unavailable or disabled for CUDA Execution Provider: dlopen failed for libcudnn.so: Permission denied", true);
    expect(has(noCudnn, "cuDNN is missing") && has(noCudnn, "reinstall the ONNX CUDA add-on") && has(noCudnn, "processor") && noCudnn.size() < 200, "a Conv failure for cuDNN is one short sentence: " + noCudnn);
    const std::string noBlas = plainCudaFailure("Failed to load library /x/libonnxruntime_providers_cuda.so with error: libcublasLt.so.13: cannot open shared object file: No such file or directory", false);
    expect(has(noBlas, "cuBLAS is missing") && has(noBlas, "or the ONNX CUDA add-on") && has(noBlas, "cudnn") && !has(noBlas, "reinstall"), "without the add-on, the advice fits a system CUDA: " + noBlas);
    const std::string addonBlas = plainCudaFailure("Failed to load library /x/libonnxruntime_providers_cuda.so with error: libcublasLt.so.13: cannot open shared object file: No such file or directory", true);
    expect(has(addonBlas, "cuBLAS is missing") && has(addonBlas, "update the helper") && !has(addonBlas, "reinstall"), "with the add-on, a missing cuBLAS is the helper's: " + addonBlas);
    expect(plainCudaFailure("cuDNN is unavailable or disabled for CUDA Execution Provider", true).empty(), "'cuDNN is unavailable' alone is not read as missing");
    expect(has(plainCudaFailure("CUDA failure 35: CUDA driver version is insufficient for CUDA runtime version", true), "driver is too old"), "the driver too old for the runtime is named");
    expect(plainCudaFailure("Non-zero status code returned while running Add node", true).empty(), "a failure of another kind is not rewritten");
    expect(plainCudaFailure("", false).empty(), "an empty text gives nothing");

    // a stale ONNX Runtime: the add-on beside the binary is another file than the one seen when ONNX Runtime was opened
    const FileIdentity onDisk{1, 100};
    const auto identify = [&](const std::string &path) -> std::optional<FileIdentity> {
        if (path == "/h/onnx-cuda/lib/libonnxruntime.so.1")
            return onDisk;
        return std::nullopt;
    };
    expect(onnxAddonIdentity("/h", exists, read, identify) == onDisk, "the identity of the add-on's library beside the binary");
    expect(!onnxAddonIdentity("/none", exists, read, identify), "... none where there is no add-on");
    expect(!onnxAddonNewer(FileIdentity{1, 100}, "", "/h", exists, read, identify), "the add-on seen at the start is not newer");
    expect(onnxAddonNewer(std::nullopt, "", "/h", exists, read, identify), "an add-on installed where there was none is newer");
    expect(onnxAddonNewer(FileIdentity{1, 99}, "", "/h", exists, read, identify), "a reinstalled add-on (another inode) is newer");
    expect(!onnxAddonNewer(FileIdentity{1, 99}, "/e/lib/libonnxruntime.so.1", "/h", exists, read, identify), "never with FUGUE_ONNXRUNTIME set");
    expect(!onnxAddonNewer(std::nullopt, "", "/none", exists, read, identify), "no add-on now (or mid-swap): not newer");
    expect(!onnxAddonNewer(std::nullopt, "", "", exists, read, identify), "no binary folder: not newer");

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
