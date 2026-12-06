// fugue-helper: stages of image generation on stable-diffusion.cpp in Fugue's fork
// (helper/README.md, spec 8.10).
//
//   fugue-helper <request.json>     one operation, then exit
//   fugue-helper --serve            the provider protocol over stdio (8.8), for HelperProvider
//   fugue-helper --serve --socket PATH [--idle-exit SECONDS]
//                                   the same protocol on a Unix socket (0600, in a folder of yours that is mode 0700), one client
//                                   at a time, for a helper that outlives the command-line process that started it and is
//                                   found again by the socket (spec 8.10); it ends after SECONDS with no client and no job
//   fugue-helper --inspect FILE...  what each model file is, read from its header alone: one JSON line per file,
//                                   {"path", "recognised", and if so "version", "id", "is_dit", "video", "inpaint",
//                                   "latent_channels", "vae_kind"} or {"path", "error"}; exit 0. No backend, no GPU,
//                                   no weights (the fork's sd_fugue_inspect_model); the library's log goes to stderr
//   fugue-helper --serve-http --listen ADDR --port N --key-file FILE --models DIR[:DIR...]
//                                   the same operations over HTTP, for a paired host (README.md); for a session someone else
//                                   starts (ssh): --socket PATH in place of --listen and --port, --exit-on-stdin-eof, --idle-exit SECONDS
//
// A request names an operation and its files:
//
//   {"op": "encode",     "conditioning": OUT,                  prompts -> conditioning; a video
//                        "image": IN (optional)}               model's "image" is its first frame
//   {"op": "sample",     "conditioning": IN, "latent": OUT,    conditioning -> latent; with
//                        "init_latent": IN (optional),         init_latent, image-to-image from it;
//                        "image": IN (optional),               "image" as in encode (a video's first
//                        "mask": IN (optional)}                frame), or with a mask (below)
//   {"op": "decode",     "latent": IN, "image": OUT,           latent -> PNG; for a video model
//                        "video": OUT}                         "video" is written instead (below)
//   {"op": "vae_encode", "image": IN, "latent": OUT}           PNG -> latent; for a video model
//                        "video": IN (a YUV4MPEG2 clip)        the clip -> its latent (below)
//   {"op": "generate",   "image": OUT, "video": OUT,           all stages in one call; with a
//                        "mask": IN (optional)}                mask, params.init_image is the picture
//   {"op": "upscale",    "image": IN, "output": OUT}           PNG -> PNG through an upscale model;
//                        "context": {"model_path"}, "params": {"tile_size"} (no sd context: the
//                        upscaler stays loaded between calls); "frames": DIR, "frames_output":
//                        DIR instead of image and output: every PNG of a folder, in name order
//   {"op": "restore",    "image": IN, "output": OUT}           PNG -> PNG restored by SeedVR2 at its own
//                        "context": {"model_path", "vae_path"}, size (the caller scales it first): padded
//                        "params": {"tile_size", "overlap",    to a multiple of 16, VAE-encoded in tiles,
//                        "seed"}                               one euler step, decoded in tiles, cropped;
//                        refused before loading: model_unsupported (the files' tensor names), input_invalid (size, tiling)
//   {"op": "object3d", "image": IN, "output": OUT}             a picture of one object, with alpha -> a Gaussian splat
//                        "context": {"dinov3_path",            (TripoSplat through ONNX Runtime on CUDA, object3d.h): a
//                        "vae_path", "flow_path",              PLY (spec 14.7) whose comment line holds the predicted
//                        "octree_path", "gs_path"},            camera and the square the model saw. "params": {"seed",
//                                                              "steps", "guidance", "gaussians"}
//   {"op": "reconstruct", "image": IN, "output": OUT}          a picture -> its point cloud (VGGT through ONNX
//                        "context": {"model_path"},            Runtime, reconstruct.h): a PLY of one point per
//                        "params": {"device"}                  pixel of the picture's 518-side grid, in its
//                        camera's space, the camera in the header; device auto|cuda|cpu. Only in a build with
//                        ONNX Runtime's headers, and only where libonnxruntime.so.1 opens (FUGUE_ONNXRUNTIME names
//                        another file); refused before loading: model_unsupported (the .onnx file's inputs and
//                        outputs), model_missing (its weights file is not beside it), input_invalid (picture, device)
//   {"op": "segment", "image": IN, "output": OUT}             a picture and prompts -> the mask of the object they name, a gray
//                        "context": {"model_path"},            PNG of the picture's size (SAM 2.1 through ONNX Runtime,
//                        "params": {"positive", "negative",    sam.h; model_path is the bundle's .zip, unpacked once under
//                        "box", "device", "invert", "soft"}}   the cache). positive, negative: points, one "x y" a line, in the
//                        picture's pixels; box: "x1 y1 x2 y2" a line (several lines, several objects, one mask). The embeddings
//                        of the last two pictures are kept, so a new point costs the decoder alone. Where ONNX Runtime opens
//   {"op": "removebg", "image": IN, "output": OUT}             a picture -> the mask of its subject, a gray PNG of the
//                        "context": {"model_path"},            picture's size (BiRefNet through ONNX Runtime,
//                        "params": {"device", "invert",        birefnet.h; white is the subject); threshold 0 keeps
//                        "threshold"}                          the soft edge. Only where ONNX Runtime opens, as reconstruct
//
// A context of a video model (Wan) makes the same operations on video: the library's video
// options (video_frames, fps, high_noise_*) and sd_generate_video; the latent is the clip's, and
// decode writes the "video" file, YUV4MPEG2 (4:2:0, which every ffmpeg reads; the helper links no
// codec), not an image. Video to video: vae_encode of a "video" (a YUV4MPEG2 file in the layout
// decode writes: 4:2:0, 4n+1 frames, sides a multiple of 16) makes the clip's latent; its size, length
// and rate are the file's and replace the params'. A sample takes it as "init_latent" with
// params.strength (the part redrawn, as for an image), and a generate takes the clip itself as
// "init_video": the pixels are the same as the staged run.
//
// A "mask" (sample, generate; image models only, else input_invalid) is a PNG read with one channel
// at the request's width and height (white is redrawn), checked before any model loads. The library
// rounds it to 0 or 1. Its start picture depends on the model, by sd_get_model_version_name: an
// inpaint model (INPAINT_VERSIONS below) takes the picture, "image" of a sample, as init_image and
// ignores a start latent (its masked picture is a predictor input the sample's program builds from
// that picture and the mask); any other image model takes the start latent
// ("init_latent", the one vae_encode made) and ignores "image". A mask with neither, an inpaint
// model without the picture, is input_invalid.
//
// plus "context" (the model files and context options) and "params" (the generation options),
// passed to stable-diffusion.cpp by key as they are (docs/guides/c_api.md at the pin). A value
// is a string, number, bool, list of numbers, {"image": PATH} or a list of them, or for
// "loras" a list of {"path", "multiplier", "is_high_noise"} (the last two optional). Every stage of one generation takes the same
// context and params. A stage loads only the components it runs, except that every call
// VAE-encodes the request's images (init, reference, control) and so loads the VAE.
// The one-shot reply is one JSON line on stdout, {"outputs": [...]} or {"error": {"code",
// "message"}}; the library's log goes to stderr.
//
// --serve reads one JSON line per operation on stdin (or from the client of --socket), each with an "id" its reply echoes:
//
//   {"op": "submit", "capability", "params", "inputs", "output_dir", "preview"?}  -> {"job"}
//   {"op": "status", "job"}    -> {"state", "progress", "stage", "error"?, "held_vram_mb"? (once it ended, as stats)}
//   {"op": "cancel", "job"}    -> {"state"}
//   {"op": "result", "job"}    -> {"outputs": {NAME: {"path"} or a list of them}, "used", "stats"?}
//                                 (stats: {"peak_vram_mb", "held_vram_mb", "seconds"}: the device memory it held at its peak, and what its
//                                 loaded models took when it ended, peak_memory.h)
//   {"op": "shutdown"}         -> {}, then it exits; so does it when stdin closes (with --socket, when a client hangs up, only its jobs end)
//
// The capability is the operation: text.encode (encode), latent.sample (sample),
// latent.decode (decode), latent.encode (vae_encode), image.upscale (upscale), image.restore (restore), image.reconstruct
// (reconstruct, when ONNX Runtime opens), image.removebg (removebg, the same), image.segment (segment, the same), image.object3d (object3d, when it has CUDA). params.context is the request's
// "context" and the other params its "params"; inputs.conditioning, .latent, .init_latent,
// .image, .mask and .frames ({"path"}) are its input files, and its outputs are written into output_dir
// as conditioning.bin, latent.bin, image.png (an upscale of frames: the folder frames-out/), points.ply, splat.ply, mask.png. Jobs
// run one at a time, in order. Unasked, it writes
// {"op": "status", "job", "state", "progress", "stage", "error"?, "preview"?} lines as a job moves.
// A latent.sample submit with "preview" ("proj", "tae" or "vae"; anything else is none) also
// writes about 8 pictures of the sampling to output_dir/preview.png, one after the other (each
// renamed over the last), and a status line with "preview": PATH tells each is there. A key an
// older helper does not know is ignored, and a status line's unknown key is ignored by an older Fugue.
// An error is {"error": {"code", "message"}}; out of memory is "out_of_memory".
//
// Loaded models stay loaded between jobs (one context per set of context options) until their
// memory is needed: before loading, the least recently used contexts are freed while the device
// has less free memory than the new one's files take, and a load or a generation that runs out
// of memory frees the others and is tried once more.
//
// --serve-http serves the same jobs as POST /fugue/v1/{describe,models,submit,status,cancel,result,
// shutdown}, the chunked upload of large inputs (upload_*, upload.h), GET /fugue/v1/result/<job>/<i> and GET /fugue/v1/preview/<job> (the
// newest sampling frame, a PNG, when the status has "preview_seq"), JSON bodies and a bearer key; the contract is in
// README.md. There the host makes each job's work dir, inputs arrive as {"data", "format"}, model
// files are named by handle ({"name", "sha256", "size"}) and found under --models, and the
// outputs are fetched as files.

#include <algorithm>
#include <array>
#include <fcntl.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ggml-backend.h"
#include "json.hpp"
#include "stable-diffusion.h"
#include "engine_error.h"
#include "fetch.h"
#include "job_refs.h"
#include "model_pick.h"
#include "model_upload.h"
#include "onnx_stage.h"
#include "peak_memory.h"
#include "restore.h"
#include "serve_flags.h"
#include "sha256.h"
#include "stage_reads.h"
#include "strength_args.h"
#include "upload.h"

#ifdef FUGUE_HELPER_ONNX
#include <dlfcn.h>

#include "object3d.h"
#include "birefnet.h"
#include "onnxruntime_cxx_api.h"
#include "onnx_image.h"
#include "reconstruct.h"
#include "sam.h"
#include "sam_run.h"
#include "sam_zip.h"
#endif

// stb and json.hpp come from stable-diffusion.cpp's thirdparty/, a system include folder here
// (CMakeLists.txt): their warnings are not ours.
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "httplib.h"

#ifndef FUGUE_HELPER_VERSION
#define FUGUE_HELPER_VERSION "unknown"
#endif
#ifndef FUGUE_BUILD_FORK
#define FUGUE_BUILD_FORK "unknown"
#endif
#ifndef FUGUE_BUILD_GGML
#define FUGUE_BUILD_GGML "unknown"
#endif
#ifndef FUGUE_BUILD_CUTLASS
#define FUGUE_BUILD_CUTLASS ""
#endif
#ifndef FUGUE_BACKEND
#define FUGUE_BACKEND "cpu"
#endif

using nlohmann::json;
using fugue_helper::Sha256;

namespace {

struct Failure {
    std::string code;
    std::string message;
};

[[noreturn]] void fail(const std::string &code, const std::string &message) { throw Failure{code, message}; }

// The last error line of the engine's log (#542): a failed component load says only "cannot load
// component", and the reason is logged. The log runs on the worker's thread, and a failure is read on it.
fugue_helper::EngineReason g_engineReason;

void rememberEngineLog(enum sd_log_level_t level, const char *text) {
    if (level == SD_LOG_ERROR)
        g_engineReason.record(text);
    else if (level == SD_LOG_WARN)
        g_engineReason.recordWarning(text);
}

std::string lastError() {
    const char *e = sd_get_last_error();
    return e && *e ? fugue_helper::withoutProgramPositions(g_engineReason.explain(e)) : "no detail";
}

// The error code of a failed library call: out of memory is its own code (spec 8.8). A compute that the
// engine answers with a bare failure ("upscale failed") after its log said device memory ran short is out
// of memory too (#805), with the log's own numbers.
void check(sd_status_t status, const std::string &what) {
    if (status == SD_STATUS_OK)
        return;
    if (status == SD_STATUS_GENERATION_FAILED)
        if (const std::string shortage = g_engineReason.shortage(); !shortage.empty())
            fail("out_of_memory", what + ": the GPU ran out of memory (" + fugue_helper::cappedReason(shortage) + ")");
    fail(status == SD_STATUS_OUT_OF_MEMORY ? "out_of_memory" : "helper_failed", what + ": " + lastError());
}

struct TensorFree {
    void operator()(sd_tensor_t *t) const { sd_tensor_free(t); }
};
using Tensor = std::unique_ptr<sd_tensor_t, TensorFree>;

Tensor loadImage(const std::string &path) {
    int w = 0, h = 0, channels = 0;
    unsigned char *pixels = stbi_load(path.c_str(), &w, &h, &channels, 3);
    if (!pixels)
        fail("input_invalid", "cannot read the image " + path);
    const int64_t shape[3] = {3, w, h};
    Tensor t(sd_tensor_create(SD_TENSOR_U8, 3, shape, pixels, static_cast<size_t>(w) * h * 3));
    stbi_image_free(pixels);
    if (!t)
        fail("helper_failed", "cannot make a tensor of " + path + ": " + lastError());
    return t;
}

// A mask: one channel (stbi converts a color file to gray), at the request's size. The library
// reads a mask with one channel (a color one would break FLUX.1 Fill's packing of it).
Tensor loadMask(const std::string &path, int width, int height) {
    int w = 0, h = 0, channels = 0;
    unsigned char *pixels = stbi_load(path.c_str(), &w, &h, &channels, 1);
    if (!pixels)
        fail("input_invalid", "cannot read the mask " + path);
    if (w != width || h != height) {
        stbi_image_free(pixels);
        fail("input_invalid", "the mask is " + std::to_string(w) + "x" + std::to_string(h) + ", the request " +
                                  std::to_string(width) + "x" + std::to_string(height));
    }
    const int64_t shape[3] = {1, w, h};
    Tensor t(sd_tensor_create(SD_TENSOR_U8, 3, shape, pixels, static_cast<size_t>(w) * h));
    stbi_image_free(pixels);
    if (!t)
        fail("helper_failed", "cannot make a tensor of " + path + ": " + lastError());
    return t;
}

// The library's version names of the inpaint models (sd_get_model_version_name, at the pin): they
// take the masked picture as part of the conditioning. README.md: re-check them when the pin moves.
bool isInpaintVersion(const char *name) {
    static const char *const names[] = {"SD 1.x Inpaint", "SD 2.x Inpaint", "SDXL Inpaint", "Flux Fill", "Flex.2"};
    for (const char *n : names)
        if (name && std::string(name) == n)
            return true;
    return false;
}

void saveImage(const sd_tensor_t *image, const std::string &path) {
    if (sd_tensor_type(image) != SD_TENSOR_U8 || sd_tensor_rank(image) != 3)
        fail("helper_failed", "the library returned an image of an unexpected shape");
    const int c = static_cast<int>(sd_tensor_dim(image, 0));
    const int w = static_cast<int>(sd_tensor_dim(image, 1));
    const int h = static_cast<int>(sd_tensor_dim(image, 2));
    if (!stbi_write_png(path.c_str(), w, h, c, sd_tensor_data(image), w * c))
        fail("helper_failed", "cannot write " + path);
}

// A video as YUV4MPEG2 (4:2:0, full range, the library's U8 [C,W,H,T] frames): a plain file every
// ffmpeg reads, with the size and rate in its header. The helper links no video codec; Fugue
// encodes it (spec 8.10).
void saveVideo(const sd_video_t &video, const std::string &path) {
    const sd_tensor_t *frames = video.data;
    if (!frames || sd_tensor_type(frames) != SD_TENSOR_U8 || sd_tensor_rank(frames) != 4 || sd_tensor_dim(frames, 0) != 3)
        fail("helper_failed", "the library returned a video of an unexpected shape");
    const int64_t w = sd_tensor_dim(frames, 1), h = sd_tensor_dim(frames, 2), count = sd_tensor_dim(frames, 3);
    if (w <= 0 || h <= 0 || count <= 0)
        fail("helper_failed", "the library returned an empty video");
    const auto *pixels = static_cast<const unsigned char *>(sd_tensor_data(frames));
    FILE *out = std::fopen(path.c_str(), "wb");
    if (!out)
        fail("helper_failed", "cannot write " + path);
    const int fps = video.fps > 0 ? video.fps : 16;
    std::fprintf(out, "YUV4MPEG2 W%lld H%lld F%d:1 Ip A1:1 C420jpeg\n", static_cast<long long>(w), static_cast<long long>(h), fps);
    const int64_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    std::vector<unsigned char> y(static_cast<size_t>(w * h)), u(static_cast<size_t>(cw * ch)), v(static_cast<size_t>(cw * ch));
    bool ok = true;
    for (int64_t f = 0; f < count && ok; ++f) {
        const unsigned char *frame = pixels + static_cast<size_t>(f * w * h * 3);
        for (int64_t j = 0; j < ch; ++j)
            for (int64_t i = 0; i < cw; ++i) {
                int su = 0, sv = 0, n = 0; // the chroma of a 2x2 block, averaged
                for (int64_t dj = 0; dj < 2; ++dj)
                    for (int64_t di = 0; di < 2; ++di) {
                        const int64_t jj = std::min(h - 1, 2 * j + dj), ii = std::min(w - 1, 2 * i + di);
                        const unsigned char *p = frame + (jj * w + ii) * 3;
                        const float r = p[0], g = p[1], b = p[2];
                        y[static_cast<size_t>(jj * w + ii)] = static_cast<unsigned char>(std::lround(0.299f * r + 0.587f * g + 0.114f * b));
                        su += static_cast<int>(std::lround(128 - 0.168736f * r - 0.331264f * g + 0.5f * b));
                        sv += static_cast<int>(std::lround(128 + 0.5f * r - 0.418688f * g - 0.081312f * b));
                        ++n;
                    }
                u[static_cast<size_t>(j * cw + i)] = static_cast<unsigned char>(std::clamp((su + n / 2) / n, 0, 255));
                v[static_cast<size_t>(j * cw + i)] = static_cast<unsigned char>(std::clamp((sv + n / 2) / n, 0, 255));
            }
        ok = std::fputs("FRAME\n", out) >= 0 && std::fwrite(y.data(), 1, y.size(), out) == y.size() &&
             std::fwrite(u.data(), 1, u.size(), out) == u.size() && std::fwrite(v.data(), 1, v.size(), out) == v.size();
    }
    ok = (std::fclose(out) == 0) && ok;
    if (!ok)
        fail("helper_failed", "cannot write " + path);
}

// The size, rate and frame count of a YUV4MPEG2 file (4:2:0), from its header and its length.
struct Y4m {
    int width = 0, height = 0, fps = 0, frames = 0;
};

Y4m readY4mHeader(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    std::string line;
    if (!in || !std::getline(in, line) || line.rfind("YUV4MPEG2", 0) != 0)
        fail("input_invalid", path + " is not a YUV4MPEG2 video");
    Y4m clip;
    int num = 0, den = 1;
    bool is420 = true;
    std::istringstream fields(line);
    std::string field;
    fields >> field;
    while (fields >> field) {
        if (field[0] == 'W')
            clip.width = std::atoi(field.c_str() + 1);
        else if (field[0] == 'H')
            clip.height = std::atoi(field.c_str() + 1);
        else if (field[0] == 'F')
            std::sscanf(field.c_str() + 1, "%d:%d", &num, &den);
        else if (field[0] == 'C')
            is420 = field.compare(1, 3, "420") == 0;
    }
    if (!is420 || clip.width <= 0 || clip.height <= 0)
        fail("input_invalid", "a video must be YUV4MPEG2 4:2:0 with a size: " + path);
    clip.fps = std::max(1, den > 0 ? static_cast<int>(std::lround(double(num) / den)) : 16);
    std::error_code ignored;
    const auto total = static_cast<long long>(std::filesystem::file_size(path, ignored));
    const long long chroma = static_cast<long long>((clip.width + 1) / 2) * ((clip.height + 1) / 2);
    const long long frame = 6 + static_cast<long long>(clip.width) * clip.height + 2 * chroma; // "FRAME\n" and the planes
    clip.frames = static_cast<int>((total - static_cast<long long>(line.size()) - 1) / frame);
    if (clip.frames <= 0)
        fail("input_invalid", "the video has no frames: " + path);
    return clip;
}

bool isImage(const json &v) { return v.is_object() && v.contains("image") && v["image"].is_string(); }

// Sets one option from its JSON value.
void setOption(sd_opt_t *opt, const std::string &key, const json &v) {
    const char *k = key.c_str();
    const std::string what = "option " + key;
    if (v.is_string()) {
        check(sd_opt_set_string(opt, k, v.get<std::string>().c_str()), what);
    } else if (v.is_boolean()) {
        check(sd_opt_set_bool(opt, k, v.get<bool>()), what);
    } else if (v.is_number_integer()) {
        // A whole number may be meant for a float option ("cfg_scale": 1).
        const sd_status_t status = sd_opt_set_int(opt, k, v.get<int64_t>());
        check(status == SD_STATUS_TYPE_MISMATCH ? sd_opt_set_float(opt, k, v.get<double>()) : status, what);
    } else if (v.is_number()) {
        check(sd_opt_set_float(opt, k, v.get<double>()), what);
    } else if (isImage(v)) {
        check(sd_opt_set_tensor(opt, k, loadImage(v["image"].get<std::string>()).get()), what);
    } else if (v.is_array() && !v.empty() && isImage(v[0])) {
        std::vector<Tensor> owned;
        std::vector<const sd_tensor_t *> tensors;
        for (const json &item : v) {
            if (!isImage(item))
                fail("input_invalid", what + ": every item must be an image");
            owned.push_back(loadImage(item["image"].get<std::string>()));
            tensors.push_back(owned.back().get());
        }
        check(sd_opt_set_tensors(opt, k, tensors.data(), tensors.size()), what);
    } else if (key == "loras" && v.is_array()) {
        std::vector<sd_lora_t> loras;
        for (const json &item : v)
            loras.push_back({item.value("is_high_noise", false), item.value("multiplier", 1.0f),
                             item.at("path").get_ref<const std::string &>().c_str()});
        check(sd_opt_set_loras(opt, k, loras.data(), loras.size()), what);
    } else if (v.is_array()) {
        std::vector<float> numbers;
        for (const json &item : v) {
            if (!item.is_number())
                fail("input_invalid", what + ": a list must hold numbers, images or loras");
            numbers.push_back(item.get<float>());
        }
        check(sd_opt_set_floats(opt, k, numbers.data(), numbers.size()), what);
    } else {
        fail("input_invalid", what + " has a value of an unsupported kind");
    }
}

struct OptFree {
    void operator()(sd_opt_t *o) const { sd_opt_free(o); }
};
using Opt = std::unique_ptr<sd_opt_t, OptFree>;

std::string required(const json &request, const char *field) {
    if (!request.contains(field) || !request[field].is_string() || request[field].get<std::string>().empty())
        fail("input_invalid", std::string("\"") + field + "\" is required for " + request.value("op", ""));
    return request[field].get<std::string>();
}

// The free memory of the device the models load on (the first GPU), in bytes; as good as
// unlimited without one (a CPU build).
size_t freeDeviceMemory() {
    for (size_t i = 0; i < ggml_backend_dev_count(); ++i) {
        ggml_backend_dev_t device = ggml_backend_dev_get(i);
        const enum ggml_backend_dev_type type = ggml_backend_dev_type(device);
        if (type != GGML_BACKEND_DEVICE_TYPE_GPU && type != GGML_BACKEND_DEVICE_TYPE_IGPU)
            continue;
        size_t free = 0, total = 0;
        ggml_backend_dev_memory(device, &free, &total);
        return free;
    }
    return std::numeric_limits<size_t>::max();
}

// The free and total memory of the first GPU, in bytes; nothing without one (a CPU build). On unified memory (the GB10)
// the device's figures are the shared memory's.
std::optional<std::pair<size_t, size_t>> deviceMemory() {
    for (size_t i = 0; i < ggml_backend_dev_count(); ++i) {
        ggml_backend_dev_t device = ggml_backend_dev_get(i);
        const enum ggml_backend_dev_type type = ggml_backend_dev_type(device);
        if (type != GGML_BACKEND_DEVICE_TYPE_GPU && type != GGML_BACKEND_DEVICE_TYPE_IGPU)
            continue;
        size_t free = 0, total = 0;
        ggml_backend_dev_memory(device, &free, &total);
        return std::make_pair(free, total);
    }
    return std::nullopt;
}

// What the helper's loaded models take, and the device as the last job left it (peak_memory.h): describe's gpu_memory.
fugue_helper::HeldMemory g_held;

// The name the first GPU gives itself ("NVIDIA GeForce RTX 4090"), or empty without one: what names a pod in the app's cache keys.
std::string deviceName() {
    for (size_t i = 0; i < ggml_backend_dev_count(); ++i) {
        ggml_backend_dev_t device = ggml_backend_dev_get(i);
        const enum ggml_backend_dev_type type = ggml_backend_dev_type(device);
        if (type == GGML_BACKEND_DEVICE_TYPE_GPU || type == GGML_BACKEND_DEVICE_TYPE_IGPU) {
            const char *name = ggml_backend_dev_description(device);
            return name ? name : "";
        }
    }
    return {};
}

// What loading the model files of `options` takes, about: their sizes (the weights), and a fifth
// more for the buffers.
size_t memoryFor(const json &options) {
    size_t bytes = 0;
    for (const auto &[key, value] : options.items()) {
        const std::string suffix = "_path";
        if (!value.is_string() || key.size() < suffix.size() || key.compare(key.size() - suffix.size(), suffix.size(), suffix) != 0)
            continue;
        std::error_code ignored;
        const auto size = std::filesystem::file_size(value.get<std::string>(), ignored);
        if (!ignored)
            bytes += size;
    }
    return bytes + bytes / 5;
}

// The context options the helper adds unless the request sets them. On CUDA, SageAttention for the
// diffusion model (#382): about a third less attention time, and the pictures look the same (33-39
// dB PSNR against flash attention on Klein 9B); a request sends "sage_attn": false to keep flash
// attention. The library falls back to flash attention where its kernel does not apply.
json withDefaults(json options) {
    if (std::string(FUGUE_BACKEND) == "cuda" && !options.contains("sage_attn"))
        options["sage_attn"] = true;
    return options;
}

// The loaded contexts, one per set of context options, least recently used first.
class Contexts {
public:
    Contexts() = default;
    Contexts(const Contexts &) = delete;
    Contexts &operator=(const Contexts &) = delete;
    ~Contexts() { clear(); }

    // The one upscaler kept loaded between upscale jobs, by model file and tile size: a video comes
    // as a job per chunk of frames and must not read the model again for each. It is freed before a
    // diffusion context loads, by dropOthers and by clear, like any other model here.
    sd_upscaler_t *upscaler(const std::string &model, const json &tile) {
        const std::string key = model + "|" + tile.dump();
        if (m_upscaler && m_upscalerKey == key)
            return m_upscaler;
        dropUpscaler();
        Opt load(sd_upscaler_opt_create());
        if (!load)
            fail("out_of_memory", "cannot create the options");
        check(sd_opt_set_string(load.get(), "model_path", model.c_str()), "model_path");
        if (!tile.is_null())
            setOption(load.get(), "tile_size", tile);
        const std::string name = std::filesystem::path(model).filename().string();
        const sd_status_t created = sd_upscaler_create(load.get(), &m_upscaler);
        if (created == SD_STATUS_LOAD_FAILED)
            fail("model_unsupported", "cannot load the upscale model " + name +
                                          ": the engine runs ESRGAN (RRDBNet) 4x models and MoSR; a 2x model that unshuffles pixels (Real-ESRGAN x2plus) is not supported");
        check(created, "loading the upscale model " + name);
        m_upscalerKey = key;
        return m_upscaler;
    }

    sd_ctx_t *get(const json &requested) {
        const json options = withDefaults(requested);
        const std::string key = options.dump();
        for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
            if (it->key == key) {
                m_entries.splice(m_entries.end(), m_entries, it);
                return m_entries.back().ctx;
            }
        dropUpscaler();
        const size_t needed = memoryFor(options);
        while (!m_entries.empty() && freeDeviceMemory() < needed)
            dropFirst();
        Opt context(sd_ctx_opt_create());
        if (!context)
            fail("out_of_memory", "cannot create the context options");
        for (const auto &[name, value] : options.items())
            setOption(context.get(), name, value);
        sd_ctx_t *ctx = nullptr;
        sd_status_t status = sd_ctx_create(context.get(), &ctx);
        if (status == SD_STATUS_OUT_OF_MEMORY && !m_entries.empty()) {
            clear();
            status = sd_ctx_create(context.get(), &ctx);
        }
        check(status, "loading the models");
        m_entries.push_back({key, ctx});
        return ctx;
    }

    // Frees every context but `keep`; false when there was none to free.
    bool dropOthers(sd_ctx_t *keep) {
        bool dropped = dropUpscaler();
        for (auto it = m_entries.begin(); it != m_entries.end();) {
            if (it->ctx == keep) {
                ++it;
                continue;
            }
            sd_ctx_free(it->ctx);
            it = m_entries.erase(it);
            dropped = true;
        }
        return dropped;
    }

    // Room for a model that is not the engine's (image.reconstruct's ONNX session): the upscaler, then the least recently used
    // contexts, are freed while the device has less free memory than `needed`.
    void makeRoom(size_t needed) {
        if (freeDeviceMemory() >= needed)
            return;
        dropUpscaler();
        while (!m_entries.empty() && freeDeviceMemory() < needed)
            dropFirst();
    }

    void clear() {
        while (!m_entries.empty())
            dropFirst();
        dropUpscaler();
    }

    // No model is loaded here (a restore's DGL context lives only as long as its job).
    bool empty() const { return m_entries.empty() && !m_upscaler; }

private:
    bool dropUpscaler() {
        if (!m_upscaler)
            return false;
        sd_upscaler_free(m_upscaler);
        m_upscaler = nullptr;
        return true;
    }

    void dropFirst() {
        sd_ctx_free(m_entries.front().ctx);
        m_entries.pop_front();
    }

    struct Entry {
        std::string key;
        sd_ctx_t *ctx;
    };
    std::list<Entry> m_entries;
    sd_upscaler_t *m_upscaler = nullptr;
    std::string m_upscalerKey;
};

// What a job tells the server it is running, and asks of it.
struct Hooks {
    // Told the context just before the generation (false from it: cancelled, do not start) and
    // null after it.
    std::function<bool(sd_ctx_t *)> running;
    // The same for a restore, which runs on a DGL context: told it before the run (false: cancelled) and
    // null after; the server cancels it with sd_dgl_ctx_cancel.
    std::function<bool(sd_dgl_ctx_t *)> runningDgl;
    // The same for a run outside the engine (a reconstruct's ONNX Runtime run): told how to stop it before it starts (false:
    // cancelled) and an empty function after; the server calls it on cancel, from its own thread.
    std::function<bool(std::function<void()>)> runningStop;
    // True once the job is cancelled: polled between the frames of an upscale, which has no
    // cancel inside a frame.
    std::function<bool()> cancelled;
    // The share of an upscale's frames done, 0 to 1 (a job of one image reports its tiles through
    // the library's own callback).
    std::function<void(double)> progress;
    // A preview frame of the sampling was written to this file (the request's "preview_file").
    std::function<void(const std::string &)> preview;
};

// The library's preview callback for the length of one sampling call (op "sample"): the request's
// "preview" is the mode (proj, tae or vae) and "preview_file" where each frame goes, written beside
// it and renamed over it, so a reader never sees half a picture. About 8 frames a run, whatever the
// steps. A video model has none (the frames of a clip are not worth their cost). Without
// "preview", with "off", or in a request no one listens to, it does nothing; the library's
// callback is global, and the worker runs one job at a time.
class PreviewScope {
public:
    PreviewScope(const json &request, const Hooks &hooks, bool video, const std::string &version) : m_hooks(hooks) {
        std::string mode = request.value("preview", "");
        m_file = request.value("preview_file", "");
        if (video || m_file.empty() || !hooks.preview || (mode != "proj" && mode != "tae" && mode != "vae"))
            return;
        // A tiny autoencoder needs its file (context "taesd_path"); without it, the cheap projection.
        if (mode == "tae" && !request.value("context", json::object()).contains("taesd_path"))
            mode = "proj";
        const json params = request.value("params", json::object());
        const json &asked = params.contains("sample.steps") ? params["sample.steps"] : params.value("steps", json());
        int steps = asked.is_number() ? asked.get<int>() : 20;
        // A schedule cut asks for a longer schedule than it runs (strength_args.h).
        if (params.contains("strength") && params["strength"].is_number())
            steps = fugue_helper::sampledSteps(steps, params.value("sample.args", std::string()), version,
                                               params["strength"].get<double>());
        m_active = sd_set_preview_callback(&PreviewScope::frame, mode.c_str(), std::max(1, (steps + 7) / 8), true, false,
                                           this) == SD_STATUS_OK;
    }
    ~PreviewScope() {
        if (m_active)
            sd_set_preview_callback(nullptr, "none", 1, false, false, nullptr);
    }
    PreviewScope(const PreviewScope &) = delete;
    PreviewScope &operator=(const PreviewScope &) = delete;

private:
    static void frame(int, int count, const sd_tensor_t *const *frames, bool, void *data) {
        auto *self = static_cast<PreviewScope *>(data);
        const sd_tensor_t *image = count > 0 && frames ? frames[0] : nullptr;
        if (!image || sd_tensor_type(image) != SD_TENSOR_U8 || sd_tensor_rank(image) != 3)
            return;
        const int c = static_cast<int>(sd_tensor_dim(image, 0));
        const int w = static_cast<int>(sd_tensor_dim(image, 1));
        const int h = static_cast<int>(sd_tensor_dim(image, 2));
        const std::string temporary = self->m_file + ".tmp";
        std::error_code ignored;
        if (!stbi_write_png(temporary.c_str(), w, h, c, sd_tensor_data(image), w * c))
            return;
        std::filesystem::rename(temporary, self->m_file, ignored);
        if (!ignored)
            self->m_hooks.preview(self->m_file);
    }

    const Hooks &m_hooks;
    std::string m_file;
    bool m_active = false;
};

// One image through the upscaler (the library's tiling reports each tile as progress).
void upscaleImage(sd_upscaler_t *upscaler, const std::string &in, const std::string &out) {
    Opt options(sd_upscale_opt_create());
    if (!options)
        fail("out_of_memory", "cannot create the options");
    check(sd_opt_set_tensor(options.get(), "image", loadImage(in).get()), "image");
    sd_result_t *result = nullptr;
    check(sd_upscale(upscaler, options.get(), &result), "upscale");
    std::unique_ptr<sd_result_t, void (*)(sd_result_t *)> resultOwner(result, sd_result_free);
    if (sd_result_get_image_count(result) == 0)
        fail("helper_failed", "no image was made");
    saveImage(sd_result_get_image(result, 0), out);
}

// image.upscale (spec 8.1): an image, or a folder of frames, through an upscale model (ESRGAN,
// MoSR), tiled by the library's own tiling (params.tile_size, overlap a quarter) so a large image
// fits in memory. The upscaler stays loaded between jobs (Contexts::upscaler), so a video's chunks
// do not read the model again. "frames" is a folder of PNGs: each one is upscaled in file-name
// order into "frames_output" under the same name, one at a time (a frame is never held with its
// neighbours), the progress is the frames done, and a cancel is heard between frames, as the
// library has no hook inside one. A single image's cancel is the provider's: the helper is ended
// after the grace period (spec 9.6).
json upscaleOnce(const json &request, Contexts &contexts, const Hooks &hooks, const json &tile) {
    const json context = request.value("context", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for upscale");
    if (!request.contains("frames")) {
        sd_upscaler_t *upscaler = contexts.upscaler(model, tile);
        upscaleImage(upscaler, required(request, "image"), required(request, "output"));
        return {{"outputs", json::array({json{{"image", request["output"]}}})}, {"scale", sd_upscaler_get_scale(upscaler)}};
    }
    namespace fs = std::filesystem;
    const fs::path in = required(request, "frames"), out = required(request, "frames_output");
    std::vector<fs::path> names;
    std::error_code ignored;
    for (const auto &entry : fs::directory_iterator(in, ignored))
        if (entry.is_regular_file() && entry.path().extension() == ".png")
            names.push_back(entry.path().filename());
    std::sort(names.begin(), names.end());
    if (names.empty())
        fail("input_invalid", "no PNG frames in " + in.string());
    fs::create_directories(out, ignored);
    int scale = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        if (hooks.cancelled && hooks.cancelled())
            fail("cancelled", "upscale was cancelled");
        // Written beside, then renamed: a frame is either whole or not there.
        const fs::path part = out / (names[i].string() + ".part"), done = out / names[i];
        try {
            sd_upscaler_t *upscaler = contexts.upscaler(model, tile);
            scale = sd_upscaler_get_scale(upscaler);
            upscaleImage(upscaler, (in / names[i]).string(), part.string());
        } catch (const Failure &failure) {
            // The loaded models may hold the memory it needs: free them, and try this frame once more.
            if (failure.code != "out_of_memory" || !contexts.dropOthers(nullptr))
                throw;
            upscaleImage(contexts.upscaler(model, tile), (in / names[i]).string(), part.string());
        }
        fs::rename(part, done);
        if (hooks.progress)
            hooks.progress(double(i + 1) / names.size());
    }
    return {{"outputs", json::array({json{{"frames", out.string()}}})}, {"scale", scale}, {"frames", names.size()}};
}

json runUpscale(const json &request, Contexts &contexts, const Hooks &hooks) {
    const json params = request.value("params", json::object());
    const json tile = params.contains("tile_size") ? params["tile_size"] : json();
    try {
        return upscaleOnce(request, contexts, hooks, tile);
    } catch (const Failure &failure) {
        if (failure.code != "out_of_memory")
            throw;
        // The loaded models may hold the memory it needs: free them. The tile drives the peak memory: try once more
        // with a smaller one (a quarter of the memory at half the side), as long as there is a smaller one (#805).
        const bool dropped = contexts.dropOthers(nullptr);
        const int64_t now = tile.is_number() ? tile.get<int64_t>() : 0;
        const int64_t smaller = fugue_helper::smallerUpscaleTile(now);
        if (!dropped && smaller >= (now > 0 ? now : 512))
            throw;
        return upscaleOnce(request, contexts, hooks, smaller);
    }
}

// image.restore: SeedVR2 through the library's DGL (the pin has no vid_upscale call; its docs/models/seedvr2.md
// script is the model). The picture is already the size it should end at (Fugue scales it, so the
// reference of the colour fix is the same picture). The program, the limits and the progress bar are in
// restore.h; this reads the request, checks it before anything is freed, and runs the program on a DGL
// context made for the job.
struct DglFree {
    void operator()(sd_dgl_ctx_t *c) const { sd_dgl_ctx_free(c); }
};
struct DglResultFree {
    void operator()(sd_dgl_result_t *r) const { sd_dgl_result_free(r); }
};

// The tracker the global tile callback feeds while a restore runs (both run on the worker thread).
fugue_helper::RestoreProgress *g_restoreProgress = nullptr;

// A whole number in [low, high] from a request value, or a refusal naming the field.
int64_t wholeNumber(const json &params, const char *field, int64_t fallback) {
    if (!params.contains(field))
        return fallback;
    const json &value = params[field];
    if (value.is_number_integer() || value.is_number_unsigned())
        return value.get<int64_t>();
    if (value.is_number_float() && std::isfinite(value.get<double>()) && value.get<double>() == std::floor(value.get<double>()) &&
        std::fabs(value.get<double>()) < 9e15)
        return static_cast<int64_t>(value.get<double>());
    fail("input_invalid", std::string(field) + " must be a whole number");
}

// The tensor names of a safetensors or GGUF file's header (empty when it is neither or cannot be read).
std::set<std::string> tensorNames(const std::string &path) {
    std::set<std::string> names;
    std::ifstream in(path, std::ios::binary);
    char magic[4] = {};
    if (!in.read(magic, 4))
        return names;
    const auto u64 = [&] {
        uint64_t v = 0;
        in.read(reinterpret_cast<char *>(&v), 8);
        return in ? v : uint64_t(~0ull);
    };
    const auto u32 = [&] {
        uint32_t v = 0;
        in.read(reinterpret_cast<char *>(&v), 4);
        return v;
    };
    const auto text = [&](uint64_t limit) {
        const uint64_t length = u64();
        if (!in || length > limit)
            return std::string("\1");
        std::string value(length, '\0');
        in.read(value.data(), static_cast<std::streamsize>(length));
        return value;
    };
    if (std::memcmp(magic, "GGUF", 4) == 0) {
        u32(); // version
        const uint64_t tensors = u64(), pairs = u64();
        if (!in || tensors > 1'000'000 || pairs > 1'000'000)
            return names;
        // A value: its type, then the bytes; an array is a type and a count, then that many values.
        std::function<bool(uint32_t)> skip = [&](uint32_t type) {
            static const int sizes[] = {1, 1, 2, 2, 4, 4, 4, 1, 0, 0, 8, 8, 8};
            if (type == 8)
                return text(1 << 28) != "\1" && bool(in);
            if (type == 9) {
                const uint32_t inner = u32();
                const uint64_t count = u64();
                if (!in || inner > 12 || count > (1ull << 32))
                    return false;
                if (inner != 8 && inner != 9) {
                    in.seekg(static_cast<std::streamoff>(count * sizes[inner]), std::ios::cur);
                    return bool(in);
                }
                for (uint64_t i = 0; i < count; ++i)
                    if (!skip(inner))
                        return false;
                return true;
            }
            if (type > 12)
                return false;
            in.seekg(sizes[type], std::ios::cur);
            return bool(in);
        };
        for (uint64_t i = 0; i < pairs; ++i) {
            if (text(1 << 20) == "\1" || !skip(u32()))
                return names;
        }
        for (uint64_t i = 0; i < tensors; ++i) {
            const std::string name = text(1 << 20);
            if (name == "\1")
                return {};
            names.insert(name);
            const uint32_t dims = u32();
            if (!in || dims > 8)
                return {};
            in.seekg(static_cast<std::streamoff>(dims) * 8 + 4 + 8, std::ios::cur);
            if (!in)
                return {};
        }
        return names;
    }
    // safetensors: an 8-byte length (its first 4 bytes are already read), then a JSON object.
    in.seekg(0);
    const uint64_t length = u64();
    if (!in || length == 0 || length > (100ull << 20))
        return names;
    std::string header(length, '\0');
    if (!in.read(header.data(), static_cast<std::streamsize>(length)))
        return names;
    const json parsed = json::parse(header, nullptr, false);
    if (!parsed.is_object())
        return names;
    for (const auto &item : parsed.items())
        if (item.key() != "__metadata__")
            names.insert(item.key());
    return names;
}

json runRestore(const json &request, Contexts &contexts, const Hooks &hooks) {
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", ""), vae = context.value("vae_path", "");
    if (model.empty() || vae.empty())
        fail("input_invalid", "\"model_path\" and \"vae_path\" are required for restore");
    if (!fugue_helper::isValidUtf8(model) || !fugue_helper::isValidUtf8(vae))
        fail("input_invalid", "a model path is not valid UTF-8");
    const int64_t tile = wholeNumber(params, "tile_size", 512), overlap = wholeNumber(params, "overlap", 64);
    const int64_t seed = wholeNumber(params, "seed", 0);
    if (const std::string why = fugue_helper::restoreTilingError(tile, overlap); !why.empty())
        fail("input_invalid", why);
    if (seed < 0)
        fail("input_invalid", "seed must be a whole number of 0 or more");
    const std::string input = required(request, "image");
    Tensor image = loadImage(input);
    if (const std::string why = fugue_helper::restoreGeometryError(sd_tensor_dim(image.get(), 1), sd_tensor_dim(image.get(), 2)); !why.empty())
        fail("input_invalid", why);
    // The files are read for their tensor names before anything loaded is freed: the wrong file (a
    // Klein model, a GGUF without its embedding, a Flux VAE) fails here, as the upscaler's does.
    const auto unsupported = [](const std::string &file, const std::string &why) {
        fail("model_unsupported", std::filesystem::path(file).filename().string() + ": " + why);
    };
    for (const auto &[file, vaeFile] : {std::pair{model, false}, std::pair{vae, true}}) {
        const std::set<std::string> names = tensorNames(file);
        if (names.empty())
            unsupported(file, "cannot read its tensor names (a .safetensors or .gguf file is needed)");
        if (const std::string why = vaeFile ? fugue_helper::restoreVaeError(names) : fugue_helper::restoreModelError(names); !why.empty())
            unsupported(file, why);
    }
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "restore was cancelled");
    // Free what is loaded (an upscaler, a diffusion context): the DiT needs the whole card.
    contexts.dropOthers(nullptr);
    std::unique_ptr<sd_dgl_ctx_t, DglFree> dgl(sd_dgl_ctx_create_once());
    if (!dgl)
        fail("out_of_memory", "cannot create the DGL context");
    sd_dgl_ctx_set(dgl.get(), "embed_metadata", "off");
    struct Bar {
        fugue_helper::RestoreProgress tracker;
        const Hooks *hooks;
    } bar{{}, &hooks};
    sd_dgl_ctx_set_progress_callback(
        dgl.get(),
        [](const sd_generation_progress_t *progress, void *data) {
            auto *self = static_cast<Bar *>(data);
            if (!progress || !progress->stage)
                return;
            self->tracker.stage(progress->stage, progress->completed, progress->total);
            if (self->hooks->progress)
                self->hooks->progress(self->tracker.value());
        },
        &bar);
    g_restoreProgress = &bar.tracker;
    // A cancel asked while it loaded is heard here; later ones reach the run through sd_dgl_ctx_cancel.
    if (hooks.runningDgl && !hooks.runningDgl(dgl.get())) {
        g_restoreProgress = nullptr;
        fail("cancelled", "restore was cancelled");
    }
    const std::string source = fugue_helper::restoreScript(json(model).dump(), json(vae).dump(), static_cast<int>(tile),
                                                           std::min(0.5, double(overlap) / double(tile)), seed);
    sd_dgl_input_t binding{};
    binding.name = "image";
    binding.kind = SD_DGL_INPUT_TENSOR;
    binding.value.tensor = image.get();
    sd_dgl_result_t *raw = nullptr;
    const sd_status_t status = sd_dgl_run(dgl.get(), source.c_str(), &binding, 1, &raw);
    std::unique_ptr<sd_dgl_result_t, DglResultFree> result(raw);
    g_restoreProgress = nullptr;
    if (hooks.runningDgl)
        hooks.runningDgl(nullptr);
    if (status == SD_STATUS_CANCELLED)
        fail("cancelled", "restore was cancelled");
    check(status, "restoring " + std::filesystem::path(input).filename().string());
    const sd_tensor_t *restored = sd_dgl_value_tensor(sd_dgl_value_field(sd_dgl_result_root(result.get()), "image"));
    if (!restored)
        fail("helper_failed", "no image was made");
    saveImage(restored, required(request, "output"));
    return {{"outputs", json::array({json{{"image", request["output"]}}})}};
}

namespace fs = std::filesystem;

// image.reconstruct: VGGT through ONNX Runtime (spec 8.1). The library is opened on first use (dlopen), so a host without
// it runs every other operation and `describe` leaves the capability out; the pure parts are reconstruct.h.
#ifdef FUGUE_HELPER_ONNX
struct OnnxRuntime {
    bool ok = false;
    std::string why;     // why not, when not
    std::string version; // the library's, when it opened
    Ort::Env *env = nullptr; // never freed: the process ends with _Exit
};

const OnnxRuntime &onnxRuntime() {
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

std::string lowered(std::string text) {
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// An ONNX Runtime failure as the helper's error: a device allocation that failed is out_of_memory.
[[noreturn]] void failOnnx(const Ort::Exception &e, const std::string &what) {
    const std::string text = lowered(e.what());
    if (text.find("out of memory") != std::string::npos || text.find("failed to allocate memory") != std::string::npos)
        fail("out_of_memory", what + ": the GPU ran out of memory (" + fugue_helper::cappedReason(e.what()) + ")");
    fail("helper_failed", what + ": " + fugue_helper::cappedReason(e.what()));
}

// An output as floats (the fp16 export's are float16), at least `need` of them: the first image's.
std::vector<float> outputFloats(const Ort::Value &value, const char *name, size_t need, const std::string &file) {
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
void appendCuda(Ort::SessionOptions &options) {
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
template <class Check> void checkModelFile(const fs::path &path, uintmax_t &weights, fugue_helper::OnnxGraph &graph, Check &&check) {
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

OnnxSession openOnnxSession(const fs::path &model, bool cuda, bool cudaRequired, const std::string &what) {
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

struct VggtOutputs {
    std::vector<float> pose, depth, confidence;
    std::string device; // where it ran: cuda or cpu
};

// One session for the job, on CUDA when `cuda`, released before it returns so the card is the next model's.
VggtOutputs runVggt(const fs::path &model, const std::string &inputName, int inputType, const fugue_helper::VggtInput &input, bool cuda,
                    bool cudaRequired, const Hooks &hooks) {
    const std::string file = model.filename().string();
    const auto started = std::chrono::steady_clock::now();
    OnnxSession opened = openOnnxSession(model, cuda, cudaRequired, "reconstruct");
    const std::unique_ptr<Ort::Session> &session = opened.session;
    VggtOutputs out;
    out.device = opened.device;
    if (hooks.progress)
        hooks.progress(fugue_helper::kReconstructLoaded);
    const auto loaded = std::chrono::steady_clock::now();

    const std::array<int64_t, 4> shape{1, 3, fugue_helper::kVggtSide, fugue_helper::kVggtSide};
    const Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Ort::Float16_t> half;
    std::vector<float> floats = input.chw; // CreateTensor does not copy, and wants a mutable buffer
    Ort::Value tensor{nullptr};
    if (inputType == 10) {
        half.reserve(floats.size());
        for (const float v : floats)
            half.emplace_back(v);
        tensor = Ort::Value::CreateTensor<Ort::Float16_t>(cpu, half.data(), half.size(), shape.data(), shape.size());
    } else {
        tensor = Ort::Value::CreateTensor<float>(cpu, floats.data(), floats.size(), shape.data(), shape.size());
    }
    const char *inputNames[] = {inputName.c_str()};
    const char *outputNames[] = {"pose_enc", "depth", "depth_conf"};
    Ort::RunOptions run;
    std::vector<Ort::Value> results;
    {
        const StopScope stop(hooks, run, "reconstruct");
        try {
            results = session->Run(run, inputNames, &tensor, 1, outputNames, 3);
        } catch (const Ort::Exception &e) {
            if (hooks.cancelled && hooks.cancelled())
                fail("cancelled", "reconstruct was cancelled");
            failOnnx(e, "running " + file);
        }
    }
    std::fprintf(stderr, "fugue-helper: reconstruct on %s: session %.2f s, run %.2f s\n", out.device.c_str(),
                 std::chrono::duration<double>(loaded - started).count(),
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - loaded).count());
    const size_t plane = size_t(fugue_helper::kVggtSide) * fugue_helper::kVggtSide;
    out.pose = outputFloats(results[0], "pose_enc", 9, file);
    out.depth = outputFloats(results[1], "depth", plane, file);
    out.confidence = outputFloats(results[2], "depth_conf", plane, file);
    return out; // the session ends here: its device memory goes back
}
#endif

// A half-written result does not stay behind.
void removeQuietly(const std::string &path) {
    std::error_code ignored;
    fs::remove(path, ignored);
}

json runReconstruct(const json &request, Contexts &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot reconstruct");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot reconstruct: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for reconstruct");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");

    // The model: the .onnx graph, its weights beside it. The weights file named instead means the graph beside it.
    fs::path path = model;
    std::error_code ec;
    if (path.extension() == ".onnx_data") {
        fs::path graphFile = path;
        graphFile.replace_extension(".onnx");
        if (!fs::is_regular_file(graphFile, ec))
            fail("model_missing", graphFile.filename().string() + " (the model's graph) is not beside its weights " + path.filename().string());
        path = graphFile;
    }
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph graph;
    checkModelFile(path, weights, graph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::vggtGraphError(g); });
    // The picture: a transparent part white, as VGGT's loader makes it.
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    unsigned char *pixels = stbi_load(input.c_str(), &width, &height, &channels, 4);
    if (!pixels)
        fail("input_invalid", "cannot read the image " + input);
    std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
    if (const std::string why = fugue_helper::reconstructImageError(width, height); !why.empty())
        fail("input_invalid", why);
    const std::vector<uint8_t> rgb = fugue_helper::overWhite(pixels, size_t(width) * height);
    pixelsOwner.reset();
    const fugue_helper::VggtInput vggtIn = fugue_helper::vggtInput(rgb.data(), width, height);
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "reconstruct was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kReconstructChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    // Room for twice the weights: the job peaks at about 1.4 times them on the card (measured: 2.4 GB of fp16 weights, 3.4 GB).
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) * 2);
    VggtOutputs outputs;
    try {
        outputs = runVggt(path, graph.inputs.front().name, graph.inputs.front().elemType, vggtIn, cuda, device == "cuda", hooks);
    } catch (const Failure &failure) {
        // The engine's loaded models may hold the memory it needs: free them, and try once more.
        if (failure.code != "out_of_memory" || !cuda || !contexts.dropOthers(nullptr))
            throw;
        outputs = runVggt(path, graph.inputs.front().name, graph.inputs.front().elemType, vggtIn, cuda, device == "cuda", hooks);
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kReconstructRan);
    const fugue_helper::PointCloud cloud =
        fugue_helper::vggtPoints(vggtIn, outputs.depth.data(), outputs.confidence.data(), outputs.pose.data(), width, height);
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    {
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        const std::string bytes = fugue_helper::pointCloudPly(cloud, outputs.device);
        file.write(bytes.data(), std::streamsize(bytes.size()));
        file.close(); // a full disk may only be told here
        if (!file) {
            removeQuietly(part);
            fail("helper_failed", "cannot write " + part);
        }
    }
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"points", out}}})}};
#endif
}

// image.removebg: BiRefNet through ONNX Runtime (spec 8.1), on the processor or CUDA. The pure parts are birefnet.h, the session's run
// onnx_image.h. The pattern of an ONNX image op: check the request and the graph before anything loads, one session for the job, the
// result written whole or not at all.
json runRemoveBackground(const json &request, Contexts &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot remove a background");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot remove a background: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for removebg");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");
    const json invertValue = params.value("invert", json(false));
    if (!invertValue.is_boolean())
        fail("input_invalid", "invert must be true or false");
    const json thresholdValue = params.value("threshold", json(0.0));
    if (!thresholdValue.is_number() || !(thresholdValue.get<double>() >= 0.0 && thresholdValue.get<double>() <= 1.0))
        fail("input_invalid", "threshold must be a number from 0 to 1");

    const fs::path path = model;
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph graph;
    checkModelFile(path, weights, graph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::birefnetGraphError(g); });
    const std::string file = path.filename().string();
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    // The size is read from the header and judged before the picture is decoded: a huge one must not take gigabytes first.
    if (!stbi_info(input.c_str(), &width, &height, &channels))
        fail("input_invalid", "cannot read the image " + input);
    if (const std::string why = fugue_helper::birefnetImageError(width, height); !why.empty())
        fail("input_invalid", why);
    unsigned char *pixels = stbi_load(input.c_str(), &width, &height, &channels, 4);
    if (!pixels)
        fail("input_invalid", "cannot read the image " + input);
    std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
    const auto [modelHeight, modelWidth] = fugue_helper::birefnetSize(graph);
    const std::vector<float> chw = fugue_helper::birefnetInput(pixels, width, height, modelHeight, modelWidth);
    pixelsOwner.reset();
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "removebg was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kBirefnetChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    constexpr size_t kWorkBytes = size_t(3000) << 20; // what a 1024 x 1024 run takes beside the weights (an estimate: not measured)
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) + kWorkBytes);

    const auto once = [&]() {
        const auto started = std::chrono::steady_clock::now();
        OnnxSession opened = openOnnxSession(path, cuda, device == "cuda", "removebg");
        if (hooks.progress)
            hooks.progress(fugue_helper::kBirefnetLoaded);
        const auto loaded = std::chrono::steady_clock::now();
        Ort::RunOptions run;
        fugue_helper::OnnxImageOutput output;
        {
            const StopScope stop(hooks, run, "removebg");
            try {
                output = fugue_helper::runOnnxImage(*opened.session, graph.inputs.front().name, graph.inputs.front().elemType, chw, modelHeight,
                                                    modelWidth, graph.outputs.front().name, run);
            } catch (const Ort::Exception &e) {
                if (hooks.cancelled && hooks.cancelled())
                    fail("cancelled", "removebg was cancelled");
                failOnnx(e, "running " + file);
            } catch (const fugue_helper::OnnxOutputError &e) {
                fail("model_unsupported", file + ": " + e.what());
            }
        }
        std::fprintf(stderr, "fugue-helper: removebg on %s: session %.2f s, run %.2f s\n", opened.device.c_str(),
                     std::chrono::duration<double>(loaded - started).count(),
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - loaded).count());
        return output; // the session ends here: its device memory goes back
    };
    fugue_helper::OnnxImageOutput output;
    try {
        output = once();
    } catch (const Failure &failure) {
        // The engine's loaded models may hold the memory it needs: free them, and try once more.
        if (failure.code != "out_of_memory" || !cuda || !contexts.dropOthers(nullptr))
            throw;
        output = once();
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kBirefnetRan);
    // One value a pixel: the last two dimensions are the plane's, and nothing else is more than 1 long.
    const size_t rank = output.shape.size();
    if (rank < 2 || output.shape[rank - 2] < 1 || output.shape[rank - 1] < 1 ||
        size_t(output.shape[rank - 2]) * size_t(output.shape[rank - 1]) != output.values.size())
        fail("model_unsupported", file + ": its output is not a plane of one value a pixel");
    const std::vector<uint8_t> mask =
        fugue_helper::birefnetMask(output.values.data(), int(output.shape[rank - 1]), int(output.shape[rank - 2]), width, height,
                                   invertValue.get<bool>(), thresholdValue.get<double>());
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    if (!stbi_write_png(part.c_str(), width, height, 1, mask.data(), width)) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + part);
    }
    std::error_code ec;
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"mask", out}}})}};
#endif
}

// Where bundles (a SAM 2.1 .zip) are unpacked: set from --cache; else the user's cache folder.
fs::path &samUnpackRoot() {
    static fs::path root;
    return root;
}

#ifdef FUGUE_HELPER_ONNX
// The SAM embeddings of the last pictures, kept between jobs (a click after a click on the same picture runs the decoder alone).
fugue_helper::SamEmbeddingCache &samEmbeddings() {
    static fugue_helper::SamEmbeddingCache cache;
    return cache;
}
#endif

// image.segment: SAM 2.1 through ONNX Runtime (spec 8.1), on the processor or CUDA. The pure parts are sam.h (prompts, choice among the
// masks, the mask) and sam_zip.h (the bundle), the runs sam_run.h. The encoder runs once per picture: its embeddings are kept for the
// last two (by the bundle's and the picture's identity), so a change of points is the decoder's work alone.
json runSegment(const json &request, Contexts &contexts, const Hooks &hooks) {
#ifndef FUGUE_HELPER_ONNX
    (void)request;
    (void)contexts;
    (void)hooks;
    fail("input_invalid", "this fugue-helper was built without ONNX Runtime: it cannot segment");
#else
    const OnnxRuntime &runtime = onnxRuntime();
    if (!runtime.ok)
        fail("input_invalid", "cannot segment: " + runtime.why);
    const json context = request.value("context", json::object());
    const json params = request.value("params", json::object());
    const std::string model = context.value("model_path", "");
    if (model.empty())
        fail("input_invalid", "\"model_path\" is required for segment");
    if (!fugue_helper::isValidUtf8(model))
        fail("input_invalid", "a model path is not valid UTF-8");
    const json deviceValue = params.value("device", json("auto"));
    const std::string device = deviceValue.is_string() ? deviceValue.get<std::string>() : std::string();
    if (device != "auto" && device != "cuda" && device != "cpu")
        fail("input_invalid", "device must be auto, cuda or cpu");
    for (const char *flag : {"invert", "soft"})
        if (!params.value(flag, json(false)).is_boolean())
            fail("input_invalid", std::string(flag) + " must be true or false");
    std::string texts[3];
    int index = 0;
    for (const char *name : {"positive", "negative", "box"}) {
        const json value = params.value(name, json(""));
        if (!value.is_string())
            fail("input_invalid", std::string(name) + " must be text");
        texts[index++] = value.get<std::string>();
    }

    const fs::path bundle = model;
    std::error_code ec;
    if (!fs::is_regular_file(bundle, ec))
        fail("model_missing", "no model file " + bundle.string());
    const std::string file = bundle.filename().string();
    const std::string input = required(request, "image");
    int width = 0, height = 0, channels = 0;
    // The size is read from the header and judged before the picture is decoded: a huge one must not take gigabytes first.
    if (!stbi_info(input.c_str(), &width, &height, &channels))
        fail("input_invalid", "cannot read the image " + input);
    if (const std::string why = fugue_helper::birefnetImageError(width, height); !why.empty())
        fail("input_invalid", why);
    fugue_helper::SamPrompts prompts;
    if (const std::string why = fugue_helper::samParsePrompts(texts[0], texts[1], texts[2], width, height, prompts); !why.empty())
        fail("input_invalid", why);

    // The bundle's two graphs, unpacked once; each is checked like any ONNX model before anything loads.
    fs::path root = samUnpackRoot();
    if (root.empty()) {
        const char *xdg = std::getenv("XDG_CACHE_HOME");
        const char *home = std::getenv("HOME");
        if (xdg && *xdg)
            root = fs::path(xdg) / "fugue-helper";
        else if (home && *home)
            root = fs::path(home) / ".cache" / "fugue-helper";
        else
            fail("input_invalid", "no cache folder to unpack " + file + " in (no --cache, XDG_CACHE_HOME or HOME)");
        root /= "unpacked";
    }
    fs::create_directories(root, ec);
    std::string why;
    const fugue_helper::SamUnpacked unpacked = fugue_helper::samUnpack(bundle, root, why);
    if (unpacked.encoder.empty())
        fail(unpacked.code, why);
    uintmax_t weights = 0;
    fugue_helper::OnnxGraph encoderGraph, decoderGraph;
    try {
        checkModelFile(unpacked.encoder, weights, encoderGraph, [](const fugue_helper::OnnxGraph &g) { return fugue_helper::samEncoderGraphError(g); });
        checkModelFile(unpacked.decoder, weights, decoderGraph,
                       [&](const fugue_helper::OnnxGraph &g) { return fugue_helper::samDecoderGraphError(g, encoderGraph); });
    } catch (const Failure &) {
        fugue_helper::samForget(unpacked.encoder); // a graph that fails its checks is not kept: the next job unpacks the bundle again
        throw;
    }
    if (hooks.cancelled && hooks.cancelled())
        fail("cancelled", "segment was cancelled");
    if (hooks.progress)
        hooks.progress(fugue_helper::kSamChecked);

    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") != providers.end();
    if (device == "cuda" && !hasCuda)
        fail("input_invalid", "ONNX Runtime " + runtime.version + " here has no CUDA provider; Device auto or cpu runs on the processor");
    const bool cuda = device != "cpu" && hasCuda;
    constexpr size_t kWorkBytes = size_t(2500) << 20; // what a 1024 x 1024 encoder run takes beside the weights (an estimate: not measured)
    if (cuda)
        contexts.makeRoom(static_cast<size_t>(weights) + kWorkBytes);

    // The embeddings: kept ones, or the encoder's run on this picture.
    std::string key;
    {
        std::ifstream in(input, std::ios::binary);
        if (!in)
            fail("input_invalid", "cannot read the image " + input);
        Sha256 hash;
        std::vector<unsigned char> chunk(1u << 20);
        while (in) {
            in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
            hash.update(chunk.data(), static_cast<size_t>(in.gcount()));
        }
        key = fs::path(unpacked.encoder).parent_path().filename().string() + "|" + hash.hex();
    }
    std::shared_ptr<const fugue_helper::SamEmbedding> embedding = samEmbeddings().find(key);
    if (!embedding) {
        unsigned char *pixels = stbi_load(input.c_str(), &width, &height, &channels, 4);
        if (!pixels)
            fail("input_invalid", "cannot read the image " + input);
        std::unique_ptr<unsigned char, void (*)(void *)> pixelsOwner(pixels, stbi_image_free);
        const auto [modelHeight, modelWidth] = fugue_helper::birefnetSize(encoderGraph);
        const std::vector<float> chw = fugue_helper::birefnetInput(pixels, width, height, modelHeight, modelWidth);
        pixelsOwner.reset();
        const auto encodeOnce = [&]() {
            const auto started = std::chrono::steady_clock::now();
            OnnxSession opened = openOnnxSession(unpacked.encoder, cuda, device == "cuda", "segment");
            if (hooks.progress)
                hooks.progress(fugue_helper::kSamLoaded);
            const auto loaded = std::chrono::steady_clock::now();
            Ort::RunOptions run;
            fugue_helper::SamEmbedding result;
            {
                const StopScope stop(hooks, run, "segment");
                try {
                    result = fugue_helper::runSamEncoder(*opened.session, encoderGraph, chw, modelHeight, modelWidth, run);
                } catch (const Ort::Exception &e) {
                    if (hooks.cancelled && hooks.cancelled())
                        fail("cancelled", "segment was cancelled");
                    failOnnx(e, "running " + file + " (encoder)");
                } catch (const fugue_helper::OnnxOutputError &e) {
                    fail("model_unsupported", file + ": " + e.what());
                }
            }
            std::fprintf(stderr, "fugue-helper: segment encoder on %s: session %.2f s, run %.2f s\n", opened.device.c_str(),
                         std::chrono::duration<double>(loaded - started).count(),
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - loaded).count());
            return result; // the session ends here: its device memory goes back
        };
        fugue_helper::SamEmbedding fresh;
        try {
            fresh = encodeOnce();
        } catch (const Failure &failure) {
            // The engine's loaded models may hold the memory it needs: free them, and try once more.
            if (failure.code != "out_of_memory" || !cuda || !contexts.dropOthers(nullptr))
                throw;
            fresh = encodeOnce();
        }
        samEmbeddings().put(key, fresh);
        embedding = std::make_shared<const fugue_helper::SamEmbedding>(std::move(fresh));
    } else if (hooks.progress) {
        hooks.progress(fugue_helper::kSamLoaded);
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kSamEncoded);

    // The decoder: one small session for the job, run once per object (twice for a box that needs its centre as a point).
    OnnxSession opened = openOnnxSession(unpacked.decoder, cuda, device == "cuda", "segment");
    Ort::RunOptions run;
    fugue_helper::SamPlane union_;
    {
        const StopScope stop(hooks, run, "segment");
        const auto decode = [&](const fugue_helper::SamObject &object) {
            std::vector<float> coords, labels;
            fugue_helper::samDecoderPrompts(object, width, height, coords, labels);
            try {
                return fugue_helper::runSamDecoder(*opened.session, decoderGraph, *embedding, std::move(coords), std::move(labels), run);
            } catch (const Ort::Exception &e) {
                if (hooks.cancelled && hooks.cancelled())
                    fail("cancelled", "segment was cancelled");
                failOnnx(e, "running " + file + " (decoder)");
            } catch (const fugue_helper::OnnxOutputError &e) {
                fail("model_unsupported", file + ": " + e.what());
            }
        };
        for (const fugue_helper::SamObject &object : fugue_helper::samObjects(prompts)) {
            fugue_helper::samUnion(union_, fugue_helper::samLook(decode, object, width, height));
            if (hooks.cancelled && hooks.cancelled())
                fail("cancelled", "segment was cancelled");
        }
    }
    if (hooks.progress)
        hooks.progress(fugue_helper::kSamDecoded);
    const std::vector<uint8_t> mask = fugue_helper::samMask(union_, width, height, params.value("invert", false), params.value("soft", false));
    const std::string out = required(request, "output");
    const std::string part = out + ".part"; // written beside, then renamed: whole or not there
    if (!stbi_write_png(part.c_str(), width, height, 1, mask.data(), width)) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + part);
    }
    fs::rename(part, out, ec);
    if (ec) {
        removeQuietly(part);
        fail("helper_failed", "cannot write " + out + ": " + ec.message());
    }
    if (hooks.progress)
        hooks.progress(1.0);
    return {{"outputs", json::array({json{{"mask", out}}})}};
#endif
}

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

json runObject3d(const json &request, Contexts &contexts, const Hooks &hooks) {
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
        if (failure.code != "out_of_memory" || !contexts.dropOthers(nullptr))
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

#ifdef FUGUE_HELPER_ONNX
// Whether the NVIDIA driver loads and shows a device (CUDA_VISIBLE_DEVICES is the driver's own business). Cheap: no context
// is made and nothing of CUDA's toolkit or cuDNN is loaded.
bool cudaDeviceExists() {
    void *driver = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!driver)
        return false;
    const auto init = reinterpret_cast<int (*)(unsigned int)>(dlsym(driver, "cuInit"));
    const auto count = reinterpret_cast<int (*)(int *)>(dlsym(driver, "cuDeviceGetCount"));
    int devices = 0;
    return init && count && init(0) == 0 && count(&devices) == 0 && devices > 0; // 0: CUDA_SUCCESS; the driver stays loaded
}
#endif

// Whether this helper offers image.object3d: image.reconstruct's ONNX Runtime, built with its CUDA provider, and a CUDA
// device (looked once). The model is far too slow on a processor. The provider library and cuDNN are loaded by the first
// job, not here: one that does not load fails that job and says so.
bool object3dAvailable() {
#ifdef FUGUE_HELPER_ONNX
    if (!onnxRuntime().ok)
        return false;
    const std::vector<std::string> providers = Ort::GetAvailableProviders();
    if (std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") == providers.end())
        return false;
    static const bool device = [] {
        const bool found = cudaDeviceExists();
        if (!found)
            std::fprintf(stderr, "fugue-helper: no image.object3d: the NVIDIA driver does not load or shows no device\n");
        return found;
    }();
    return device;
#else
    return false;
#endif
}

// Whether this helper offers image.reconstruct: built with ONNX Runtime's headers, and the library opens here.
bool reconstructAvailable() {
#ifdef FUGUE_HELPER_ONNX
    return onnxRuntime().ok;
#else
    return false;
#endif
}

// The ONNX Runtime version this helper runs reconstruct with, or null (describe's build).
json onnxRuntimeVersion() {
#ifdef FUGUE_HELPER_ONNX
    if (onnxRuntime().ok)
        return onnxRuntime().version;
#endif
    return nullptr;
}

json run(const json &request, Contexts &contexts, const Hooks &hooks = {}) {
    g_engineReason.reset(); // every operation starts without the last one's engine error
    const std::string op = request.value("op", "");
    const auto &running = hooks.running;
    if (op == "upscale")
        return runUpscale(request, contexts, hooks);
    if (op == "restore")
        return runRestore(request, contexts, hooks);
    if (op == "reconstruct")
        return runReconstruct(request, contexts, hooks);
    if (op == "removebg")
        return runRemoveBackground(request, contexts, hooks);
    if (op == "segment")
        return runSegment(request, contexts, hooks);
    if (op == "object3d")
        return runObject3d(request, contexts, hooks);
    if (op != "encode" && op != "sample" && op != "decode" && op != "vae_encode" && op != "generate")
        fail("input_invalid", "unknown op \"" + op + "\"; use encode, sample, decode, vae_encode, generate, upscale, restore, reconstruct, removebg, segment or object3d");

    // A mask is read and checked first, so a wrong one is refused before any model loads.
    const json params = request.value("params", json::object());
    Tensor mask;
    if (request.contains("mask")) {
        if (op != "sample" && op != "generate")
            fail("input_invalid", "a mask is for sample or generate");
        mask = loadMask(required(request, "mask"), params.value("width", 512), params.value("height", 512));
    }

    // The context first: whether it makes video (Wan, ...) says which options and which call.
    sd_ctx_t *ctx = contexts.get(request.value("context", json::object()));
    const bool video = sd_ctx_supports_video_generation(ctx);
    if (op == "vae_encode" && video != request.contains("video"))
        fail("input_invalid", video ? "a video model's VAE encode takes a clip: \"video\" (an image model's takes \"image\")"
                                    : "an image model's VAE encode takes \"image\"; \"video\" is for a video model");
    if (request.contains("init_video") && (!video || op != "generate"))
        fail("input_invalid", "\"init_video\" is the clip a video model's generate redraws");
    Opt options(video ? sd_vid_gen_opt_create() : sd_img_gen_opt_create());
    if (!options)
        fail("out_of_memory", "cannot create the options");
    for (const auto &[key, value] : params.items())
        setOption(options.get(), key, value);
    // Strength below 1 is a noise level for a model on a shifted flow schedule (strength_args.h, #244).
    // A video model's strength is read by its own pipeline.
    if (!video && params.contains("strength") && params["strength"].is_number()) {
        const std::string args = params.value("sample.args", std::string());
        const std::string sent = fugue_helper::strengthSampleArgs(args, sd_get_model_version_name(ctx), params["strength"].get<double>());
        if (sent != args)
            check(sd_opt_set_string(options.get(), "sample.args", sent.c_str()), "sample.args");
    }
    // Video to video: the clip's own size, rate and length are the request's.
    const std::string clipFile = op == "vae_encode" && video ? required(request, "video") : request.value("init_video", "");
    if (!clipFile.empty()) {
        const Y4m clip = readY4mHeader(clipFile);
        check(sd_opt_set_int(options.get(), "width", clip.width), "width");
        check(sd_opt_set_int(options.get(), "height", clip.height), "height");
        check(sd_opt_set_int(options.get(), "video_frames", clip.frames), "video_frames");
        check(sd_opt_set_int(options.get(), "fps", clip.fps), "fps");
    }

    // A mask: the start picture, or the start latent, by the model (see the header).
    const bool inpaint = mask && isInpaintVersion(sd_get_model_version_name(ctx));
    if (mask) {
        if (video)
            fail("input_invalid", "a mask is for an image model; a video has none");
        if (op == "generate" ? !params.contains("init_image") : !request.contains(inpaint ? "image" : "init_latent"))
            fail("input_invalid", inpaint ? sd_get_model_version_name(ctx) + std::string(" needs the picture to redraw (image, init_image) with its mask")
                                          : "a mask needs the picture or its latent to redraw");
        check(sd_opt_set_tensor(options.get(), "mask_image", mask.get()), "mask_image");
    }

    // A start picture (image-to-video: Wan 2.2 I2V's first frame, which the encode turns into its
    // conditioning, and Wan 2.2 TI2V's, which the sample reads): "image" of encode and sample.
    if ((op == "encode" || op == "sample") && request.contains("image") && !mask) {
        if (!video)
            fail("input_invalid", "a start image is for a video model; an image model starts from a latent (vae_encode, then sample)");
        check(sd_opt_set_tensor(options.get(), "init_image", loadImage(required(request, "image")).get()), "init_image");
    }

    json outputs = json::array();
    auto setPath = [&](const char *key, const std::string &path) {
        check(sd_opt_set_string(options.get(), key, path.c_str()), key);
    };
    std::string imageOut, videoOut;
    if (op == "encode") {
        const std::string cond = required(request, "conditioning");
        setPath("fugue.cond_out", cond);
        setPath("fugue.stop_after", "cond");
        outputs.push_back({{"conditioning", cond}});
    } else if (op == "sample") {
        const std::string latent = required(request, "latent");
        setPath("fugue.cond_in", required(request, "conditioning"));
        if (request.contains("init_latent")) {
            // An inpaint model starts from the picture (its masked picture is built from it).
            if (!inpaint)
                setPath("fugue.init_latent_in", required(request, "init_latent"));
        }
        if (inpaint)
            check(sd_opt_set_tensor(options.get(), "init_image", loadImage(required(request, "image")).get()), "init_image");
        setPath("fugue.latent_out", latent);
        setPath("fugue.stop_after", "sample");
        outputs.push_back({{"latent", latent}});
    } else if (op == "decode") {
        setPath("fugue.latent_in", required(request, "latent"));
        (video ? videoOut : imageOut) = required(request, video ? "video" : "image");
    } else if (op == "vae_encode") {
        const std::string latent = required(request, "latent");
        if (video)
            setPath("fugue.init_video", clipFile);
        else
            check(sd_opt_set_tensor(options.get(), "init_image", loadImage(required(request, "image")).get()), "init_image");
        setPath("fugue.init_latent_out", latent);
        setPath("fugue.stop_after", "init");
        outputs.push_back({{"latent", latent}});
    } else {
        if (!clipFile.empty())
            setPath("fugue.init_video", clipFile);
        (video ? videoOut : imageOut) = required(request, video ? "video" : "image");
    }

    sd_result_t *result = nullptr;
    PreviewScope previews(request, hooks, video, sd_get_model_version_name(ctx));
    // sd_generate_image clears a cancel asked before it starts, so that one is heard here.
    if (running && !running(ctx))
        fail("cancelled", op + " was cancelled");
    const auto generate = [&] {
        return video ? sd_generate_video(ctx, options.get(), &result) : sd_generate_image(ctx, options.get(), &result);
    };
    sd_status_t status = generate();
    if (status == SD_STATUS_OUT_OF_MEMORY && contexts.dropOthers(ctx))
        status = generate();
    if (running)
        running(nullptr);
    if (status == SD_STATUS_CANCELLED)
        fail("cancelled", op + " was cancelled");
    check(status, op);
    std::unique_ptr<sd_result_t, void (*)(sd_result_t *)> resultOwner(result, sd_result_free);
    if (!videoOut.empty()) {
        const sd_video_t *clip = sd_result_get_video(result);
        if (!clip)
            fail("helper_failed", "no video was made: " + lastError());
        saveVideo(*clip, videoOut);
        outputs.push_back({{"video", videoOut}});
    }
    if (!imageOut.empty()) {
        const size_t count = sd_result_get_image_count(result);
        if (count == 0)
            fail("helper_failed", "no image was made");
        for (size_t i = 0; i < count; ++i) {
            std::filesystem::path path = imageOut;
            if (count > 1) // out.png -> out-0.png, out-1.png, ...
                path.replace_filename(path.stem().string() + "-" + std::to_string(i) + path.extension().string());
            saveImage(sd_result_get_image(result, i), path.string());
            outputs.push_back({{"image", path.string()}});
        }
    }
    return {{"outputs", outputs}};
}

json errorJson(const std::string &code, const std::string &message) {
    return {{"code", code}, {"message", message}};
}

// Runs one operation: the reply, {"outputs": [...]} or {"error": ...}.
json attempt(const std::function<json()> &call) {
    try {
        return call();
    } catch (const Failure &f) {
        return {{"error", errorJson(f.code, f.message)}};
    } catch (const std::bad_alloc &) {
        return {{"error", errorJson("out_of_memory", "out of memory")}};
    } catch (const std::exception &e) {
        return {{"error", errorJson("input_invalid", e.what())}};
    }
}
namespace fs = std::filesystem;


// Held while a job runs and while the worker asks the engine about a header: the engine is not called from two threads at once.
std::mutex g_engineMutex;

// The hash of a file; empty if `cancelled` says stop or the file cannot be read.
std::string sha256OfFile(const fs::path &path, const std::function<bool()> &cancelled) {
    // Opened without blocking and checked to be a regular file first: a fifo or a device under a root is never read.
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return {};
    struct stat st {};
    const bool regular = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    ::close(fd);
    if (!regular)
        return {};
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    std::vector<unsigned char> chunk(8u * 1024 * 1024);
    Sha256 hash;
    while (in) {
        in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        hash.update(chunk.data(), static_cast<size_t>(in.gcount()));
        if (cancelled && cancelled())
            return {};
    }
    return in.eof() ? hash.hex() : std::string();
}

// A handle's "sha256" ("sha256:<hex>" or bare hex) as lower-case hex; empty if the handle has none.
std::string wantedSha256(const std::string &key, const json &handle) {
    if (!handle.contains("sha256") || handle["sha256"].is_null())
        return {};
    std::string text = handle["sha256"].is_string() ? handle["sha256"].get<std::string>() : std::string();
    if (text.compare(0, 7, "sha256:") == 0)
        text.erase(0, 7);
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (text.size() != 64 || text.find_first_not_of("0123456789abcdef") != std::string::npos)
        fail("input_invalid", key + ": the model's \"sha256\" is not 64 hex digits");
    return text;
}

// --serve-http: the model files of the host, found by handle under the --models roots (8.9).
class Models {
public:
    // `hashFile`: where the hashes of the model files are kept between runs (empty: not kept).
    explicit Models(const std::vector<fs::path> &roots, fs::path hashFile = {}) : m_hashFile(std::move(hashFile)) {
        for (const fs::path &root : roots) {
            m_roots.push_back(fs::absolute(root).lexically_normal());
            std::error_code ec;
            m_canonRoots.push_back(fs::weakly_canonical(m_roots.back(), ec));
        }
        scan();
        loadHashes();
    }

    const std::vector<fs::path> &roots() const { return m_roots; }

    // Called with the path a handle resolved to (the fetch cache marks it used, for its eviction order).
    void onResolved(std::function<void(const std::string &)> hook) { m_resolvedHook = std::move(hook); }

    // Whether a file of this content is under a root at this name, by the hashes remembered (none is computed here). A file of that content at
    // another name is not the file that was asked for.
    bool hasFileAt(const std::string &name, const std::string &sha) {
        std::lock_guard<std::mutex> lock(m_hashMutex);
        for (const fs::path &root : m_roots) {
            const std::string path = (root / name).string();
            const auto known = m_hashes.find(path);
            if (known == m_hashes.end() || known->second.hex != sha)
                continue;
            std::error_code ec;
            if (fs::is_regular_file(path, ec) && fs::file_size(path, ec) == known->second.size &&
                static_cast<int64_t>(fs::last_write_time(path, ec).time_since_epoch().count()) == known->second.mtime)
                return true;
        }
        return false;
    }

    // A file the helper put in place and verified: its hash is known, and the next listing sees it.
    void remember(const std::string &path, const std::string &sha) {
        std::error_code ec;
        const uintmax_t size = fs::file_size(path, ec);
        const int64_t mtime = static_cast<int64_t>(fs::last_write_time(path, ec).time_since_epoch().count());
        {
            std::lock_guard<std::mutex> lock(m_hashMutex);
            m_hashes[path] = {size, mtime, sha};
            saveHashes();
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_scannedAt = {};
    }

    // A path given as a string is used only inside a root: no other host file is read. Symlinks are
    // resolved first (a link under a root that points out of it is outside); a path that does not exist
    // yet is checked through its closest existing parent.
    bool inside(const fs::path &path) const {
        if (path.empty() || !path.is_absolute())
            return false;
        std::error_code ec;
        const fs::path canonical = fs::weakly_canonical(path, ec);
        if (ec || canonical.empty())
            return false;
        for (const fs::path &root : m_canonRoots) {
            const fs::path rel = canonical.lexically_relative(root);
            if (!rel.empty() && *rel.begin() != ".." && rel != ".")
                return true;
        }
        return false;
    }

    // The file a handle names, or a model_missing failure. `key` ("vae_path", "loras") picks the
    // type folders tried next to the plain name. With a "sha256" only a file of that content is
    // accepted (8.9): it hashes the candidates, which takes a while the first time; `cancelled`,
    // when given, is polled while it reads.
    struct Wanted {
        std::string name;
        std::optional<uintmax_t> size;
        std::string sha; // lower-case hex, or empty
    };

    // The handle's fields, or input_invalid.
    static Wanted parse(const std::string &key, const json &handle) {
        if (!handle.contains("name") || !handle["name"].is_string())
            fail("input_invalid", key + ": a model handle needs a \"name\"");
        Wanted w;
        w.name = handle["name"].get<std::string>();
        const fs::path path(w.name);
        if (w.name.empty() || path.is_absolute() || w.name.front() == '/' || w.name.find('\\') != std::string::npos)
            fail("input_invalid", key + ": the model name \"" + w.name + "\" is not a relative path");
        for (const fs::path &part : path)
            if (part == "..")
                fail("input_invalid", key + ": the model name \"" + w.name + "\" has \"..\"");
        if (handle.contains("size") && handle["size"].is_number_unsigned())
            w.size = handle["size"].get<uintmax_t>();
        w.sha = wantedSha256(key, handle);
        return w;
    }

    std::string resolve(const std::string &key, const json &handle, const std::function<bool()> &cancelled = {}) {
        const std::string path = resolveFile(key, handle, cancelled);
        if (m_resolvedHook)
            m_resolvedHook(path);
        return withWeights(path);
    }

    // Where graphs with weights elsewhere are staged (a folder under the fetch cache); empty: not staged, the job fails on the missing weights.
    void setStageRoot(fs::path root) { m_stageRoot = std::move(root); }

    // An ONNX graph is read with its weights from its own folder. When a weights file it names is not beside it (the graph is in one root,
    // the weights fetched into the cache, or the reverse), the folder of a staged copy with both beside each other; else `path` itself, which
    // the job then refuses by name if the weights are nowhere. The weights are found by the file name the graph gives, in the roots' order.
    std::string withWeights(const std::string &path) {
        if (m_stageRoot.empty() || !fugue_helper::isOnnxGraphName(path))
            return path;
        std::error_code ec;
        fugue_helper::OnnxGraph graph;
        {
            std::ifstream in(path, std::ios::binary);
            graph = fugue_helper::readOnnxGraph(in, fs::file_size(path, ec));
        }
        if (fugue_helper::weightsMissingBeside(path, graph).empty())
            return path;
        std::vector<std::pair<std::string, fs::path>> weights;
        // Found in the files scanned; once more after a fresh scan (weights fetched just before the job), as resolveFile's second pass does.
        for (int pass = 0; pass < 2; ++pass) {
            weights.clear();
            bool all = true;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (pass == 1)
                    scan();
                for (const std::string &location : graph.externalFiles) {
                    if (!fugue_helper::safeExternalLocation(location))
                        return path; // refused by the job
                    const fs::path beside = fs::path(path).parent_path() / location;
                    if (fs::is_regular_file(beside, ec)) {
                        weights.emplace_back(location, beside);
                        continue;
                    }
                    const std::string base = fs::path(location).filename().string();
                    const auto found = std::find_if(m_files.begin(), m_files.end(), [&](const Entry &e) { return e.path.filename() == base && inside(e.path); });
                    if (found == m_files.end()) {
                        all = false;
                        break;
                    }
                    weights.emplace_back(location, found->path);
                }
            }
            if (all)
                break;
            if (pass == 1)
                return path;
        }
        std::string why;
        std::string staged;
        {
            std::lock_guard<std::mutex> lock(m_stageMutex); // request threads and the job worker: one staging at a time
            staged = fugue_helper::stageOnnx(m_stageRoot, path, weights, why);
        }
        if (staged.empty())
            fail("helper_failed", why);
        return staged;
    }

    std::string resolveFile(const std::string &key, const json &handle, const std::function<bool()> &cancelled) {
        const Wanted want = parse(key, handle);
        const std::string &name = want.name;
        const std::optional<uintmax_t> &size = want.size;
        const std::string &sha = want.sha;
        const fs::path wanted(name);

        std::vector<std::string> tried; // the candidates whose content was seen, in order
        std::vector<std::string> candidates;
        for (int pass = 0; pass < 2; ++pass) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (pass == 1)
                    scan(); // a file added since the start
                // With no sha256, a listed file's exact relative name is that file (model_pick.h): the one Fugue matched and asked to hash.
                if (sha.empty())
                    if (const Entry *listed = fugue_helper::exactListed(m_files, wanted.generic_string(), size, [this](const Entry &e) {
                            std::error_code ec;
                            return inside(e.path) && fs::is_regular_file(e.path, ec);
                        }))
                        return listed->path.string();
                candidates = look(wanted, key, size);
            }
            for (const std::string &path : candidates) {
                if (std::find(tried.begin(), tried.end(), path) != tried.end())
                    continue;
                if (sha.empty())
                    return path;
                tried.push_back(path);
                if (hashOf(path, cancelled) == sha)
                    return path;
            }
        }
        std::string searched;
        for (const fs::path &root : m_roots)
            searched += (searched.empty() ? "" : ", ") + root.string();
        if (tried.empty())
            fail("model_missing", "the model file \"" + name + "\"" + (size ? " of " + std::to_string(*size) + " bytes" : "") +
                                      " is not under " + searched);
        std::string others;
        for (const std::string &path : tried) {
            std::error_code ec;
            others += (others.empty() ? "" : ", ") + path + " (" + std::to_string(fs::file_size(path, ec)) + " bytes)";
        }
        fail("model_missing", "no file named \"" + name + "\" has the content asked for (sha256 " + sha + "): the sha256 differs for " + others);
    }

    // The model files under the roots, for a keyed client (the `models` operation, spec 8.7): read-only. Each file is
    // {name, size, sha256 (null until hashed), folder, family, root (the root it is under: Fugue opens its folder over sftp)}. Only a regular file with a model extension (the list of
    // ModelLibrary::defaultModelExtensions, ONNX's files and the tokenizers' json) that is `inside()` the roots is listed, at most `kMostListed`; of two roots holding
    // the same relative name the first wins, as a handle resolves. A sha256 comes from the remembered hashes only: with `hash`
    // the helper queues files for the worker thread (the ones in `names`, else the first without a hash; at most
    // `kHashPerRequest`), and `busy` says the queue was full. The families are read by the same worker, never on a request's thread.
    static constexpr size_t kMostListed = 4000;
    static constexpr size_t kHashPerRequest = 8;
    static constexpr size_t kQueueMost = 16;
    static constexpr size_t kHeaderQueueMost = 64;
    static constexpr int kScanSeconds = 30;

    ~Models() {
        {
            std::lock_guard<std::mutex> lock(m_workMutex);
            m_stop = true;
        }
        m_workWake.notify_all();
        if (m_worker.joinable())
            m_worker.join();
    }

    json list(bool hash, const std::vector<std::string> &only, bool rescan = false) {
        std::vector<Entry> files;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (rescan || std::chrono::steady_clock::now() - m_scannedAt > std::chrono::seconds(kScanSeconds))
                scan(); // a file added since the walk of the last 30 seconds
            files = m_files;
        }
        json models = json::array();
        std::vector<std::string> unhashed; // names, in the order they would be hashed
        std::map<std::string, std::string> pathOfName;
        std::set<std::string> seen;
        bool truncated = false;
        for (const Entry &e : files) {
            if (!hasModelExtension(e.rel) || !seen.insert(e.rel).second || !inside(e.path))
                continue;
            if (models.size() >= kMostListed) {
                truncated = true;
                break;
            }
            const std::string path = e.path.string();
            pathOfName[e.rel] = path;
            const std::string sha = knownHash(path);
            if (sha.empty())
                unhashed.push_back(e.rel);
            const std::string folder = e.rel.find('/') == std::string::npos ? std::string() : e.rel.substr(0, e.rel.find('/'));
            json entry{{"name", e.rel}, {"size", e.size}, {"sha256", sha.empty() ? json() : json(sha)}, {"folder", folder}, {"family", nullptr},
                       {"root", e.root}};
            if (folder == "diffusion_models" || folder == "unet" || folder == "checkpoints") {
                bool known = false;
                const json family = knownFamily(path, e.size, known);
                entry["family"] = family;
                if (!known)
                    enqueue({Job::Family, path, e.size});
            }
            models.push_back(std::move(entry));
        }
        size_t started = 0;
        bool busy = false;
        if (hash) {
            std::vector<std::string> order;
            if (!only.empty()) { // named files only
                for (const std::string &name : only)
                    if (std::find(unhashed.begin(), unhashed.end(), name) != unhashed.end())
                        order.push_back(name);
            } else {
                order = unhashed;
            }
            for (const std::string &name : order) {
                if (started >= kHashPerRequest)
                    break;
                if (enqueue({Job::Hash, pathOfName[name], 0}))
                    ++started;
                else {
                    busy = true;
                    break;
                }
            }
        }
        return {{"models", std::move(models)}, {"truncated", truncated}, {"unhashed", unhashed.size()}, {"hashing", pending()},
                {"hash_started", started}, {"busy", busy}};
    }

private:
    struct Entry {
        std::string rel; // relative to its root, with '/'
        fs::path path;
        uintmax_t size;
        std::string root; // the root it is under, as --models (or --cache) names it
    };

    static bool hasModelExtension(const std::string &rel) {
        static const char *const known[] = {".safetensors", ".gguf", ".ckpt", ".pt", ".pt2", ".pth", ".bin", ".sft", ".pkl"}; // ModelLibrary::defaultModelExtensions
        // ONNX models and their external weights, which Fugue's types for them declare (pack.json); any letter case, as fetchableName reads them.
        if (fugue_helper::isOnnxFileName(rel))
            return true;
        const std::string ext = fs::path(rel).extension().string();
        if (ext == ".json" && rel.compare(0, 11, "tokenizers/") == 0)
            return true; // a tokenizer's file (MOSS Image) is a model of its own type
        if (fugue_helper::lowerAscii(ext) == ".zip" && rel.compare(0, 5, "sam2/") == 0)
            return true; // a SAM 2.1 bundle (encoder and decoder graphs in a zip; image.segment unpacks it)
        std::string lower;
        for (const char c : ext)
            lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return std::find_if(std::begin(known), std::end(known), [&lower](const char *each) { return lower == each; }) != std::end(known);
    }

    // The engine's name for a model file kept for its size; `known` says whether it was asked already.
    json knownFamily(const std::string &path, uintmax_t size, bool &known) {
        std::lock_guard<std::mutex> lock(m_familyMutex);
        const auto found = m_families.find(path);
        known = found != m_families.end() && found->second.size == size;
        return known && !found->second.name.empty() ? json(found->second.name) : json();
    }

    // One worker thread, owned by this object and joined in its destructor, takes the hashing and the header reads one at a time from a
    // bounded queue (no thread per request); the engine is asked only while no job runs (g_engineMutex).
    struct Job {
        enum Kind { Hash, Family } kind;
        std::string path;
        uintmax_t size;
    };

    bool enqueue(Job job) {
        std::lock_guard<std::mutex> lock(m_workMutex);
        std::deque<Job> &queue = job.kind == Job::Hash ? m_work : m_headerWork;
        for (const Job &queued : queue)
            if (queued.path == job.path)
                return true; // already waiting: not twice
        if (m_running == job.path && m_runningKind == job.kind)
            return true;
        if (queue.size() >= (job.kind == Job::Hash ? kQueueMost : kHeaderQueueMost))
            return false; // the hash queue full is `busy`; a header read dropped is asked again by the next listing
        queue.push_back(std::move(job));
        if (!m_worker.joinable())
            m_worker = std::thread([this] { run(); });
        m_workWake.notify_one();
        return true;
    }

    size_t pending() {
        std::lock_guard<std::mutex> lock(m_workMutex);
        size_t hashing = 0;
        for (const Job &queued : m_work)
            hashing += queued.kind == Job::Hash ? 1 : 0;
        return hashing + (m_running.empty() || m_runningKind != Job::Hash ? 0 : 1);
    }

    void run() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(m_workMutex);
                m_workWake.wait(lock, [this] { return m_stop || !m_work.empty() || !m_headerWork.empty(); });
                if (m_stop)
                    return;
                std::deque<Job> &queue = m_work.empty() ? m_headerWork : m_work; // hashes first
                job = queue.front();
                queue.pop_front();
                m_running = job.path;
                m_runningKind = job.kind;
            }
            try {
                if (job.kind == Job::Hash) {
                    hashOf(job.path, [this] { return m_stop.load(); });
                } else if (std::unique_lock<std::mutex> engine(g_engineMutex, std::try_to_lock); engine.owns_lock()) {
                    char *text = sd_fugue_inspect_model(job.path.c_str());
                    const json answer = text ? json::parse(text, nullptr, false) : json();
                    sd_fugue_string_free(text);
                    std::string name;
                    if (answer.is_object() && answer.value("recognised", false) && answer.contains("version") && answer["version"].is_string())
                        name = answer["version"].get<std::string>();
                    std::lock_guard<std::mutex> lock(m_familyMutex);
                    m_families[job.path] = {job.size, name};
                } // a job is running: asked again by the next listing
            } catch (...) {
            }
            std::lock_guard<std::mutex> lock(m_workMutex);
            m_running.clear();
        }
    }

    // The remembered hash of a file whose size and time are still the ones it was made for; empty if none.
    std::string knownHash(const std::string &path) {
        std::error_code ec;
        const uintmax_t size = fs::file_size(path, ec);
        const int64_t mtime = static_cast<int64_t>(fs::last_write_time(path, ec).time_since_epoch().count());
        std::lock_guard<std::mutex> lock(m_hashMutex);
        const auto known = m_hashes.find(path);
        return known != m_hashes.end() && known->second.size == size && known->second.mtime == mtime ? known->second.hex : std::string();
    }

    static std::vector<std::string> folders(const std::string &key) {
        static const std::map<std::string, std::vector<std::string>> byKey{
            {"diffusion_model_path", {"diffusion_models", "unet", "checkpoints"}},
            {"model_path", {"checkpoints", "diffusion_models", "vggt", "birefnet", "sam2"}},
            {"vae_path", {"triposplat-parts", "vae"}},
            {"taesd_path", {"vae_approx", "vae"}},
            {"llm_path", {"text_encoders", "clip"}},
            {"clip_l_path", {"text_encoders", "clip"}},
            {"clip_g_path", {"text_encoders", "clip"}},
            {"clip_vision_path", {"clip_vision"}},
            {"tokenizer", {"tokenizers"}},
            {"t5xxl_path", {"text_encoders", "clip"}},
            {"controlnet_path", {"controlnet"}},
            {"dinov3_path", {"triposplat-parts", "clip_vision"}},
            {"flow_path", {"triposplat", "diffusion_models"}},
            {"octree_path", {"triposplat-parts", "vae"}},
            {"gs_path", {"triposplat-parts", "vae"}},
            {"loras", {"loras"}},
        };
        const auto it = byKey.find(key);
        return it == byKey.end() ? std::vector<std::string>{} : it->second;
    }

    static bool fits(const fs::path &file, std::optional<uintmax_t> size) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec))
            return false;
        return !size || fs::file_size(file, ec) == *size;
    }

    // Every file the handle's name can mean, best match first, without repeats.
    std::vector<std::string> look(const fs::path &name, const std::string &key, std::optional<uintmax_t> size) const {
        std::vector<std::string> found;
        auto add = [this, &found](const fs::path &path) {
            const std::string text = path.string();
            if (!inside(path)) // a link under a root that leads out of it is no model of this host's
                return;
            if (std::find(found.begin(), found.end(), text) == found.end())
                found.push_back(text);
        };
        std::vector<fs::path> prefixes{fs::path()};
        for (const std::string &folder : folders(key))
            prefixes.push_back(folder);
        for (const fs::path &root : m_roots)
            for (const fs::path &prefix : prefixes) {
                const fs::path candidate = root / prefix / name;
                if (fits(candidate, size))
                    add(candidate);
            }
        const std::string tail = name.generic_string();
        for (const Entry &e : m_files) {
            const bool ends = e.rel == tail || (e.rel.size() > tail.size() && e.rel.compare(e.rel.size() - tail.size(), tail.size(), tail) == 0 &&
                                                e.rel[e.rel.size() - tail.size() - 1] == '/');
            if (ends && (!size || e.size == *size))
                add(e.path);
        }
        const std::string base = name.filename().string();
        for (const Entry &e : m_files)
            if (fs::path(e.rel).filename() == base && (!size || e.size == *size))
                add(e.path);
        return found;
    }

    struct Hash {
        uintmax_t size = 0;
        int64_t mtime = 0;
        std::string hex;
    };

    // The SHA-256 of a file, computed once per (path, size, mtime) and kept; empty if cancelled.
    std::string hashOf(const std::string &path, const std::function<bool()> &cancelled) {
        std::error_code ec;
        const uintmax_t size = fs::file_size(path, ec);
        const int64_t mtime = static_cast<int64_t>(fs::last_write_time(path, ec).time_since_epoch().count());
        {
            std::lock_guard<std::mutex> lock(m_hashMutex);
            const auto known = m_hashes.find(path);
            if (known != m_hashes.end() && known->second.size == size && known->second.mtime == mtime)
                return known->second.hex;
        }
        std::fprintf(stderr, "fugue-helper: hashing %s (%ju bytes)\n", path.c_str(), static_cast<uintmax_t>(size));
        const std::string hex = sha256OfFile(path, cancelled);
        if (hex.empty()) {
            if (cancelled && cancelled())
                fail("cancelled", "cancelled while hashing " + path);
            return {};
        }
        std::lock_guard<std::mutex> lock(m_hashMutex);
        m_hashes[path] = {size, mtime, hex};
        saveHashes();
        return hex;
    }

    void loadHashes() {
        if (m_hashFile.empty())
            return;
        std::ifstream in(m_hashFile);
        const json doc = json::parse(in, nullptr, false);
        if (doc.is_discarded() || !doc.is_object())
            return;
        for (const auto &[path, entry] : doc.items())
            if (entry.is_object() && entry.contains("size") && entry.contains("mtime") && entry.contains("sha256") && entry["sha256"].is_string() &&
                entry["size"].is_number_unsigned() && entry["mtime"].is_number_integer())
                m_hashes[path] = {entry["size"].get<uintmax_t>(), entry["mtime"].get<int64_t>(), entry["sha256"].get<std::string>()};
    }

    // Under m_hashMutex. Written next to the file and renamed over it, so a crash leaves the old one.
    void saveHashes() const {
        if (m_hashFile.empty())
            return;
        json doc = json::object();
        for (const auto &[path, h] : m_hashes)
            doc[path] = {{"size", h.size}, {"mtime", h.mtime}, {"sha256", h.hex}};
        std::error_code ec;
        fs::create_directories(m_hashFile.parent_path(), ec);
        const fs::path temp = m_hashFile.string() + ".tmp";
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << doc.dump(1) << "\n";
            if (!out.flush())
                return;
        }
        fs::rename(temp, m_hashFile, ec);
        if (ec)
            fs::remove(temp, ec);
    }

    // Recursive, symlinks followed (to a depth, against loops), dot-names skipped.
    void walk(const fs::path &root, const fs::path &dir, const std::string &rel, int depth) {
        if (depth > 12)
            return;
        std::error_code ec;
        std::vector<fs::path> entries;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
            entries.push_back(it->path());
        std::sort(entries.begin(), entries.end());
        for (const fs::path &path : entries) {
            const std::string name = path.filename().string();
            if (name.empty() || name[0] == '.')
                continue;
            const std::string childRel = rel.empty() ? name : rel + "/" + name;
            if (fs::is_directory(path, ec)) {
                if (inside(path)) // a linked folder that leaves the roots is not entered
                    walk(root, path, childRel, depth + 1);
            } else if (fs::is_regular_file(path, ec) && inside(path))
                m_files.push_back({childRel, path, fs::file_size(path, ec), root.string()});
        }
    }

    void scan() {
        m_scannedAt = std::chrono::steady_clock::now();
        m_files.clear();
        for (const fs::path &root : m_roots)
            walk(root, root, "", 0);
    }

    std::function<void(const std::string &)> m_resolvedHook;
    std::vector<fs::path> m_roots;
    std::vector<fs::path> m_canonRoots; // m_roots with symlinks resolved
    std::vector<Entry> m_files;
    std::mutex m_mutex;
    fs::path m_hashFile;
    fs::path m_stageRoot;
    std::mutex m_stageMutex;
    std::map<std::string, Hash> m_hashes;
    std::mutex m_hashMutex;
    struct Family {
        uintmax_t size = 0;
        std::string name;
    };
    std::map<std::string, Family> m_families;
    std::mutex m_familyMutex;
    std::deque<Job> m_work;       // hashing for the worker, at most kQueueMost
    std::deque<Job> m_headerWork; // header reads, after the hashes, at most kHeaderQueueMost
    std::string m_running;
    Job::Kind m_runningKind = Job::Hash;
    std::mutex m_workMutex;
    std::condition_variable m_workWake;
    std::atomic<bool> m_stop{false};
    std::thread m_worker; // last: started on the first job, joined in the destructor
    std::chrono::steady_clock::time_point m_scannedAt{};
};

// The bytes of a base64 string (RFC 4648, the URL-safe alphabet and white space tolerated).
std::string base64Decode(const std::string &text) {
    std::string out;
    unsigned buffer = 0;
    int bits = 0;
    for (const char c : text) {
        int v;
        if (c >= 'A' && c <= 'Z')
            v = c - 'A';
        else if (c >= 'a' && c <= 'z')
            v = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            v = c - '0' + 52;
        else if (c == '+' || c == '-')
            v = 62;
        else if (c == '/' || c == '_')
            v = 63;
        else if (c == '=' || c == '\n' || c == '\r' || c == ' ')
            continue;
        else
            fail("input_invalid", "an input's data is not base64");
        buffer = (buffer << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xff));
        }
    }
    return out;
}

// MemAvailable of /proc/meminfo, in bytes (the GB10 shares one memory, spec 8.10); the device's
// own free memory where there is no such file.
size_t availableMemory() {
    std::ifstream in("/proc/meminfo");
    std::string label;
    unsigned long long kb = 0;
    while (in >> label) {
        if (label == "MemAvailable:" && in >> kb)
            return static_cast<size_t>(kb) * 1024;
        in.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    return freeDeviceMemory();
}

// A model handle with a sha256, resolved in its job (hashing a big file takes a while): where its
// path goes in the job's request (a JSON pointer), and the handle.
struct PendingModel {
    std::string pointer;
    std::string key;
    json handle;
    // A text encoder part of a stage other than text.encode (stage_reads.h): resolved after the others, then stood in for when the stage
    // does not read it (which for an edit sample depends on the model) and this host lacks it.
    bool optional = false;
    std::string capability;
};

// --serve: the provider protocol of spec 8.8 over stdio.
class Server {
public:
    Server() = default;
    // Over HTTP: `models` names the model files, `base` holds the jobs' work dirs.
    Server(Models *models, fs::path base) : m_models(models), m_base(std::move(base)) {}

    // Over HTTP: the downloads by source (`fetch`, fetch.h); null: the helper fetches nothing.
    void setFetcher(fugue_helper::Fetcher *fetcher) { m_fetcher = fetcher; }
    // --idle-exit: told each keyed request (http_gate.h), so one that counts as activity restarts its clock.
    void setIdleExit(fugue_helper::IdleExit *idleExit) { m_idleExit = idleExit; }
    // Over HTTP: the blob store of the chunked uploads (upload.h); a job's input may name one of its blobs. Null: no uploads.
    void setBlobs(fugue_helper::BlobStore *blobs) { m_blobs = blobs; }
    // A model sent by upload_* with "kind": "model" goes into the fetch cache (model_upload.h, #756). Null: refused.
    void setModelUploads(fugue_helper::ModelUploads *models) { m_modelUploads = models; }
    // A job is queued or running: the files it may use are not removed from the fetch cache.
    bool busy() {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[id, job] : m_jobs)
            if (job.finishedSeq == 0)
                return true;
        return false;
    }

    // One client's conversation: a JSON line per operation from `next` (false: the client hung up), a reply to each. True when the
    // client asked for shutdown.
    bool converse(const std::function<bool(std::string &)> &next) {
        std::string line;
        while (next(line)) {
            if (line.empty())
                continue;
            const json message = json::parse(line, nullptr, false);
            if (message.is_discarded() || !message.is_object()) {
                say({{"error", errorJson("input_invalid", "a line that is not a JSON object")}});
                continue;
            }
            if (message.value("op", "") == "shutdown") {
                say({{"id", message.value("id", json())}});
                return true;
            }
            json reply = handle(message);
            reply["id"] = message.value("id", json());
            say(reply);
        }
        return false;
    }

    int serve() {
        sd_set_progress_callback(&Server::progressed, this);
        std::thread worker([this] { work(); });
        worker.detach(); // ended with the process (_Exit): a running job is not waited for
        converse([](std::string &line) { return static_cast<bool>(std::getline(std::cin, line)); });
        // Without the exit-time teardown, as the one-shot run (main()).
        std::fflush(stdout);
        std::_Exit(0);
    }

    // --serve --socket PATH [--idle-exit SECONDS]: the same protocol on a Unix socket, for a helper that outlives the process that
    // started it (the command line's: the next call finds it by the socket, its models still loaded). One client at a time, as the
    // helper runs one job at a time; a client that connects meanwhile waits in the socket's backlog. When a client hangs up its jobs
    // are cancelled and forgotten; the loaded models stay. The helper ends, and removes the socket, after SECONDS with no client and
    // no job, on SIGINT or SIGTERM, when a client asks for shutdown, or when a job its client left (and that was told to stop) is still
    // running kAbandonedJobSeconds later, so one job that does not stop never wedges the helper for the calls that follow.
    //
    // Who owns the socket: the helper holds an flock on `PATH.live` for as long as it serves (the starter, engine/shared_helper.h,
    // removes a socket file only when it can take that lock), and removes the socket at its end only if the file is still the one it
    // bound (the same device and inode).
    int serveSocket(const std::string &path, long idleSeconds) {
        std::string why;
        if (!fugue_helper::checkSocketPath(path, why)) {
            std::fprintf(stderr, "fugue-helper: %s\n", why.c_str());
            return 1;
        }
        // Held until the process ends (the descriptor is never closed; not inherited by anything this starts).
        const int life = ::open((path + ".live").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (life < 0 || ::flock(life, LOCK_EX | LOCK_NB) != 0) {
            std::fprintf(stderr, "fugue-helper: another helper serves %s (its lock %s.live is held)\n", path.c_str(), path.c_str());
            return 1;
        }
        std::signal(SIGPIPE, SIG_IGN); // a client that hangs up mid-write is an error return, never a signal
        m_onSocket = true;
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGINT);
        sigaddset(&signals, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
        const int listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1); // checkSocketPath: it fits
        // The folder is mode 0700 (checkSocketPath), so no one else reaches the socket before the chmod.
        if (listener < 0 || ::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
            std::fprintf(stderr, "fugue-helper: cannot listen on %s\n", path.c_str());
            return 1;
        }
        if (::chmod(path.c_str(), 0600) != 0 || ::listen(listener, 16) != 0) {
            ::unlink(path.c_str());
            std::fprintf(stderr, "fugue-helper: cannot listen on %s\n", path.c_str());
            return 1;
        }
        struct stat bound {};
        if (::lstat(path.c_str(), &bound) != 0) {
            std::fprintf(stderr, "fugue-helper: cannot listen on %s\n", path.c_str());
            return 1;
        }
        // Only the file it bound is removed: a socket another helper made at the path since (a start that raced this one's end) is its.
        const auto finish = [path, device = bound.st_dev, node = bound.st_ino] {
            struct stat now {};
            if (::lstat(path.c_str(), &now) == 0 && now.st_dev == device && now.st_ino == node)
                ::unlink(path.c_str());
            std::_Exit(0);
        };
        std::thread([signals, finish]() mutable {
            int received = 0;
            sigwait(&signals, &received);
            finish();
        }).detach();
        sd_set_progress_callback(&Server::progressed, this);
        std::thread worker([this] { work(); });
        worker.detach();
        // A job whose client left was told to stop; one that is still running kAbandonedJobSeconds later is not going to, and every call
        // after it would queue behind it for good (the helper is never idle, so its idle exit never comes). The helper ends itself.
        // Never freed: its thread looks at it until the process ends.
        auto *stuck = new fugue_helper::IdleExit(std::chrono::seconds(kAbandonedJobSeconds), [this] { return !abandonedJobRunning(); });
        stuck->start(std::chrono::milliseconds(500), [finish] {
            std::fprintf(stderr, "fugue-helper: a job its client left did not stop within %d s; ending, so the next call starts a new helper\n",
                         kAbandonedJobSeconds);
            finish();
        });
        // The log is a file of tmpfs for the life of the helper: kept to its last 256 KB.
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                fugue_helper::capLogFile(STDERR_FILENO, 1 << 20, 256 << 10);
            }
        }).detach();
        if (idleSeconds > 0) {
            // Never freed: its thread looks at it until the process ends.
            auto *idleExit = new fugue_helper::IdleExit(std::chrono::seconds(idleSeconds), [this] { return clientHere() || active(); });
            idleExit->start(std::chrono::milliseconds(500), finish);
        }
        std::fprintf(stderr, "fugue-helper: serving unix:%s\n", path.c_str());
        for (;;) {
            const int client = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (client < 0) {
                if (errno != EINTR && errno != ECONNABORTED)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // not a spin on a failing accept
                continue;
            }
            if (serveClient(client))
                finish();
        }
    }

    // A listener that could not be made ends the process at once: returning from main would wait for the worker thread, so a session's
    // "cannot listen" (which tries another port) would otherwise hang.
    [[noreturn]] void bindFailed() {
        std::error_code ignored;
        fs::remove_all(m_base, ignored); // the work folder of this process (a retry would leave one each time)
        std::fflush(stderr);
        std::_Exit(1);
    }

    int serveHttp(const std::string &address, int port, const std::string &key, const std::string &socketPath = {}) {
        sd_set_progress_callback(&Server::progressed, this);
        std::thread worker([this] { work(); });
        worker.detach();
        httplib::Server http;
        http.set_payload_max_length(512u * 1024 * 1024);
        // Before the body is read (it may be 512 MB): the key and the size of an upload chunk (http_gate.h).
        http.set_pre_routing_handler(fugue_helper::keyedGate(key, m_blobs ? m_blobs->chunkMost() : 0, [this](const std::string &op) {
            if (m_idleExit)
                m_idleExit->admit(op);
        }, m_blobs ? fugue_helper::chunkArrival(*m_blobs, m_modelUploads) : std::function<void(const std::string &)>()));
        http.set_socket_options(fugue_helper::listenSocketOptions); // not the library's default, which shares the port (SO_REUSEPORT)
        http.set_error_handler([](const httplib::Request &, httplib::Response &res) {
            if (!res.body.empty())
                return;
            const std::string code = res.status == 404 ? "not_found" : res.status == 413 ? "payload_too_large" : "input_invalid";
            reply(res, {{"error", errorJson(code, "HTTP " + std::to_string(res.status))}}, res.status);
        });
        http.set_exception_handler([](const httplib::Request &, httplib::Response &res, std::exception_ptr) {
            reply(res, {{"error", errorJson("helper_failed", "the helper failed on this request")}});
        });
        auto post = [&](const char *name, std::function<json(const json &)> call) {
            http.Post(std::string("/fugue/v1/") + name, [call](const httplib::Request &req, httplib::Response &res) {
                json body = json::object();
                if (!req.body.empty()) {
                    body = json::parse(req.body, nullptr, false);
                    if (body.is_discarded() || !body.is_object())
                        return reply(res, {{"error", errorJson("input_invalid", "the body is not a JSON object")}});
                }
                reply(res, attempt([&] { return call(body); }));
            });
        };
        post("describe", [this](const json &) {
            json described{{"protocol", 1},
                        {"engine", "sdcpp"},
                        {"shares_filesystem", false},
                        {"backend", FUGUE_BACKEND},
                        {"capabilities", capabilities()},
                        {"operations", operations()},
                        {"free_memory_bytes", availableMemory()},
                        {"host", hostName()},
                        {"build", {{"helper", FUGUE_HELPER_VERSION},
                                   {"fork", FUGUE_BUILD_FORK},
                                   {"ggml", FUGUE_BUILD_GGML},
                                   {"cutlass", std::string(FUGUE_BUILD_CUTLASS).empty() ? json(nullptr) : json(FUGUE_BUILD_CUTLASS)},
                                   {"backend", FUGUE_BACKEND},
                                   {"onnxruntime", onnxRuntimeVersion()}}}};
            // On a RunPod pod the host name is a random container id: the GPU type names the machine (spec 8.7).
            if (const char *pod = std::getenv("RUNPOD_POD_ID"); pod && *pod)
                described["pod"] = true;
            if (const std::string gpu = deviceName(); !gpu.empty())
                described["gpu"] = gpu;
            // The GPU's own memory (#602): what a workflow's estimate is compared with. Sent only once a job ran, so describe never makes a
            // CUDA context on an idle host; free_bytes is then read now, as another program may have taken some since the job. held_bytes
            // is what this helper's loaded models take, which it gives up for a run that needs the room; no free_bytes when the device
            // does not tell it. free_memory_bytes stays MemAvailable.
            if (const size_t total = g_held.total(); total > 0) {
                described["gpu_memory"] = {{"total_bytes", total}, {"held_bytes", g_held.held()}};
                if (const std::optional<size_t> free = fugue_helper::knownFree(deviceMemory()))
                    described["gpu_memory"]["free_bytes"] = *free;
            }
            if (m_blobs && m_blobs->enabled()) // the client sends inputs over a few MB by upload_* (upload.h), in chunks of at most chunk_most
                described["upload"] = m_blobs->info();
            return described;
        });
        post("models", [this](const json &body) {
            std::vector<std::string> only;
            if (body.contains("names") && body["names"].is_array())
                for (const json &name : body["names"])
                    if (name.is_string())
                        only.push_back(name.get<std::string>());
            json listed = m_models->list(body.value("hash", false), only, body.value("rescan", false));
            if (m_fetcher) {
                m_fetcher->refreshRoom(); // an upload gone quiet gives its room back before the room is told
                listed["fetch"] = m_fetcher->info(); // so the client knows, from the list it keeps, where a model may be fetched
            }
            return listed;
        });
        // Fetching a model by source into --cache (fetch.h): the answers are the fetch's own, {"name","state",...} or an error.
        post("fetch", [this](const json &body) { return m_fetcher ? m_fetcher->submit(body) : fetchOff(); });
        post("fetch_status", [this](const json &body) {
            if (!m_fetcher)
                return fetchOff();
            m_fetcher->refreshRoom(); // before status() takes its lock
            return m_fetcher->status(body);
        });
        post("fetch_cancel", [this](const json &body) { return m_fetcher ? m_fetcher->cancel(body) : fetchOff(); });
        post("submit", [this](const json &body) { return submitHttp(body); });
        if (m_blobs && m_blobs->enabled())
            fugue_helper::installUploadRoutes(http, *m_blobs, m_modelUploads);
        for (const char *op : {"status", "cancel", "result"})
            post(op, [this, op](const json &body) {
                json message = body;
                message["op"] = op;
                return handle(message);
            });
        post("shutdown", [](const json &) { return json::object(); }); // the host runs the server
        http.Get(R"(/fugue/v1/result/([^/]+)/(\d+))", [this](const httplib::Request &req, httplib::Response &res) {
            const std::string file = fileOf(req.matches[1], std::stoul(req.matches[2]));
            std::ifstream in(file, std::ios::binary);
            if (file.empty() || !in)
                return reply(res, {{"error", errorJson("input_invalid", "no output file " + req.matches[2].str() + " of job \"" + req.matches[1].str() + "\"")}}, 404);
            std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            res.set_content(std::move(bytes), "application/octet-stream");
        });
        // The newest frame of a sampling job (a PNG): the one `preview_seq` in its status counts; renamed over, so never half written.
        http.Get(R"(/fugue/v1/preview/([^/]+))", [this](const httplib::Request &req, httplib::Response &res) {
            const std::string file = previewOf(req.matches[1]);
            std::ifstream in(file, std::ios::binary);
            if (file.empty() || !in)
                return reply(res, {{"error", errorJson("input_invalid", "no job \"" + req.matches[1].str() + "\" with a preview")}}, 404);
            std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            res.set_content(std::move(bytes), "image/png");
        });
        if (!socketPath.empty()) {
            std::string why;
            if (!fugue_helper::bindUnixSocket(http, socketPath, why)) {
                std::fprintf(stderr, "fugue-helper: %s\n", why.c_str());
                bindFailed();
            }
            std::fprintf(stderr, "fugue-helper: serving unix:%s (models: %zu roots)\n", socketPath.c_str(), m_models->roots().size());
        } else {
            if (!http.bind_to_port(address, port)) {
                std::fprintf(stderr, "fugue-helper: cannot listen on %s:%d\n", address.c_str(), port);
                bindFailed();
            }
            std::fprintf(stderr, "fugue-helper: serving http://%s:%d/fugue/v1/ (models: %zu roots)\n", address.c_str(), port, m_models->roots().size());
        }
        http.listen_after_bind();
        return 0;
    }

private:
    struct Job {
        json request; // the one-shot form
        fs::path dir; // HTTP: its work dir
        std::vector<std::string> files; // HTTP: the output files, as result/<job>/<i> indexes them
        json resolved = json::array(); // HTTP: the model handles it named, and the files they became
        std::vector<PendingModel> pending; // HTTP: handles with a sha256, resolved when the job starts
        std::vector<std::string> blobs; // HTTP: the uploaded blobs its inputs name, held in the store until it ends
        uint64_t previewSeq = 0; // HTTP: the frames of the sampling written so far (status "preview_seq"; the newest is dir/preview.png)
        bool keep = false; // HTTP: "keep_outputs": its stage files stay as blobs, and the result names them
        std::chrono::steady_clock::time_point startedAt; // when the worker began the job (state running)
        std::optional<double> seconds; // from startedAt to its end, a done job's (#603)
        std::optional<size_t> peakBytes; // the device memory it held at its peak (PeakMeter), when it could be told
        std::optional<size_t> heldBytes; // what the helper's loaded models took when it ended (HeldMemory), when it could be told
        uint64_t finishedSeq = 0;
        std::chrono::steady_clock::time_point finishedAt;
        bool abandoned = false; // --socket: its client hung up while it ran; dropped when it ends, whatever the outcome
        std::string stage;
        std::string state = "queued";
        json outputs = json::object();
        json error;
        bool cancel = false;
    };

    fugue_helper::IdleExit *m_idleExit = nullptr;
    fugue_helper::BlobStore *m_blobs = nullptr;
    fugue_helper::ModelUploads *m_modelUploads = nullptr;
    fugue_helper::JobRefs m_refs; // under m_mutex

    // image.reconstruct only where ONNX Runtime opens (the library is optional at run time).
    static json capabilities() {
        json list = {"text.encode", "latent.sample", "latent.decode", "latent.encode", "image.upscale", "image.restore"};
        if (reconstructAvailable()) { // ONNX Runtime opens: the ops that run on the processor too
            list.push_back("image.reconstruct");
            list.push_back("image.removebg");
            list.push_back("image.segment");
        }
        if (object3dAvailable())
            list.push_back("image.object3d");
        return list;
    }

    json operations() const {
        json ops = json::array({"models"});
        if (m_fetcher && m_fetcher->enabled())
            ops.push_back("fetch");
        if (m_blobs && m_blobs->enabled()) {
            ops.push_back("upload");
            ops.push_back("blob"); // keep_outputs, blob_keep and GET blob/<sha>
            if (m_modelUploads && m_modelUploads->enabled())
                ops.push_back("upload_model"); // upload_begin with "kind": "model" (model_upload.h)
        }
        if (m_models)
            ops.push_back("job_refs"); // an input may name another job's output (job_refs.h)
        return ops;
    }

    // Under m_mutex: `job` as the rules of job_refs.h see a producer: its state and the file of each output (the index its result lists).
    fugue_helper::Producer producerOf(const Job &job) const {
        fugue_helper::Producer view;
        view.state = job.state;
        view.error = job.error;
        for (const auto &[name, file] : job.outputs.items())
            if (file.is_object() && file.contains("file") && file["file"].is_number_unsigned() && file["file"].get<size_t>() < job.files.size())
                view.files[name] = job.files[file["file"].get<size_t>()];
        return view;
    }

    // As the job starts: the files its inputs name (job_refs.h) go into its request, or it fails here, with no GPU time spent.
    void resolveRefs(const std::vector<fugue_helper::JobRef> &refs, json &request) {
        for (const fugue_helper::JobRef &ref : refs) {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto found = m_jobs.find(ref.job);
            const fugue_helper::Producer view = found == m_jobs.end() ? fugue_helper::Producer() : producerOf(found->second);
            std::string path;
            if (const auto failure = fugue_helper::resolveRef(ref, found == m_jobs.end() ? nullptr : &view, path))
                fail(failure->code, failure->message);
            request[ref.input] = path;
        }
    }

    // Under m_mutex: `id` failed or was cancelled, so the queued jobs that read its output (and theirs) end now: no GPU time, and Fugue sees
    // the error at its next poll.
    void failDependents(const std::string &id) {
        const auto ended = m_jobs.find(id);
        const std::string state = ended == m_jobs.end() ? "cancelled" : ended->second.state;
        const std::vector<std::string> doomed = m_refs.doomed(id, [this](const std::string &consumer) {
            const auto found = m_jobs.find(consumer);
            return found != m_jobs.end() && found->second.state == "queued";
        });
        for (const std::string &consumer : doomed) {
            Job &job = m_jobs[consumer];
            const bool cancelled = state == "cancelled";
            job.state = "error";
            job.error = errorJson(cancelled ? "upstream_cancelled" : "upstream_failed",
                                  "job " + id + (cancelled ? " was cancelled" : " failed") + ", so this job, which reads its output, did not run");
            job.finishedSeq = ++m_finished;
            job.finishedAt = std::chrono::steady_clock::now();
            if (m_blobs)
                releaseBlobs(job);
            m_refs.release(consumer);
            say(statusOf(consumer, job));
        }
    }

    // Under m_mutex: the blobs a job named as inputs may be removed from the store again.
    void releaseBlobs(Job &job) {
        for (const std::string &sha : job.blobs)
            m_blobs->release(sha);
        job.blobs.clear();
    }

    static json fetchOff() { return {{"error", errorJson("fetch_disabled", "this helper has no --cache folder, so it fetches nothing")}}; }

    // A reply as JSON; an error's HTTP status follows its code.
    static void reply(httplib::Response &res, const json &body, int status = 0) {
        if (status == 0) {
            status = 200;
            if (body.contains("error")) {
                const std::string code = body["error"].value("code", "");
                const std::string message = body["error"].value("message", "");
                status = code == "unauthorized" ? 401
                         : code == "input_invalid" && (message.compare(0, 6, "no job") == 0 || message.compare(0, 11, "no download") == 0) ? 404
                         : code == "input_invalid" || code == "model_missing" || code == "blob_missing" || code == "job_missing" || code.compare(0, 6, "fetch_") == 0 ? 400
                                                                                : 500;
            }
        }
        res.status = status;
        res.set_content(body.dump(), "application/json");
    }

    static std::string hostName() {
        char name[256] = {};
        return gethostname(name, sizeof name - 1) == 0 ? name : "";
    }

    // The frame file of a job that has written one, else empty.
    std::string previewOf(const std::string &id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_jobs.find(id);
        return found == m_jobs.end() || found->second.previewSeq == 0 ? std::string() : (found->second.dir / "preview.png").string();
    }

    std::string fileOf(const std::string &id, size_t index) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_jobs.find(id);
        return found == m_jobs.end() || index >= found->second.files.size() ? std::string() : found->second.files[index];
    }

    // Under m_mutex: a finished job's files stay for an hour or until 20 newer jobs have finished.
    void purge() {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::string> done;
        for (const auto &[id, job] : m_jobs)
            if (job.finishedSeq)
                done.push_back(id);
        std::sort(done.begin(), done.end(), [this](const std::string &a, const std::string &b) { return m_jobs[a].finishedSeq > m_jobs[b].finishedSeq; });
        for (size_t i = 0; i < done.size(); ++i) {
            Job &job = m_jobs[done[i]];
            if ((i < 20 && now - job.finishedAt < std::chrono::hours(1)) || m_refs.held(done[i]) > 0)
                continue; // a job that waits to read its output keeps it (job_refs.h)
            releaseBlobs(job);
            m_refs.release(done[i]);
            std::error_code ignored;
            fs::remove_all(job.dir, ignored);
            m_progress.erase(done[i]);
            m_jobs.erase(done[i]);
        }
    }

    // Writes one input's data into the job's dir; the {"path"} the stdio protocol takes. An input that names an uploaded blob
    // ({"blob": sha256, "format"}, upload.h) is the blob's file, held in `held` until the job ends.
    json storeInput(const json &input, const fs::path &dir, const std::string &name, size_t index, std::vector<std::string> &held) {
        if (input.is_object() && input.contains("blob")) {
            const std::string sha = input["blob"].is_string() ? fugue_helper::blobDigest(input["blob"].get<std::string>()) : std::string();
            if (sha.empty())
                fail("input_invalid", "input \"" + name + "\": \"blob\" is a sha256 (64 hex digits)");
            const std::string path = m_blobs ? m_blobs->acquire(sha) : std::string();
            if (path.empty())
                fail("blob_missing", "input \"" + name + "\" names the blob " + sha + ", which this helper does not have (never uploaded, or removed to make room); upload it again");
            held.push_back(sha);
            return {{"path", path}};
        }
        if (!input.is_object() || !input.contains("data") || !input["data"].is_string())
            fail("input_invalid", "input \"" + name + "\" needs {\"data\": base64, \"format\"} or {\"blob\": sha256, \"format\"}");
        const std::string format = input.value("format", "");
        const std::string ext = format == "png" ? ".png" : ".bin";
        // The name is the caller's: only letters, digits, - and _ reach the file's name, so it stays in `dir`.
        std::string safe;
        for (const char c : name)
            safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ? c : '_';
        const fs::path path = dir / (safe.substr(0, 64) + "-" + std::to_string(index) + ext);
        const std::string bytes = base64Decode(input["data"].get<std::string>());
        std::ofstream out(path, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out.flush())
            fail("helper_failed", "cannot write " + path.string());
        return {{"path", path.string()}};
    }

    // What decides whether an edit sample reads its text encoder (stage_reads.h): its reference images, and the model, read from the header
    // of its diffusion model or checkpoint (resolved already). Called with the engine held.
    static fugue_helper::StageFacts stageFacts(const json &request) {
        fugue_helper::StageFacts facts;
        const json params = request.value("params", json::object());
        facts.references = params.contains("ref_images") && params["ref_images"].is_array() && !params["ref_images"].empty();
        if (!facts.references)
            return facts;
        const json context = request.value("context", json::object());
        const std::string model = context.value("diffusion_model_path", context.value("model_path", std::string()));
        if (model.empty())
            return facts; // not known: it reads it
        char *text = sd_fugue_inspect_model(model.c_str());
        const json answer = text ? json::parse(text, nullptr, false) : json();
        sd_fugue_string_free(text);
        if (answer.is_object() && answer.value("recognised", false) && answer.contains("version") && answer["version"].is_string())
            facts.editReadsTextEncoder = fugue_helper::editSampleReadsTextEncoder(answer["version"].get<std::string>());
        return facts;
    }

    // The file a handle names; for an `optional` part (one the stage does not read) that this host lacks, a stand-in (stage_reads.h), with
    // `stoodIn` set. Any other failure is the job's.
    std::string resolvePart(const std::string &key, const json &handle, bool optional, bool &stoodIn, const std::function<bool()> &cancelled = {}) {
        stoodIn = false;
        try {
            return m_models->resolve(key, handle, cancelled);
        } catch (const Failure &failure) {
            if (!optional || failure.code != "model_missing")
                throw;
        }
        stoodIn = true;
        const std::vector<fs::path> &roots = m_models->roots();
        return fugue_helper::standInFor(roots.empty() ? std::string() : roots.front().string(), handle.value("name", std::string()));
    }

    // A model value: a path inside the roots as it is, or a handle's file; recorded in `used`. An `optional` one (a text encoder part of a
    // stage other than text.encode) is resolved in the job, after the others (PendingModel).
    json modelValue(const std::string &key, const json &value, json &used, const std::string &pointer, std::vector<PendingModel> &pending,
                    bool optional = false, const std::string &capability = {}) {
        if (value.is_string()) {
            if (!m_models->inside(value.get<std::string>()))
                fail("input_invalid", key + ": \"" + value.get<std::string>() + "\" is not inside the model folders; name the file by a handle");
            return value;
        }
        if (!value.is_object())
            fail("input_invalid", key + ": a model is a path or a handle");
        if (optional || !Models::parse(key, value).sha.empty()) { // hashed in the job, not in this request
            pending.push_back({pointer, key, value, optional, capability});
            return "";
        }
        const std::string path = m_models->resolve(key, value);
        json entry = value;
        entry["key"] = key;
        entry["path"] = path;
        used.push_back(entry);
        return path;
    }

    // The context options a remote client may set (#545): the model files, by handle or by a path inside the
    // roots, and the one switch Fugue sends. Any other key is refused, so a client cannot reach an engine
    // option that opens a host file or a network connection (rpc_servers, ...).
    static bool contextKeyAllowed(const std::string &key) {
        static const std::set<std::string> allowed{
            "model_path",       "diffusion_model_path", "high_noise_diffusion_model_path", "vae_path",
            "taesd_path",       "llm_path",             "clip_l_path",                     "clip_g_path",
            "clip_vision_path", "t5xxl_path",           "controlnet_path",                 "tokenizer",
            "sage_attn",        "dinov3_path",          "flow_path",                       "octree_path",
            "gs_path",
        };
        return allowed.count(key) != 0;
    }

    // The request over HTTP made ready for submit(): paths only inside the roots, handles
    // resolved, input data written into a work dir of the job.
    json submitHttp(const json &body) {
        const std::string capability = body.value("capability", "");
        if (capability.empty())
            fail("input_invalid", "\"capability\" is required");
        json message = body;
        json used = json::array();
        std::vector<PendingModel> pending;
        json params = body.value("params", json::object());
        if (!params.is_object())
            fail("input_invalid", "\"params\" is not an object");
        for (auto &[key, value] : params.items()) {
            if (key == "context" && !value.is_object())
                fail("input_invalid", "\"context\" is not an object");
            if (key == "context") {
                for (auto &[ckey, cvalue] : value.items()) {
                    if (!contextKeyAllowed(ckey))
                        fail("input_invalid", "context option \"" + ckey + "\" is not one a remote client may set");
                    if ((ckey.size() > 5 && ckey.compare(ckey.size() - 5, 5, "_path") == 0) || ckey == "tokenizer") {
                        const bool optional = fugue_helper::partOfContextKey(ckey) == fugue_helper::ModelPart::TextEncoder &&
                                              !fugue_helper::stageReads(capability, fugue_helper::ModelPart::TextEncoder);
                        cvalue = modelValue(ckey, cvalue, used, "/context/" + ckey, pending, optional, capability);
                        if (ckey == "tokenizer" && cvalue.is_string())
                            if (const std::string why = fugue_helper::tokenizerPathError(cvalue.get<std::string>()); !why.empty())
                                fail("input_invalid", why);
                    }
                }
            } else if (key == "loras" && value.is_array()) {
                size_t index = 0;
                for (json &lora : value) {
                    if (!lora.is_object() || !lora.contains("path"))
                        fail("input_invalid", "a lora needs a \"path\"");
                    lora["path"] = modelValue("loras", lora["path"], used, "/params/loras/" + std::to_string(index++) + "/path", pending);
                }
            } else if (key.size() > 5 && key.compare(key.size() - 5, 5, "_path") == 0 && (value.is_string() || value.is_object())) {
                value = modelValue(key, value, used, "/params/" + key, pending);
            }
        }
        // Nothing else of the host's is read: an image option names no host file.
        auto noHostImage = [](const json &v) {
            if (isImage(v))
                fail("input_invalid", "an {\"image\": PATH} option reads a host file; send the image as an input");
        };
        for (const auto &[key, value] : params.items()) {
            noHostImage(value);
            if (value.is_array())
                for (const json &item : value)
                    noHostImage(item);
        }

        std::error_code ec;
        fs::create_directories(m_base, ec);
        std::string pattern = (m_base / "job-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            fail("helper_failed", "cannot make a work dir under " + m_base.string());
        const fs::path dir = pattern;
        std::vector<std::string> held; // the blobs the inputs name, held from here until the job ends
        const auto releaseHeld = [this, &held] {
            for (const std::string &sha : held)
                m_blobs->release(sha);
            held.clear();
        };
        try {
            // An image option (ref_images, ...) arrives as {"data", "format"}; it becomes the {"image": PATH}
            // of a file in the job's dir.
            auto imageOption = [&](const json &v, const std::string &name, size_t index) -> json {
                return {{"image", storeInput(v, dir, name, index, held)["path"]}};
            };
            auto isData = [](const json &v) { return v.is_object() && (v.contains("data") || v.contains("blob")); };
            for (auto &[key, value] : params.items()) {
                if (isData(value)) {
                    value = imageOption(value, "param-" + key, 0);
                } else if (value.is_array()) {
                    for (size_t i = 0; i < value.size(); ++i) {
                        // A list item is {"image": ...} for the engine; the client sends {"image": {data}} or {data}.
                        if (isData(value[i]))
                            value[i] = imageOption(value[i], "param-" + key, i);
                        else if (value[i].is_object() && value[i].contains("image") && isData(value[i]["image"]))
                            value[i] = imageOption(value[i]["image"], "param-" + key, i);
                    }
                }
            }
            message["params"] = params;
            json inputs = body.value("inputs", json::object());
            if (!inputs.is_object())
                fail("input_invalid", "\"inputs\" is not an object");
            // An input that names another job's output (job_refs.h) is read when this job starts: nothing to store now.
            std::vector<fugue_helper::JobRef> refs;
            for (auto it = inputs.begin(); it != inputs.end();) {
                if (!fugue_helper::isJobRef(it.value())) {
                    ++it;
                    continue;
                }
                fugue_helper::JobRef ref;
                if (const std::string why = fugue_helper::parseJobRef(capability, it.key(), it.value(), ref); !why.empty())
                    fail("input_invalid", why);
                refs.push_back(ref);
                it = inputs.erase(it);
            }
            for (auto &[name, value] : inputs.items()) {
                if (value.is_array()) {
                    json list = json::array();
                    for (size_t i = 0; i < value.size(); ++i)
                        list.push_back(storeInput(value[i], dir, name, i, held));
                    value = list;
                } else {
                    value = storeInput(value, dir, name, 0, held);
                }
            }
            for (const fugue_helper::JobRef &ref : refs)
                inputs[ref.input] = {{"path", ""}}; // the producer's file, put here when the job starts
            message["inputs"] = inputs;
            message["output_dir"] = dir.string();
            json out = submit(message, dir, used, pending, held, refs);
            if (out.contains("error")) {
                releaseHeld();
                fs::remove_all(dir, ec);
            }
            return out;
        } catch (...) {
            releaseHeld();
            fs::remove_all(dir, ec);
            throw;
        }
    }

    void say(const json &message) {
        if (m_models)
            return; // over HTTP, state is asked for
        const std::string text = message.dump() + "\n";
        std::lock_guard<std::mutex> lock(m_out);
        if (!m_onSocket) {
            std::fwrite(text.data(), 1, text.size(), stdout);
            std::fflush(stdout);
            return;
        }
        // On the socket: to the client that is there, nowhere when none is (a cancelled job of one that left says its end to no one).
        for (size_t sent = 0; m_client >= 0 && sent < text.size();) {
            const ssize_t put = ::send(m_client, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
            if (put > 0)
                sent += static_cast<size_t>(put);
            else if (put < 0 && errno != EINTR)
                break; // it hung up: the read loop sees it
        }
    }

    // A client is connected (--socket).
    bool clientHere() {
        std::lock_guard<std::mutex> lock(m_out);
        return m_client >= 0;
    }

    // A job its client left (forgetJobs) is still running.
    bool abandonedJobRunning() {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[id, job] : m_jobs)
            if (job.abandoned && job.state == "running")
                return true;
        return false;
    }

    // How long a job its client left may take to stop before the helper ends itself.
    static constexpr int kAbandonedJobSeconds = 30;

    // A job is queued or running, or not yet forgotten.
    bool active() {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[id, job] : m_jobs)
            if (job.state == "queued" || job.state == "running")
                return true;
        return false;
    }

    // One client of the socket, to its end: true when it asked for shutdown.
    bool serveClient(int client) {
        {
            std::lock_guard<std::mutex> lock(m_out);
            m_client = client;
        }
        std::string pending;
        const bool asked = converse([&](std::string &line) {
            for (;;) {
                if (const size_t end = pending.find('\n'); end != std::string::npos) {
                    line = pending.substr(0, end);
                    pending.erase(0, end + 1);
                    return true;
                }
                char chunk[65536];
                const ssize_t got = ::read(client, chunk, sizeof chunk);
                if (got > 0)
                    pending.append(chunk, static_cast<size_t>(got));
                else if (got == 0 || errno != EINTR)
                    return false;
            }
        });
        {
            std::lock_guard<std::mutex> lock(m_out);
            m_client = -1;
        }
        ::close(client);
        forgetJobs();
        return asked;
    }

    // The client is gone: what it queued is cancelled and what it left is dropped, so the next client's jobs wait for none of it. The
    // running job is told to stop (as `cancel` does); it is dropped when it ends.
    void forgetJobs() {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_jobs.begin(); it != m_jobs.end();) {
            Job &job = it->second;
            if (job.state == "running") {
                job.cancel = true;
                job.abandoned = true;
                if (m_running)
                    sd_cancel_generation(m_running, SD_CANCEL_ALL);
                if (m_runningDgl)
                    sd_dgl_ctx_cancel(m_runningDgl);
                if (m_runningStop)
                    m_runningStop();
                ++it;
            } else {
                m_progress.erase(it->first); // queued: work() passes over an id it no longer has
                it = m_jobs.erase(it);
            }
        }
    }

    // Under m_mutex.
    json statusOf(const std::string &id, const Job &job) const {
        json status{{"op", "status"}, {"job", id}, {"state", job.state}, {"stage", job.stage},
                    {"progress", job.state == "done" ? 1.0 : m_progress.count(id) ? m_progress.at(id) : 0.0}};
        if (!job.error.is_null())
            status["error"] = job.error;
        // What the helper's models take now that it ended, as its result's stats say (#602): an error or a cancel has no result.
        if (job.heldBytes && (job.state == "done" || job.state == "error" || job.state == "cancelled"))
            status["held_vram_mb"] = *job.heldBytes / (1024 * 1024);
        if (m_models && job.previewSeq > 0)
            status["preview_seq"] = job.previewSeq;
        return status;
    }

    json handle(const json &message) {
        const std::string op = message.value("op", "");
        if (op == "submit")
            return submit(message);
        const std::string id = message.value("job", "");
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_models)
            purge();
        const auto found = m_jobs.find(id);
        if (op != "status" && op != "cancel" && op != "result")
            return {{"error", errorJson("input_invalid", "unknown op \"" + op + "\"")}};
        if (found == m_jobs.end())
            return {{"error", errorJson("input_invalid", "no job \"" + id + "\"")}};
        Job &job = found->second;
        if (op == "status") {
            json status = statusOf(id, job);
            status.erase("op");
            status.erase("job");
            return status;
        }
        if (op == "cancel") {
            if (job.state == "queued") {
                job.state = "cancelled";
                say(statusOf(id, job));
                if (m_models) {
                    std::error_code ignored;
                    fs::remove_all(job.dir, ignored);
                    releaseBlobs(job);
                    m_refs.release(id);
                    failDependents(id);
                }
                m_jobs.erase(found); // work() passes over an id it no longer has
                m_progress.erase(id);
                return {{"state", "cancelled"}};
            } else if (job.state == "running") {
                job.cancel = true;
                if (m_running)
                    sd_cancel_generation(m_running, SD_CANCEL_ALL);
                if (m_runningDgl)
                    sd_dgl_ctx_cancel(m_runningDgl);
                if (m_runningStop)
                    m_runningStop();
            }
            return {{"state", job.state}};
        }
        if (job.state != "done")
            return {{"error", errorJson("input_invalid", "job \"" + id + "\" is " + job.state + ", not done")}};
        // The options it ran with, as it was given them (the library reports no others).
        json used = job.request.value("params", json::object());
        used["engine"] = "sdcpp";
        // What it held on the device at its peak, as 7.2's stats say it (#602).
        json stats = json::object();
        if (job.peakBytes)
            stats["peak_vram_mb"] = *job.peakBytes / (1024 * 1024);
        if (job.heldBytes)
            stats["held_vram_mb"] = *job.heldBytes / (1024 * 1024);
        if (job.seconds) // the time of the job itself, from its start on the worker: Fugue's run time estimate keeps it (#603)
            stats["seconds"] = *job.seconds;
        if (m_models) { // the files stay to be fetched, until purge()
            used["models"] = job.resolved;
            json reply{{"outputs", job.outputs}, {"used", used}};
            if (!stats.empty())
                reply["stats"] = stats;
            return reply;
        }
        json reply{{"outputs", job.outputs}, {"used", used}};
        if (!stats.empty())
            reply["stats"] = stats;
        // Fugue fetches a result once, at once: the job is done with.
        m_progress.erase(id);
        m_jobs.erase(found);
        return reply;
    }

    json submit(const json &message, const fs::path &workDir = {}, const json &resolved = json::array(), const std::vector<PendingModel> &pending = {},
                const std::vector<std::string> &blobs = {}, const std::vector<fugue_helper::JobRef> &refs = {}) {
        static const std::map<std::string, std::string> ops{{"text.encode", "encode"},
                                                            {"latent.sample", "sample"},
                                                            {"latent.decode", "decode"},
                                                            {"latent.encode", "vae_encode"},
                                                            {"image.upscale", "upscale"},
                                                            {"image.restore", "restore"},
                                                            {"image.reconstruct", "reconstruct"},
                                                            {"image.removebg", "removebg"},
                                                            {"image.segment", "segment"},
                                                            {"image.object3d", "object3d"}};
        const std::string capability = message.value("capability", "");
        const auto op = ops.find(capability);
        if (op == ops.end())
            return {{"error", errorJson("input_invalid", "no capability \"" + capability + "\"")}};
        json params = message.value("params", json::object());
        json request{{"op", op->second}, {"context", params.value("context", json::object())}};
        params.erase("context");
        request["params"] = params;
        const json inputs = message.value("inputs", json::object());
        for (const char *name : {"conditioning", "latent", "init_latent", "image", "mask", "frames", "video"})
            if (inputs.contains(name) && inputs[name].is_object() && inputs[name].contains("path"))
                request[name] = inputs[name]["path"];
        const std::filesystem::path dir = message.value("output_dir", "");
        if (dir.empty())
            return {{"error", errorJson("input_invalid", "\"output_dir\" is required")}};
        if (op->second == "encode")
            request["conditioning"] = (dir / "conditioning.bin").string();
        else if (op->second == "sample" || op->second == "vae_encode")
            request["latent"] = (dir / "latent.bin").string();
        else if (op->second == "restore")
            request["output"] = (dir / "image.png").string();
        else if (op->second == "reconstruct")
            request["output"] = (dir / "points.ply").string();
        else if (op->second == "removebg" || op->second == "segment")
            request["output"] = (dir / "mask.png").string();
        else if (op->second == "object3d")
            request["output"] = (dir / "splat.ply").string();
        else if (op->second == "upscale") {
            request["output"] = (dir / "image.png").string(); // "image" stays the input
            request["frames_output"] = (dir / "frames-out").string();
        }
        else {
            request["image"] = (dir / "image.png").string(); // a video model writes the video instead
            request["video"] = (dir / "video.y4m").string();
        }

        // A frame of the sampling for Fugue's card: sent on the line (stdio), or counted in the status and fetched from
        // GET /fugue/v1/preview/<job> (HTTP). An older helper never reads this key, so a newer Fugue's request still runs there, without frames.
        if (op->second == "sample" && message.value("preview", json()).is_string()) {
            request["preview"] = message["preview"];
            request["preview_file"] = (dir / "preview.png").string();
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        // A producer this helper does not have, or that has ended badly already, is the answer now: the job would never run.
        for (const fugue_helper::JobRef &ref : refs) {
            const auto found = m_jobs.find(ref.job);
            const fugue_helper::Producer view = found == m_jobs.end() ? fugue_helper::Producer() : producerOf(found->second);
            std::string path;
            if (const auto failure = fugue_helper::resolveRef(ref, found == m_jobs.end() ? nullptr : &view, path);
                failure && (failure->code == "job_missing" || view.state == "error" || view.state == "cancelled"))
                return {{"error", errorJson(failure->code == "job_missing" ? "job_missing" : "input_invalid", failure->message)}};
        }
        const std::string id = std::to_string(++m_count);
        m_refs.add(id, refs);
        Job job;
        job.request = request;
        job.stage = op->second;
        job.dir = workDir;
        job.resolved = resolved;
        job.pending = pending;
        job.blobs = blobs;
        job.keep = m_blobs && message.contains("keep_outputs") && message["keep_outputs"].is_boolean() && message["keep_outputs"].get<bool>();
        m_jobs[id] = job;
        m_queue.push_back(id);
        m_wake.notify_one();
        return {{"job", id}};
    }

    void work() {
        Contexts contexts;
        fugue_helper::PeakMeter peak(deviceMemory);
        for (;;) {
            std::string id;
            json request;
            std::vector<PendingModel> pending;
            std::vector<fugue_helper::JobRef> refs;
            bool keep = false;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return !m_queue.empty(); });
                id = m_queue.front();
                m_queue.pop_front();
                const auto queued = m_jobs.find(id);
                if (queued == m_jobs.end())
                    continue; // cancelled while it waited
                Job &job = queued->second;
                if (job.state != "queued")
                    continue; // failed at once, because the job it reads did not make its file (failDependents)
                job.state = "running";
                job.startedAt = std::chrono::steady_clock::now();
                m_current = id;
                refs = m_refs.refsOf(id);
                request = job.request;
                pending = job.pending;
                keep = job.keep;
                if (!pending.empty())
                    job.stage = "models";
                say(statusOf(id, job));
            }
            std::lock_guard<std::mutex> engine(g_engineMutex);
            if (contexts.empty())
                peak.idle();
            g_held.before(deviceMemory());
            peak.start();
            const json reply = attempt([&] {
                resolveRefs(refs, request);
                if (!pending.empty()) { // hashing a big file takes a while: not in the request
                    const auto cancelled = [this, id] {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        const auto found = m_jobs.find(id);
                        return found == m_jobs.end() || found->second.cancel;
                    };
                    // The other parts first: whether an edit sample reads its text encoder depends on the model (stage_reads.h).
                    std::stable_partition(pending.begin(), pending.end(), [](const PendingModel &model) { return !model.optional; });
                    std::optional<fugue_helper::StageFacts> facts;
                    for (const PendingModel &model : pending) {
                        bool reads = true;
                        if (model.optional) {
                            if (!facts)
                                facts = stageFacts(request);
                            reads = fugue_helper::stageReads(model.capability, fugue_helper::ModelPart::TextEncoder, *facts);
                        }
                        bool stoodIn = false;
                        const std::string path = resolvePart(model.key, model.handle, !reads, stoodIn, cancelled);
                        request[json::json_pointer(model.pointer)] = path;
                        if (stoodIn)
                            continue;
                        if (model.key == "tokenizer")
                            if (const std::string why = fugue_helper::tokenizerPathError(path); !why.empty())
                                fail("input_invalid", why);
                        json entry = model.handle;
                        entry["key"] = model.key;
                        entry["path"] = path;
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_jobs[id].resolved.push_back(entry);
                    }
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_jobs[id].stage = request.value("op", "");
                }
                Hooks hooks;
                hooks.running = [this](sd_ctx_t *ctx) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (ctx && m_jobs[m_current].cancel) // asked while the models loaded
                        return false;
                    m_running = ctx;
                    return true;
                };
                hooks.runningDgl = [this](sd_dgl_ctx_t *ctx) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (ctx && m_jobs[m_current].cancel)
                        return false;
                    m_runningDgl = ctx;
                    return true;
                };
                hooks.runningStop = [this](std::function<void()> stop) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (stop && m_jobs[m_current].cancel)
                        return false;
                    m_runningStop = std::move(stop);
                    return true;
                };
                hooks.cancelled = [this] {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    return m_jobs[m_current].cancel;
                };
                hooks.progress = [this](double done) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_progress[m_current] = done;
                    say(statusOf(m_current, m_jobs[m_current]));
                };
                hooks.preview = [this](const std::string &file) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    ++m_jobs[m_current].previewSeq; // over HTTP the status says there is a new frame; stdio sends its file
                    json status = statusOf(m_current, m_jobs[m_current]);
                    status["preview"] = file;
                    say(status);
                };
                return run(request, contexts, hooks);
            });
            const std::optional<size_t> held = peak.stop();
            g_held.after(deviceMemory(), !contexts.empty());
            const std::optional<size_t> heldAfter = g_held.free() ? std::optional<size_t>(g_held.held()) : std::nullopt;
            // A stage file the client asked to keep here (its next stage runs here too) becomes a blob, hashed on this worker, and the
            // result names it, so the client neither downloads it nor sends it back (upload.h adopt).
            std::map<std::string, std::string> kept; // path -> sha256
            const bool cancelled = [this, &id] {
                std::lock_guard<std::mutex> lock(m_mutex);
                return m_jobs[id].cancel;
            }();
            if (keep && !cancelled && m_blobs && m_blobs->enabled() && !reply.contains("error") && reply.contains("outputs"))
                for (const json &output : reply["outputs"])
                    for (const auto &[name, path] : output.items())
                        if ((name == "conditioning" || name == "latent") && path.is_string())
                            if (const std::string sha = m_blobs->adopt(path.get<std::string>()); !sha.empty())
                                kept[path.get<std::string>()] = sha;
            std::lock_guard<std::mutex> lock(m_mutex);
            Job &job = m_jobs[id];
            m_running = nullptr;
            m_runningStop = nullptr;
            m_current.clear();
            job.heldBytes = heldAfter; // whatever the outcome: a job that ran out of memory may have freed the other models
            if (job.cancel) {
                job.state = "cancelled";
            } else if (reply.contains("error")) {
                job.state = "error";
                job.error = reply["error"];
            } else {
                job.state = "done";
                job.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - job.startedAt).count();
                job.peakBytes = held;
                for (const json &output : reply["outputs"])
                    for (const auto &[name, path] : output.items()) {
                        json file{{"path", path}};
                        if (m_models) { // fetched over HTTP: the file's index, kind and size
                            std::error_code ignored;
                            file = {{"file", job.files.size()},
                                    {"format", name == "image" || name == "mask" ? "png" : name == "video" ? "y4m" : name == "points" || name == "splat" ? "ply" : name},
                                    {"size", fs::file_size(path.get<std::string>(), ignored)}};
                            if (const auto blob = kept.find(path.get<std::string>()); blob != kept.end())
                                file["blob"] = blob->second;
                            job.files.push_back(path.get<std::string>());
                        }
                        if (!job.outputs.contains(name))
                            job.outputs[name] = file;
                        else if (job.outputs[name].is_array())
                            job.outputs[name].push_back(file);
                        else
                            job.outputs[name] = json::array({job.outputs[name], file});
                    }
            }
            if (m_models) {
                job.finishedSeq = ++m_finished;
                job.finishedAt = std::chrono::steady_clock::now();
                if (m_blobs)
                    releaseBlobs(job);
                m_refs.release(id); // it has read what it names
                if (job.state != "done")
                    failDependents(id);
                purge();
            }
            say(statusOf(id, job));
            if ((job.state != "done" || job.abandoned) && !m_models) { // Fugue asks nothing more of it (over HTTP it polls, and purge() ends it)
                m_progress.erase(id);
                m_jobs.erase(id);
            }
        }
    }

    // sd.cpp's progress callback, on the worker thread: one status line per step.
    static void progressed(int step, int steps, float, void *data) {
        auto *self = static_cast<Server *>(data);
        std::lock_guard<std::mutex> lock(self->m_mutex);
        if (self->m_current.empty() || steps <= 0)
            return;
        if (self->m_jobs[self->m_current].request.contains("frames")) // the frames are the progress
            return;
        if (g_restoreProgress) { // a restore's tiles are one span of its own bar, never the whole of it
            g_restoreProgress->tiles(step, steps);
            self->m_progress[self->m_current] = g_restoreProgress->value();
            self->say(self->statusOf(self->m_current, self->m_jobs[self->m_current]));
            return;
        }
        self->m_progress[self->m_current] = double(step) / steps;
        self->say(self->statusOf(self->m_current, self->m_jobs[self->m_current]));
    }

    std::mutex m_out; // stdout, written by both threads; and with it m_client
    bool m_onSocket = false; // --socket: the protocol goes to m_client, not to stdout
    int m_client = -1;       // the client of the socket that is being served, or -1
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::map<std::string, Job> m_jobs;
    std::map<std::string, double> m_progress;
    std::deque<std::string> m_queue;
    std::string m_current;         // the running job
    sd_ctx_t *m_running = nullptr; // its context while it generates, for cancel
    sd_dgl_ctx_t *m_runningDgl = nullptr; // a restore's, the same
    std::function<void()> m_runningStop;  // a reconstruct's ONNX Runtime run, the same
    int m_count = 0;
    uint64_t m_finished = 0;
    Models *m_models = nullptr; // set over HTTP
    fugue_helper::Fetcher *m_fetcher = nullptr;
    fs::path m_base;
};

void logToStderr(enum sd_log_level_t level, const char *text, void *) {
    rememberEngineLog(level, text);
    std::fputs(text, stderr);
}

} // namespace

// --serve-http: reads the key and the model roots, then serves until killed.
int serveHttp(int argc, char **argv) {
    std::string address, keyFile, models, cache, fetchHosts, fetchTestBase, blobDir, socketPath;
    bool exitOnStdinEof = false;
    long idleExitSeconds = 0;
    double cacheMaxGb = 0;
    double blobMaxGb = -1;
    int port = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--exit-on-stdin-eof") { // the one option with no value
            exitOnStdinEof = true;
            continue;
        }
        if (i + 1 >= argc) {
            std::fprintf(stderr, "fugue-helper: %s needs a value\n", flag.c_str());
            return 2;
        }
        const std::string value = argv[++i];
        if (flag == "--listen")
            address = value;
        else if (flag == "--port")
            port = std::atoi(value.c_str());
        else if (flag == "--key-file")
            keyFile = value;
        else if (flag == "--models")
            models = value;
        else if (flag == "--cache")
            cache = value;
        else if (flag == "--cache-max")
            cacheMaxGb = std::atof(value.c_str());
        else if (flag == "--fetch-hosts")
            fetchHosts = value;
        else if (flag == "--fetch-test-base")
            fetchTestBase = value;
        else if (flag == "--upload-dir")
            blobDir = value;
        else if (flag == "--upload-max")
            blobMaxGb = std::atof(value.c_str());
        else if (flag == "--socket")
            socketPath = value;
        else if (flag == "--idle-exit")
        {
            char *end = nullptr;
            errno = 0;
            idleExitSeconds = std::strtol(value.c_str(), &end, 10);
            if (value.empty() || *end != '\0' || errno != 0 || idleExitSeconds < 1 || idleExitSeconds > 31536000) {
                std::fprintf(stderr, "fugue-helper: --idle-exit needs a whole number of seconds from 1 to 31536000, not \"%s\"\n", value.c_str());
                return 2;
            }
        }
        else {
            std::fprintf(stderr, "fugue-helper: unknown option %s\n", flag.c_str());
            return 2;
        }
    }
    const bool onSocket = !socketPath.empty();
    const bool listenOk = onSocket ? address.empty() && port == 0 : !address.empty() && port > 0 && port <= 65535;
    if (!listenOk || keyFile.empty() || models.empty()) {
        std::fprintf(stderr, "usage: fugue-helper --serve-http --listen ADDR --port N --key-file FILE --models DIR[:DIR...] [--cache DIR [--cache-max GB] [--fetch-hosts HOST,...]] [--upload-dir DIR] [--upload-max GB] [--socket PATH in place of --listen and --port] [--exit-on-stdin-eof] [--idle-exit SECONDS]\n");
        return 2;
    }
    if (onSocket) {
        std::string why;
        if (!fugue_helper::checkSocketPath(socketPath, why)) {
            std::fprintf(stderr, "fugue-helper: %s\n", why.c_str());
            return 1;
        }
    }
    struct stat info {};
    if (stat(keyFile.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        std::fprintf(stderr, "fugue-helper: cannot read the key file %s\n", keyFile.c_str());
        return 1;
    }
    if (info.st_mode & (S_IRWXG | S_IRWXO)) {
        std::fprintf(stderr, "fugue-helper: the key file %s is readable by others; chmod 600 it\n", keyFile.c_str());
        return 1;
    }
    std::string key;
    {
        std::ifstream in(keyFile);
        std::getline(in, key);
    }
    const size_t first = key.find_first_not_of(" \t\r\n");
    key = first == std::string::npos ? "" : key.substr(first, key.find_last_not_of(" \t\r\n") - first + 1);
    if (key.empty()) {
        std::fprintf(stderr, "fugue-helper: the key file %s is empty\n", keyFile.c_str());
        return 1;
    }
    std::vector<fs::path> roots;
    for (size_t start = 0; start <= models.size();) {
        size_t end = models.find(':', start);
        if (end == std::string::npos)
            end = models.size();
        if (end > start)
            roots.emplace_back(models.substr(start, end - start));
        start = end + 1;
    }
    if (roots.empty()) {
        std::fprintf(stderr, "fugue-helper: --models names no folder\n");
        return 2;
    }
    if (cacheMaxGb < 0 || (cacheMaxGb > 0 && cache.empty())) {
        std::fprintf(stderr, "fugue-helper: --cache-max needs a --cache folder and a positive size in GB\n");
        return 2;
    }
    if (!cache.empty()) {
        // The cache removes its own files to make room: it must not be, hold or sit inside a folder of the person's models.
        if (const std::string why = fugue_helper::cacheOverlap(cache, roots); !why.empty()) {
            std::fprintf(stderr, "fugue-helper: %s\n", why.c_str());
            return 2;
        }
        for (size_t start = 0; start <= fetchHosts.size();) {
            size_t end = fetchHosts.find(',', start);
            if (end == std::string::npos)
                end = fetchHosts.size();
            const std::string host = fugue_helper::lowerCase(fetchHosts.substr(start, end - start));
            if (end > start && !fugue_helper::plausibleFetchHost(host)) {
                std::fprintf(stderr, "fugue-helper: --fetch-hosts \"%s\": a DNS name with a dot is needed (no IP address, port or single-label name)\n", host.c_str());
                return 2;
            }
            start = end + 1;
        }
        if (!fetchTestBase.empty()) {
            fugue_helper::SourceUrl base;
            if (!fugue_helper::parseSourceUrl(fetchTestBase + "/", base) || base.scheme != "http" || (base.host != "127.0.0.1" && base.host != "localhost")) {
                std::fprintf(stderr, "fugue-helper: --fetch-test-base must be http://127.0.0.1:PORT (a test option)\n");
                return 2;
            }
            std::fprintf(stderr, "fugue-helper: WARNING: --fetch-test-base is a TEST option: fetch takes sources from %s over plain http, not from the allow-list\n", fetchTestBase.c_str());
        }
        roots.emplace_back(cache); // fetched models are listed and found like a root's (fetch.h): the cache is the last one
    }
    if (blobMaxGb == 0 || (blobMaxGb < 0 && blobMaxGb != -1)) {
        std::fprintf(stderr, "fugue-helper: --upload-max needs a positive size in GB\n");
        return 2;
    }
    // Uploaded job inputs (upload.h): $XDG_CACHE_HOME or ~/.cache, a folder of its own (it removes its own files to make room).
    if (blobDir.empty()) {
        if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg)
            blobDir = (fs::path(xdg) / "fugue" / "helper-uploads").string();
        else if (const char *home = std::getenv("HOME"); home && *home)
            blobDir = (fs::path(home) / ".cache" / "fugue" / "helper-uploads").string();
    }
    if (!blobDir.empty())
        if (const std::string why = fugue_helper::cacheOverlap(blobDir, roots); !why.empty()) {
            std::fprintf(stderr, "fugue-helper: --upload-dir: %s\n", why.c_str());
            return 2;
        }
    std::signal(SIGPIPE, SIG_IGN); // a client or a source that hangs up mid-write is an error return, never a signal
    // Work dirs live in one private folder of this process, removed on SIGINT and SIGTERM.
    std::error_code ec;
    std::string base = (fs::temp_directory_path(ec) / "fugue-helper-XXXXXX").string();
    if (!mkdtemp(base.data())) {
        std::fprintf(stderr, "fugue-helper: cannot make a work folder under the temp folder\n");
        return 1;
    }
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    // The end of this process, from SIGINT, SIGTERM, a closed stdin or the idle exit: jobs die with it, the work folder and the socket go.
    const auto finish = [base, socketPath] {
        std::error_code ignored;
        fs::remove_all(base, ignored);
        if (!socketPath.empty())
            ::unlink(socketPath.c_str());
        std::_Exit(0);
    };
    std::thread([signals, finish]() mutable {
        int received = 0;
        sigwait(&signals, &received);
        finish();
    }).detach();
    // The hashes of the model files outlive the process (the work folder does not): $XDG_STATE_HOME or ~/.local/state.
    fs::path state;
    if (const char *xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg)
        state = xdg;
    else if (const char *home = std::getenv("HOME"); home && *home)
        state = fs::path(home) / ".local" / "state";
    Models index(roots, state.empty() ? fs::path() : state / "fugue" / "model-hashes.json");
    if (!cache.empty()) {
        index.setStageRoot(fs::path(cache) / ".staged"); // an ONNX graph and its weights from two folders are put together there
        samUnpackRoot() = fs::path(cache) / ".unpacked"; // a SAM 2.1 bundle's graphs are unpacked there
    }
    Server server(&index, base);
    fugue_helper::FetchConfig fetchConfig;
    if (!cache.empty()) {
        fetchConfig.cache = cache;
        fetchConfig.maxBytes = static_cast<uint64_t>(cacheMaxGb * 1e9);
        fetchConfig.testBase = fetchTestBase;
        for (size_t start = 0; start <= fetchHosts.size();) {
            size_t end = fetchHosts.find(',', start);
            if (end == std::string::npos)
                end = fetchHosts.size();
            if (end > start)
                fetchConfig.extraHosts.push_back(fugue_helper::lowerCase(fetchHosts.substr(start, end - start)));
            start = end + 1;
        }
    }
    fugue_helper::Fetcher fetcher(
        fetchConfig, [&index](const std::string &name, const std::string &sha) { return index.hasFileAt(name, sha); },
        [&index](const std::string &path, const std::string &sha) { index.remember(path, sha); }, [&server] { return server.busy(); });
    if (!cache.empty()) {
        index.onResolved([&fetcher](const std::string &path) { fetcher.touch(path); });
        if (!fetcher.enabled())
            std::fprintf(stderr, "fugue-helper: this build has no TLS, so --cache fetches nothing\n");
        server.setFetcher(&fetcher);
    }
    fugue_helper::BlobConfig blobConfig;
    blobConfig.dir = blobDir;
    if (blobMaxGb > 0)
        blobConfig.maxBytes = static_cast<uint64_t>(blobMaxGb * 1e9);
    fugue_helper::BlobStore blobs(blobConfig);
    fugue_helper::ModelUploads modelUploads(fetcher, blobConfig.chunkMost);
    if (blobs.enabled()) {
        server.setBlobs(&blobs);
        server.setModelUploads(&modelUploads);
        fetcher.setUploadsServed(true); // `models` says a model upload is taken only when its routes exist
    } else {
        std::fprintf(stderr, "fugue-helper: cannot use %s for uploads, so job inputs come inline only\n", blobDir.empty() ? "(no folder)" : blobDir.c_str());
    }
    if (idleExitSeconds > 0) {
        // Never freed: its thread looks at it (and at server and fetcher, which main's return would free) until the process ends.
        auto *idleExit = new fugue_helper::IdleExit(std::chrono::seconds(idleExitSeconds), [&server, &fetcher] { return server.busy() || fetcher.working(); });
        server.setIdleExit(idleExit);
        idleExit->start(std::chrono::milliseconds(std::min<long>(1000, idleExitSeconds * 250)), [finish, idleExitSeconds] {
            std::fprintf(stderr, "fugue-helper: idle for %ld seconds: exiting\n", idleExitSeconds);
            finish();
        });
    }
    if (exitOnStdinEof)
        fugue_helper::watchForEof(STDIN_FILENO, [finish] {
            std::fprintf(stderr, "fugue-helper: stdin closed: exiting\n");
            finish();
        });
    return server.serveHttp(address, port, key, socketPath);
}

// --inspect FILE...: one JSON line per file, from the header alone (no backend is made).
static int inspectFiles(int argc, char **argv) {
    for (int i = 2; i < argc; ++i) {
        char *text = sd_fugue_inspect_model(argv[i]);
        json line = text ? json::parse(text, nullptr, false) : json();
        sd_fugue_string_free(text);
        if (!line.is_object())
            line = {{"error", "no answer from the engine"}};
        line["path"] = argv[i];
        // A path need not be UTF-8: replaced bytes, not an exception. Each answer is flushed as it comes, so a crash
        // on a later file keeps the earlier ones.
        std::printf("%s\n", line.dump(-1, ' ', false, json::error_handler_t::replace).c_str());
        std::fflush(stdout);
    }
    return 0;
}

// --serve --socket PATH [--idle-exit SECONDS]: the provider protocol on a Unix socket (Server::serveSocket).
int serveOnSocket(int argc, char **argv) {
    fugue_helper::closeInheritedDescriptors(); // nothing of the call's parent stays open in a process that outlives it
    std::string socketPath;
    long idleExitSeconds = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string flag = argv[i];
        if (i + 1 >= argc) {
            std::fprintf(stderr, "fugue-helper: %s needs a value\n", flag.c_str());
            return 2;
        }
        const std::string value = argv[++i];
        if (flag == "--socket") {
            socketPath = value;
        } else if (flag == "--idle-exit") {
            char *end = nullptr;
            errno = 0;
            idleExitSeconds = std::strtol(value.c_str(), &end, 10);
            if (value.empty() || *end != '\0' || errno != 0 || idleExitSeconds < 1 || idleExitSeconds > 31536000) {
                std::fprintf(stderr, "fugue-helper: --idle-exit needs a whole number of seconds from 1 to 31536000, not \"%s\"\n", value.c_str());
                return 2;
            }
        } else {
            std::fprintf(stderr, "fugue-helper: unknown option %s\n", flag.c_str());
            return 2;
        }
    }
    if (socketPath.empty()) {
        std::fprintf(stderr, "usage: fugue-helper --serve --socket PATH [--idle-exit SECONDS]\n");
        return 2;
    }
    return Server().serveSocket(socketPath, idleExitSeconds);
}

int main(int argc, char **argv) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    fugue_helper::initTls(); // before any OpenSSL use (tls_trust.h: the portable build reads no openssl.cnf)
#endif
    if (argc >= 2 && std::string(argv[1]) == "--inspect") {
        sd_set_log_callback(logToStderr, nullptr);
        return inspectFiles(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "--serve-http") {
        sd_set_log_callback(logToStderr, nullptr);
        return serveHttp(argc, argv);
    }
    if (argc > 2 && std::string(argv[1]) == "--serve") {
        sd_set_log_callback(logToStderr, nullptr);
        return serveOnSocket(argc, argv);
    }
    if (argc != 2) {
        std::fprintf(stderr, "usage: fugue-helper <request.json> | --inspect FILE... | --serve [--socket PATH [--idle-exit SECONDS]] | --serve-http --listen ADDR --port N --key-file FILE --models DIR[:DIR...] [--cache DIR [--cache-max GB] [--fetch-hosts HOST,...]] [--upload-dir DIR] [--upload-max GB] [--socket PATH in place of --listen and --port] [--exit-on-stdin-eof] [--idle-exit SECONDS]\n");
        return 2;
    }
    sd_set_log_callback(logToStderr, nullptr);
    if (std::string(argv[1]) == "--serve")
        return Server().serve();
    json reply;
    {
        Contexts contexts; // freed before the reply, as one run's models always were
        reply = attempt([&] {
            std::ifstream in(argv[1]);
            if (!in)
                fail("input_invalid", std::string("cannot read ") + argv[1]);
            const json request = json::parse(in, nullptr, false);
            if (request.is_discarded() || !request.is_object())
                fail("input_invalid", std::string(argv[1]) + " is not a JSON object");
            return run(request, contexts);
        });
    }
    std::printf("%s\n", reply.dump().c_str());
    std::fflush(stdout);
    // End without the exit-time teardown (the models are freed already): NVIDIA's Vulkan
    // driver can crash in it, a shader-compiler thread still running at exit (seen with SDXL),
    // which would turn a finished run into a failed one.
    std::_Exit(reply.contains("error") ? 1 : 0);
}
