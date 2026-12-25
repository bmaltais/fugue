# fugue-helper

Fugue's fork of stable-diffusion.cpp at a pinned commit (upstream plus Fugue's changes as commits, [The fork](#the-fork)), so encode, sample and decode
run as separate calls ([spec 8.10](../docs/spec.md#810-gpu-memory-and-the-helper)).

| File | What it is |
| --- | --- |
| `CMakeLists.txt` | The pin: stable-diffusion.cpp, ggml and CUTLASS commits with their SHA-256 |
| the fork (`bmaltais/stable-diffusion.cpp`) | The engine itself is not in this repo: it is the fork's `fugue` branch ([The fork](#the-fork)). Its changes: `fugue.*` image and video options, the stage file format (`src/api/fugue_stages.h`), the stage runs (`src/api/fugue_stage.cpp`: the cut of a rendered program, the `fugue::` built-ins, the reader of a clip's YUV4MPEG2), one hook each in `generate_images` and `generate_video`, the opt-in soft-mask blend (see The seam), and `ref_image_args` (`resize_before_vae=false` keeps each edit reference at its own size; `generation_image.cpp`) |
| `src/main.cpp` | `fugue-helper <request.json>` (one operation, then exit) `fugue-helper --serve` (the provider protocol over stdio, for Fugue's `fugue-helper` provider; `--serve --socket PATH [--idle-exit SECONDS]` is the same protocol on a Unix socket for the command line's helper, [below](#the-command-lines-helper---serve---socket-847)) and `fugue-helper --serve-http` (the same over HTTP, for a paired host); the formats are at its top |
| `src/ops/` | The ops that run outside the engine, one file each (`reconstruct.cpp`, `removebg.cpp`, `segment.cpp`, `find.cpp`, `removeobject.cpp`, `depth.cpp`, `object3d.cpp`), their table (`registry.cpp`) and what they share (`op.h`, `onnx_support.h`): [Ops](#ops-srcops) |
| `smoke-http.sh` | `curl` checks of `--serve-http` that need no model |
| `fugue-helper.service` | A systemd user unit for a paired host |

## Inspect (`--inspect`, #703)

`fugue-helper --inspect FILE...` prints one JSON line per file and exits 0: `{"path", "recognised": true, "version",
"id", "is_dit", "video", "inpaint", "latent_channels", "vae_kind"}`, `{"path", "recognised": false}` (read, but no family the
pin knows) or `{"path", "error"}` (unreadable). It is the fork's `sd_fugue_inspect_model` (`src/api/fugue_inspect.cpp`): the
header only (`ModelLoader`, the detection a generation does), no backend and no GPU, so it answers in milliseconds. Over
`--serve` and `--serve-http` nothing changes. The call needs the fork commit that adds it; the pin moves with it.
Fugue runs it on the local helper (`engine/model_inspect.*`, spec 2.5): one process for a batch of up to 40 files, a minute at most,
off the window's thread, the answers kept by path, size and modification time in `<cache>/model-inspect.json` and dropped when the
helper binary changes. Only diffusion models and checkpoints are asked about: a CLIP-L text encoder is named as a diffusion version.


## The command line's helper (`--serve --socket`, #847)

A `fugue` command-line call is a process of its own, so a helper it started as its child ended with it and the next call loaded every model
again. In a command-line process Fugue therefore starts the helper detached,

    fugue-helper-cuda --serve --socket $XDG_RUNTIME_DIR/fugue-helper/<backend>-<16 hex>.sock --idle-exit <idle_timeout_s>

and the next call finds it by the socket ([spec 8.10](../docs/spec.md#810-gpu-memory-and-the-helper), `src/engine/shared_helper.h`). The
protocol is `--serve`'s, line for line (above): the same jobs, the files in the job's `output_dir`, the stats with `held_vram_mb`, the step
previews; it is not `--serve-http`'s (no handles, no uploads, no keys: the socket is 0600 in a folder that is the user's own and mode 0700, which
the helper checks, as for `--serve-http --socket`, and refuses to start in otherwise). What differs from `--serve`:

- **One client at a time.** The helper runs one job at a time, so it serves one connection at a time; one that connects meanwhile waits in the
  backlog. A client that hangs up has its queued jobs dropped and its running job told to stop (as `cancel`), its finished ones forgotten; the
  loaded models stay for the next client.
- **It ends itself.** `--idle-exit SECONDS` (1 to 31536000, the same flag and rule as `--serve-http`'s: no client and no job for that long), on
  SIGINT or SIGTERM, or on `shutdown`; it removes the socket each time, if the file is still the one it bound (same device and inode). It also
  ends, with a line on stderr, when a job its client left (told to stop) is still running 30 s later: a job that does not stop would keep it busy
  for ever and every later call would queue behind it. A killed helper leaves the file: the starter removes a socket nobody listens on, and
  only when it can take the helper's lifetime lock. Without `--idle-exit` it never ends by itself.
- **It owns its socket by a lock.** It holds an exclusive `flock` on `PATH.live` (taken before it binds, never closed, gone with its process).
  A second helper on a path whose lock is held says "another helper serves ..." and exits 1 without touching anything; the starter removes a
  stale socket file only after taking that lock itself, so a live helper that is slow to listen keeps its socket.
- **It keeps nothing its parent left open.** At its start it closes every descriptor but the standard three (`closeInheritedDescriptors`): it was
  started by a call whose parent may hold a lock (`flock FILE fugue canvas act ...`) or a pipe (`$(fugue ...)`), and it serves for minutes after
  that call. Without this the script's lock stayed taken for the helper's whole idle timeout (met on 2026-12-02 with the check's own `flock`).
- **Its log is kept short.** Its stderr is a file in the runtime folder (tmpfs); every 5 s it cuts the file to its last 256 KB when it has
  passed 1 MB (`capLogFile` in `serve_flags.h`; a stderr that is not a regular file is left alone).
- **`shutdown`** ends the helper and not just the conversation (it is the one client).
- It prints `fugue-helper: serving unix:<path>` on stderr once it listens, and says why on stderr and exits 1 when it cannot (a folder that is
  not private, a path that exists). A helper from before this option prints its usage and exits 2: the starter sees that and goes on with a helper
  of its own.

The real binary's lock, socket ownership and end are checked by `test/flags_smoke.sh` (ctest `serve-flags-binary`) and the log cut by
`test/serve_flags_test.cpp`. No kept test runs a job that does not stop (it needs a GPU and 30 s); the 30 s end (`Server::serveSocket`, which reuses
`IdleExit`, tested with a clock) was checked by hand on the RTX 3090 over the socket (2026-12-02, #847): an `image.upscale` of one 2048 px picture, which
has no cancel hook inside, whose client hung up, ended the helper 30.3 s later, with its socket removed and its lock free; a call killed in the middle of
a sampling (a job that does stop) left the helper up, and the next call used it.

`tests/helper_support/fake_fugue_helper.cpp` has the same mode for the tests (`tests/engine/test_shared_helper.cpp`,
`tests/cli/test_cli_shared_helper.cpp`).

## Failures say why (#542)

The engine reports a component that cannot be built as "cannot load component from '<file>'" and logs the reason (a
missing tokenizer, a tensor that is not there) as an error line. `helper/src/engine_error.h` keeps the last error line of
the log (`logToStderr`) and `lastError()` appends it to such a message once: "... (the engine said: ...)". The engine reads
MOSS Image's Qwen3.5 tokenizer from the context option `tokenizer` (a file; over `--serve-http` a handle {name, sha256}, resolved in
the host's `tokenizers` folder). Fugue sends the catalog's handle itself for a model that reads it (Load Models has no
Tokenizer input, #544); a host that lacks the file answers with the engine's "pass --tokenizer FILE" reason, which Fugue shows as
a `model_missing` naming the host's tokenizers folder.

## Restore (`image.restore`, SeedVR2)

The pinned stable-diffusion.cpp has no `vid_upscale` call: SeedVR2 runs through DGL (`docs/models/seedvr2.md`
there). `fugue-helper` builds a DGL program for the `restore` op (`restoreScript` in `main.cpp`) from the request's
two model paths, `tile_size`, `overlap` and `seed`, and runs it with `sd_dgl_run` on a context made for the job
(`sd_dgl_ctx_create_once`), the picture as the one tensor input. No patch to the engine is needed. It is the
upstream script for one frame with the two additions the ComfyUI workflow has: the VAE encodes and decodes in tiles
(`tiling(tile_size_w, tile_size_h, target_overlap)`: pixels, and the overlap as a share of the tile, at most 0.5) and the
size has no scaling step (the caller resizes first). When the pin moves, re-run a restore and re-read that script and
`seedvr2::positive_embedding`: a checkpoint without `positive_conditioning` (the GGUF and numz fp8 files) is not
recognised by the engine.

`helper/src/restore.h` holds what needs no engine (the program, the size and tiling limits, the tensor-name checks, the
progress bar); `tests/engine/test_helper_restore.cpp` tests it in the app's suite, and `helper/test/restore_test.cpp` feeds the
program to `sd_dgl_check` (`cmake --build build-helper-<backend> --target fugue-helper-restore-test && ctest --test-dir build-helper-<backend>`;
CI runs it). A cancel reaches a running restore through `sd_dgl_ctx_cancel`.

## Reconstruct (`image.reconstruct`, VGGT)

One photo to a point cloud and its camera for the 3D View node: VGGT-1B as akretz's ONNX export
(`vggt_fp16.onnx` and its weights `vggt_fp16.onnx_data` beside it; CC-BY-NC-4.0) through ONNX Runtime's C++ API. No Python.
The request, the PLY it writes and the refusals are in [spec 8.1](../docs/spec.md#81-capabilities).

- **Build:** `FUGUE_HELPER_ONNXRUNTIME` (on by default) uses ONNX Runtime's headers when CMake finds them (`onnxruntime_cxx_api.h`;
  on Arch any of `onnxruntime-cuda`, `onnxruntime-cpu`, `onnxruntime-opt-rocm`). Only the headers: the helper links nothing of ONNX
  Runtime (`ORT_API_MANUAL_INIT`) and opens `libonnxruntime.so.1` itself on the first reconstruct or `describe` (dlopen; first
  `$FUGUE_ONNXRUNTIME`, then beside the binary, then in its `lib/`, then the system's). A host without the library runs everything else, and its
  `describe` neither lists `image.reconstruct` nor gives `build.onnxruntime`. The library must be at least the headers' version.
- **Device:** `auto` takes ONNX Runtime's CUDA provider when the library has it and it starts, else the processor; `cuda` refuses
  instead of falling back. The session lives for one job: the card is free for the next model. Arch's `onnxruntime-cuda` 1.29.0-3
  leaves `libcudnn.so.9` out of its CUDA provider's needed libraries, so the helper loads cuDNN globally before it starts the provider.
- **Time:** a job is about 15 s on the 3090 with Arch's 1.29, nearly all of it the session (the run is 0.2 to 0.7 s); the same
  helper on ONNX Runtime 1.32 (`FUGUE_ONNXRUNTIME=<the pip wheel's libonnxruntime.so.1.32.0>`) makes it in 2.6 s. Numbers: spec 8.1.
- **What is not shared with the engine:** the CUDA provider has its own CUDA runtime and cuDNN; both run in the same process on
  the same device. The helper frees its own models first when the card has less than twice the weights free.
- `src/reconstruct.h` holds the parts with no ONNX Runtime (the Pillow-exact resize, the camera, the points, the PLY, the reading
  of the `.onnx` protobuf); `test/reconstruct_test.cpp` tests them (`cmake --build build-helper-<backend> --target
  fugue-helper-reconstruct-test && ctest --test-dir build-helper-<backend> -R reconstruct`; CI runs it).
- **Packaging** ([docs/helper.md](../docs/helper.md#onnx-runtime-the-onnx-ops)): the Arch package built from source builds with `onnxruntime` in
  `makedepends_x86_64` (any variant: headers only); `fugue` suggests `fugue-helper-cuda` for an NVIDIA card (the CUDA tarball in
  `/usr/lib/fugue/cuda`, with its own ONNX Runtime CUDA), and the source-built CUDA helper package suggests `onnxruntime-cuda`; Arch Linux ARM
  has no onnxruntime, so the aarch64 package's helper has no reconstruct. `bin/package-helper` builds every tarball (x86_64 and aarch64)
  against ONNX Runtime 1.32.0's headers from Microsoft's NuGet package (pinned by sha256 in `helper/onnxruntime.pins`, the one list of
  these downloads). The CUDA tarballs carry its GPU build in `lib/` with cuRAND, NVRTC and cuDNN 9, so reconstruct runs on the card out
  of the box (2.6 s on a 3090); `fugue pair --build` fetches the same files from the same list on the host and builds against the same
  headers, so a helper built there has the same `lib/` (spec 8.7). The Vulkan and CPU tarballs carry its CPU build (50 to 90 s a
  photo on a 12-thread Ryzen 5 5600X with 1.26). A tarball's helper loads 1.32 or newer (the headers' C API version); the Arch
  packages built from source load Arch's 1.29 or newer.

## Remove Background (`image.removebg`, BiRefNet)

A picture to the mask of its subject (a gray PNG of its size, spec 8.1), through the same ONNX Runtime as reconstruct, on the processor or
CUDA (listed in `describe` wherever the library opens). The request: `{"op": "removebg", "image": IN, "output": OUT, "context":
{"model_path"}, "params": {"device", "invert", "threshold"}}`; the capability over `--serve` is `image.removebg`, its output `mask.png`.
It is the pattern for the next ONNX image ops (segmentation, depth, inpainting): a pure header with the pre- and post-processing and
the graph check, the session's run in `src/onnx_image.h`, and the op in `src/ops/removebg.cpp` that checks the request, opens the session
(`openOnnxSession`) and writes the file.

- `src/birefnet.h` holds the parts with no ONNX Runtime (the input from a picture, the mask from the logits, the graph check);
  `test/birefnet_test.cpp` tests them against the Remove Background pack's Python (Pillow 13 and NumPy values copied in)
  (`cmake --build build-helper-<backend> --target fugue-helper-birefnet-test && ctest --test-dir build-helper-<backend> -R birefnet`).
- `test/onnx_image_test.cpp` runs one CPU session of ONNX Runtime on a tiny stand-in graph (`test/fixtures/tiny-birefnet.onnx`, made by
  the pack's `tests/make_fixture.py`) through `src/onnx_image.h`; it exists only where the library and its headers are found (target
  `fugue-helper-onnx-image-test`, test `onnx-image`).
- `src/pil_resize.h` gained Pillow's bilinear filter, on bytes and on one plane of floats.

## Select Subject (`image.segment`, SAM 2.1)

A picture and prompts to the mask of the object they name (a gray PNG of the picture's size, spec 8.1), through the same ONNX Runtime. The
request: `{"op": "segment", "image": IN, "output": OUT, "context": {"model_path"}, "params": {"positive", "negative", "box", "device",
"invert", "soft"}}`; the capability over `--serve` is `image.segment`, its output `mask.png`. `positive` and `negative` are points, one
`x y` a line, `box` is `x1 y1 x2 y2` a line (several lines, several objects, one mask), all in the picture's pixels; the model is the
`.zip` bundle of SAM 2.1's encoder and decoder graphs. The second ONNX image op: the same pattern as Remove Background, with two parts of its own.

- The bundle is unpacked once (`src/sam_zip.h`, under `<cache>/.unpacked`, else `~/.cache/fugue-helper/unpacked`) with the zip reader the
  engine vendors (miniz): two entries by suffix, written under fixed names, a size cap, no path from the archive used. `test/sam_test.cpp`
  makes archives with the same library (a bomb, a `..` name, a missing decoder).
- The embeddings of the last two pictures are kept in the process (`SamEmbeddingCache` in `src/sam.h`, keyed by the bundle and the picture's
  SHA-256, 128 MB at most), so another click on the same picture opens only the small decoder. It is per process: a one-shot
  `fugue-helper request.json` keeps nothing, `--serve` and `--serve-http` do.
- `src/sam.h` holds the parts with no ONNX Runtime (prompts, the choice among the decoder's masks, the mask, the graph checks);
  `test/sam_test.cpp` tests them against the Segment pack's Python (Pillow 13 and NumPy values copied in)
  (`cmake --build build-helper-<backend> --target fugue-helper-sam-test && ctest --test-dir build-helper-<backend> -R sam`).
  `src/sam_run.h` holds the two session runs. No stand-in graph runs in CI: the pack has none, and the real bundle is 117 MB.

## Find by Text (`image.find`, GroundingDINO)

A picture and words to the boxes of what the words name, through the same ONNX Runtime. The request: `{"op": "find", "image": IN, "output":
OUT, "context": {"model_path"}, "params": {"query", "threshold", "max_results", "device"}}`; the capability over `--serve` is `image.find`,
its outputs `boxes.txt` (one `x1 y1 x2 y2` line a match, whole pixels, best first: Segment's Box input) and `matches.json` (each match's
box, score and phrase, which the app draws its preview from). The query is cut into phrases at periods, commas, semicolons and line
breaks, one run of the model each (at most 32); the matches are merged best first. The third ONNX image op, with the text side of its own.

- `src/wordpiece.h` is BERT's uncased WordPiece tokenizer, the Find by Text pack's Python in C++. The vocabulary is `src/data/bert-base-uncased-vocab.txt`
  (the pack's `vocab.txt`, Apache-2.0), compiled into the binary by CMake (`src/data/bert_vocab_data.cpp.in`), so a host needs no file beside
  it. What `unicodedata` does beyond ASCII is in `src/wordpiece_tables.h`, generated by `src/data/gen_wordpiece_tables.py` (Unicode 16.0).
- `src/dino.h` holds the parts with no ONNX Runtime (the query's phrases, the model's text, the picture's input, the boxes from the logits,
  the merge, the graph check); `test/dino_test.cpp` tests them against the pack's Python (the expected values in `test/dino_reference.h`, made by
  `test/gen_dino_reference.py`, which runs the pack's `find_by_text.py` itself)
  (`cmake --build build-helper-<backend> --target fugue-helper-dino-test && ctest --test-dir build-helper-<backend> -R dino`).
  `src/dino_run.h` holds the run.
- `test/onnx_dino_test.cpp` runs one CPU session on the pack's stand-in graph (`test/fixtures/tiny-dino.onnx`, made by the pack's
  `tests/make_dino_fixture.py`) through `src/dino_run.h`; it exists only where the library and its headers are found (target
  `fugue-helper-onnx-dino-test`, test `onnx-dino`).

## Remove Object (`image.removeobject`, LaMa)

A picture and a mask to the picture with the masked part filled from what surrounds it, through the same ONNX Runtime, on the processor or CUDA.
The request: `{"op": "removeobject", "image": IN, "mask": IN, "output": OUT, "context": {"model_path"}, "params": {"device"}}`; the capability over
`--serve` is `image.removeobject`, its output `image.png` (the picture's size and alpha; only the masked pixels change, softly where the mask is).
The fourth ONNX image op, with two inputs: the op is `src/ops/removeobject.cpp`.

- `src/lama.h` holds the parts with no ONNX Runtime (the graph check, the mirrored square, the two inputs, the mix); `test/lama_test.cpp` tests them
  against the LaMa Fill pack's Python (`test/lama_depth_reference.h`, made by `test/gen_lama_depth_reference.py`, which runs the pack's `lama_fill.py`
  itself) (`cmake --build build-helper-<backend> --target fugue-helper-lama-test && ctest --test-dir build-helper-<backend> -R lama`).
  `src/lama_run.h` holds the run.
- `test/onnx_lama_depth_test.cpp` runs one CPU session of each of this op and Depth's on the packs' stand-in graphs (`test/fixtures/tiny-lama.onnx`,
  `tiny-depth.onnx`, made by the packs' `tests/make_fixture.py`); it exists only where the library and its headers are found (target
  `fugue-helper-onnx-lama-depth-test`, test `onnx-lama-depth`).
- `src/pil_resize.h` gained Pillow's bilinear filter on one 8-bit plane (the mask).

## Depth Estimate (`image.depth`, Depth Anything V2)

A picture to its depth picture (gray, 3 channels, near light, the picture's size). The request: `{"op": "depth", "image": IN, "output": OUT,
"context": {"model_path"}, "params": {"device", "resolution"}}`; the capability over `--serve` is `image.depth`, its output `depth.png`. The op is
`src/ops/depth.cpp`; `src/depth.h` holds the size the picture is looked at (the shorter side `resolution`, 224 to 2048, both sides a multiple of 14),
the graph check and the picture from the model's plane; the input is `birefnetInput` (the same as the pack's). `test/depth_test.cpp` tests them against
the Depth pack's Python (the same reference header as LaMa's) (`--target fugue-helper-depth-test`, `-R depth`).

## Object to 3D (`image.object3d`, TripoSplat)

A cut-out of one object (a PNG with alpha) to a Gaussian splat PLY with the predicted camera in its header (spec 8.1 and 14.7),
through the same ONNX Runtime as reconstruct, CUDA only (listed in `describe` where the library has its CUDA provider and the NVIDIA driver shows a device; the CUDA
tarballs carry it, the Vulkan and CPU tarballs' CPU library has none). The request: `{"op": "object3d", "image": IN, "output": OUT, "context": {"dinov3_path",
"vae_path", "flow_path", "octree_path", "gs_path"}, "params": {"seed", "steps", "guidance", "gaussians"}}`; the capability over
`--serve` is `image.object3d`, its output `splat.ply`. No background removal. One session at a time.

- `src/object3d.h` holds the parts with no ONNX Runtime (the preprocessing to Pillow's bytes, the seeded draws, the sampler,
  the octree, the splat's frame and camera, the `.onnx` checks); `test/object3d_test.cpp` tests them (`cmake --build
  build-helper-<backend> --target fugue-helper-object3d-test && ctest --test-dir build-helper-<backend> -R object3d`; CI runs it).
- `src/pil_resize.h` (Pillow's resampler) and `src/onnx_file.h` (the graph read from the protobuf) are shared with reconstruct.
- The splat is written by the app's `src/engine/splat_file.cpp`, compiled into the helper.
- Not done here: the framing refit and pose search against the matte, the catalog entries and the node (#952).

## Ops (`src/ops/`)

An op that runs outside the engine (reconstruct, removebg, segment, find, removeobject, depth, object3d; later ones) is one file in `src/ops/` and
one entry in a table, so `main.cpp` keeps the server, the command line, stdio and HTTP and knows no op by name. The ops that run on the engine
itself (`encode`, `sample`, `decode`, `vae_encode`, `generate`, `upscale`, `restore`) stay in `main.cpp`: they share its contexts, its
engine-error plumbing and its stage files, and none is a unit apart.

- `ops/op.h`: `OpSpec` (the request's `op`, the capability `describe` lists, the file the job writes, what it `needs` (nothing, ONNX Runtime,
  ONNX Runtime with CUDA), the names of its outputs and their format over HTTP, the folders its context keys look in, the extra context keys a
  remote client may set, the folders whose `.zip` bundles are models, and `run`), with `fail`, `required`, `Hooks` (progress, cancelled, the
  stop of a run) and `ModelRoom` (`makeRoom`, `dropAll`: the engine's loaded models give way to the op's session).
- `ops/onnx_support.h`: the ONNX Runtime opened at run time, `openOnnxSession`, `checkModelFile`, `StopScope`; compiled only with
  `FUGUE_HELPER_ONNX`, an op file compiles either way and says "built without ONNX Runtime" at run time.
- `ops/registry.cpp`: the table, explicit and in the order `describe` lists the capabilities, not self-registering objects (a registrar in an
  object nothing references is dropped by the linker, and the op would be missing without an error). `opAvailable` decides what `describe` offers.

`main.cpp` reads the table for the capability list, the capability-to-op map and each op's output file (`submit`), the `model_path` (and other
key) folders and bundle folders (`models`, handle resolution), the allowed context keys and the output formats. **A new op is one file in
`src/ops/` that defines `const OpSpec &<name>Op()`, a declaration and a line in `registry.cpp`, and its file name in `helper/CMakeLists.txt`'s
`add_executable(fugue-helper ...)`.** Its pure parts stay in a header beside `main.cpp` with its own test target (as `birefnet.h`).

## The seam

Since upstream's Diffusion Graph Language (6cd0ef1) a generation is a DGL program: C++ renders one from
`src/api/templates/*.dgl` for the model family and runs its statements in source order. The fork leaves
the rendering alone and cuts the rendered program (`src/api/fugue_stage.cpp`, reached only by a request
with a `fugue.*` option or the noise-level reading of strength):

1. A value the stage reads from a file has its statement replaced by a `fugue::` built-in.
2. The program returns what the stage writes.
3. Only the statements that result needs are kept (a backward slice over DGL's own parser), so an encode
   loads no diffusion model and a decode no text encoder.

| Stage | Replaced | Returned |
| --- | --- | --- |
| `vae_encode` | nothing (a clip: `base`) | `image_base`, or `base` for a pixel-space model; a clip's latent |
| `encode` | nothing | `positive`, `negative`, `unconditional_text` when the program has it |
| `sample` | `positive`, `negative`, `unconditional_text`; `image_base` or `base` from `init_latent` | the program's result latent |
| `decode` | the result latent | the program's own return |

MiniMax H3 video goes through the same cut. Its latent is one tensor that packs the sound in with the picture
(`pack_av(video, audio * audio_scale)`, `audio_scale` the flow shift over 3), so the decode must unpack with the
sample's shift: the sample's latent file carries it as the meta `audio_scale`, the decode rewrites the `sound_latent`
binding's `audio_scale` to that value, and a file without it is refused. An H3 clip is not redrawn from a start latent
(`init_video` and `init_latent_in` are refused: the clip goes in as a reference video, `ref_video` and
`ref_video_audio`, which encode and sample both read). The decode writes `video.y4m` and, when the clip has sound,
`audio.wav` (`src/media_file.h` reads and writes both files).

These names, with `sigmas`, `full_sigmas`, `pos`, `mask_pixels`, `split` and the `latent` field of the
`return`, are the contract with the templates. A name that is gone is an error naming it, not a wrong
picture. A start latent with no picture binds a blank `init_image`, so the template takes its image-to-image
flow, and the cut drops the blank with the encode it would go through.

## Build

```sh
bin/build-helper cuda      # or vulkan, cpu; into build-helper-<backend>/
FUGUE_HELPER_PORTABLE=1 bin/build-helper cuda   # the package's portable CUDA settings
```

CUDA builds for this machine's GPUs by default (`nvidia-smi`'s compute capabilities, `GGML_NATIVE=ON`), so
every worktree hashes the same flags and ccache shares their objects; a portable build compiles each kernel for
five architectures and shares nothing with a local one (a worktree's engine build once took 40 minutes for that,
2026-11-25). The package and `bin/package-helper` ask for portable.

A cold CUDA build takes about 15 minutes; ccache makes later ones short, also in another worktree: `bin/build-helper` sets `CCACHE_BASEDIR` to the folder holding the worktrees, and configure with `NVCC_CCBIN` set (it changes the CUDA include dirs CMake records, so a hand-run `cmake` configure hashes differently). Check a miss with `CCACHE_DEBUG=1 CCACHE_DEBUGDIR=<dir>` on one `.cu` object (`make acc.cu.o` in its build subfolder). The package builds the
Vulkan helper into `fugue` and the CUDA one into `fugue-helper-cuda` (`packaging/PKGBUILD`).

### Portable tarballs (x86_64: AppImage and non-Arch hosts)

`bin/package-helper --container cuda|vulkan|cpu` builds `fugue-helper-<backend>-x86_64-linux.tar.zst` in an Ubuntu 22.04
container (the CUDA one in NVIDIA's `13.0.3-devel-ubuntu22.04` image; CUDA 13.0, so the host needs NVIDIA driver 580 or newer) with the portable settings, bundles the CUDA runtime
libraries, and checks the glibc floor and the links; `.github/workflows/helper-tarballs.yml` runs it for a `v*` tag. What is inside, the
GPU architectures and the CUDA licence: [docs/helper.md](../docs/helper.md). OpenSSL is linked into the binary (Ubuntu 22.04's `libssl.a`), so a tarball starts on a host with OpenSSL 3, OpenSSL 4 (Fedora 45) or none; `fetch` trusts the host's CA bundle, which it looks for itself (`src/tls_trust.h`): the host needs `ca-certificates`.

### aarch64 CUDA asset (a DGX Spark)

The Arch package cannot serve a paired host that runs Ubuntu on aarch64 (CUDA 13, sm_121). A release
carries `fugue-helper-cuda-aarch64-linux.tar.zst` for it: the binary (it links the host's CUDA
runtime and cuBLAS dynamically; unsigned), `fugue-helper.service`, and ONNX Runtime's aarch64 GPU build with cuRAND, NVRTC and cuDNN 9 in
`lib/` for the ONNX ops (the helper looks in its `lib/`; `fugue pair` moves `lib/` with the binary), with its line in `SHA256SUMS`.
`helper-tarballs.yml` builds it on an arm runner (`build-aarch64`) for each `v*` tag and for the rolling `helper-main`
pre-release (each push to main that changes the helper; [docs/release.md](../docs/release.md)), beside the x86_64 tarballs; the
aarch64 Arch package (`package.yml`'s `package-aarch64`) holds the Vulkan helper. By hand, on the host,
from a checkout of the tag, with the same script (portable settings: no `-march=native`; sm_121 code plus PTX):

```sh
git clone --branch vX https://github.com/bmaltais/fugue && cd fugue
bin/package-helper cuda dist             # about 40 minutes cold, ccache after; writes dist/ (the outdir argument)
(cd dist && sha256sum fugue-helper-cuda-aarch64-linux.tar.zst > fugue-helper-cuda-aarch64-linux.tar.zst.sha256)
gh release upload vX dist/fugue-helper-cuda-aarch64-linux.tar.zst dist/fugue-helper-cuda-aarch64-linux.tar.zst.sha256 --clobber
```

Do not upload a `SHA256SUMS`: `release-sums.yml` builds and signs it from each asset's `.sha256` file ([docs/release.md](../docs/release.md);
rerun it on the tag by hand after a manual upload). Without the `dist` argument the script writes to
`~/.cache/fugue-package-helper/dist`, shared by every worktree; runs at once wait for each other (a lock in that folder). On the host:
unpack, put the binary at `~/.local/lib/fugue/fugue-helper-cuda`, and follow the paired-host steps below.

`FUGUE_SDCPP_SOURCE=<a clone of the fork>` builds that folder instead of the pinned tarball
(`-DFETCHCONTENT_SOURCE_DIR_SDCPP`): see [Changing the engine](#changing-the-engine).

## Paired host (`--serve-http`)

The same operations over HTTP, run on a host such as the DGX Spark and reached at its tailnet
address (spec 8.8, `http` transport; the host runs it, Fugue does not start it):

```sh
fugue-helper-cuda --serve-http --listen 100.x.y.z --port 8765 --key-file ~/.config/fugue/helper.key \
                  --models ~/models:~/ComfyUI/models
```

`fugue-helper.service` is a systemd user unit for it. The key is the first line of the key file,
trimmed; the helper refuses to start with no key file, an empty one, or one that group or others can
read (mode 0600). Bind to the tailnet address, not `0.0.0.0`. The key travels in clear over `http`: use it only inside a tunnel such as the tailnet. Anyone who has the key can make the host read any file under its `--models` folders by name (a hash check tells whether a file equals a given one) and use its disk and memory for what they send; keep the key as secret as a password. Paths are checked with symlinks resolved: a link under a models folder that points outside it is refused (by path and by handle), so link no model out of the folders. A request's `context` may carry only the model files (`model_path`, `diffusion_model_path`, `high_noise_diffusion_model_path`, `vae_path`, `taesd_path`, `llm_path`, `clip_l_path`, `clip_g_path`, `clip_vision_path`, `t5xxl_path`, `controlnet_path`, `tokenizer`) and `sage_attn`; any other key is refused with 400. `helper/smoke-http.sh <binary>` checks
auth, `describe` and the error paths with `curl`.

Every request carries `Authorization: Bearer <key>`, else 401. JSON bodies up to 512 MB. Errors are
`{"error": {"code", "message"}}`, HTTP 400 (`input_invalid`, `model_missing`), 401, 404 (no such job
or file) or 500 (`out_of_memory`, `helper_failed`).

A failed device allocation inside stable-diffusion.cpp (`cudaMalloc failed: out of memory`) is not returned as an
error: the library asserts and the helper aborts (seen with two helpers on one 24 GB card, #130). Fugue types a helper
that died with such a line last in its log as `out_of_memory` (`HelperProvider::finished`); the helper itself cannot.

| Request | Reply |
| --- | --- |
| `POST /fugue/v1/describe` `{}` | `{"protocol": 1, "engine": "sdcpp", "shares_filesystem": false, "backend", "capabilities", "free_memory_bytes", "host", "build", "gpu"?, "gpu_memory"?, "pod"?}`; free memory is `MemAvailable`, and `gpu_memory` is the first GPU's own `{"total_bytes", "held_bytes", "free_bytes"?}` (`ggml_backend_dev_memory`; on the GB10 the shared memory's): no `gpu_memory` before the first job, as reading the device then would make a CUDA context of its own; once a job ran, `free_bytes` is read at the request. `held_bytes` is what the helper's own loaded models take: the free memory before each job less after it, added up, and 0 when no model is loaded (`src/peak_memory.h`). `free_bytes` is left out when the device does not tell it (Vulkan without `VK_EXT_memory_budget`). Fugue compares a workflow's memory estimate with free plus held, at most the total (#602). `build` is `{"helper": <the app's version>, "fork", "ggml", "cutlass" (null off CUDA), "backend", "onnxruntime", "onnxruntime_cuda"}`: the commits of the engine fork, ggml and cutlass this binary was built from, the pins at the top of `helper/CMakeLists.txt` (`"fork": "local"` when built from an engine clone, `FUGUE_SDCPP_SOURCE` or a `FETCHCONTENT_SOURCE_DIR_SDCPP` that is a git checkout, which no app matches); the ONNX Runtime version that opened (or null); and whether `libonnxruntime_providers_cuda.so` is the helper's own (in its `lib/` or beside it, as the CUDA tarball has it), which Fugue reads to offer an older CUDA helper, one without the field, an update. Fugue compares `fork` and `ggml` with the pins it was built with, and names the engine in its cache keys as `sdcpp-<first 7 of fork>@<host>`. `gpu` is the name the first GPU reports (`ggml_backend_dev_description`); `pod` is true when `RUNPOD_POD_ID` is set, and then Fugue names the machine by its GPU, `runpod/<gpu>`, because a pod's host name is a random container id |
| `POST /fugue/v1/models` `{"hash"?: true, "names"?: [...]}` (#735) | `{"models": [{"name", "size", "sha256" or null, "folder", "family" or null, "root"}], "truncated", "unhashed", "hashing", "hash_started"}`: every regular file under the `--models` roots, `name` relative to its root with `/`, `root` that root as an absolute path (the model library opens the file's folder over sftp with it; a helper built before it sends none), never a file that is not inside a root once symlinks are resolved (the check of `inside()`), at most 4000 (`truncated`). `sha256` only from the remembered hashes (`model-hashes.json`); `hash: true` queues up to 8 files for the helper's one worker thread (only the ones in `names` when given, else the first without a hash; queue of 16, no duplicates, `busy: true` when full) and `hashing` counts the files still queued: ask again for the hashes. `rescan: true` walks the roots again (the walk is kept 30 s). Only files with a model extension (`.safetensors .gguf .ckpt .pt .pt2 .pth .bin .sft .pkl`, ONNX's `.onnx .onnx.data .onnx_data`, and `.json` under `tokenizers/`) are listed, the first root wins for a repeated name, and a linked folder that leaves a root is not entered. `family` is the engine's name for a diffusion model or checkpoint (`diffusion_models/`, `unet/`, `checkpoints/`), read from the header (read by the worker, never on a request's thread, and only while no job runs). Read-only; `describe` lists `"operations": ["models"]`. A helper built before it answers 404 `not_found`, which Fugue reads as "models unknown" |
| `POST /fugue/v1/submit` `{"capability", "params", "inputs"}` | `{"job"}`; no `output_dir`, each job has a private work dir |
| `POST /fugue/v1/status`, `/cancel` `{"job"}` | as over stdio |
| `POST /fugue/v1/result` `{"job"}` | `{"outputs": {NAME: {"file": i, "format": "png\|conditioning\|latent\|y4m\|ply", "size"} or a list}, "used", "stats"?}`; `stats` is `{"peak_vram_mb", "held_vram_mb", "seconds"}`, each when it can be told (`seconds`: the job's own time, from its start on the worker to its end, for the run time estimate of a job sent before its node began): the device memory the job held at its peak (what was free while the helper last held no model, less the least free while the job ran, sampled every 50 ms; the runtime's own context is not in it, another program's use during the job moves it), and what the helper's loaded models took when it ended (`src/peak_memory.h`) |
| `GET /fugue/v1/result/<job>/<i>` | the bytes of output file `i`, `application/octet-stream` |
| `GET /fugue/v1/preview/<job>` | the newest sampling frame of the job, a PNG (`image/png`); 404 when the job has none. The `status` of a job that has written frames carries `"preview_seq"`, their count: Fugue asks for the frame only when it grew ([Step previews](#step-previews-latentsample)) |
| `POST /fugue/v1/shutdown` `{}` | `{}`; does nothing |
| `POST /fugue/v1/upload_begin`, `upload_chunk`, `upload_status`, `upload_end`, `upload_cancel` | the chunked upload of large inputs: [Uploads](#uploads-735) |

Jobs run one at a time, in order. A finished job's files are kept for an hour or until 20 newer
jobs have finished (and while a queued job still has to read one of them: [Linked jobs](#linked-jobs-735-step-3)).

- **Inputs** are `{"data": base64, "format": "png|conditioning|latent"}` (or a list), written into the
  job's work dir, or `{"blob": sha256, "format"}`, a file sent before by the upload ([Uploads](#uploads-735)): the job reads the
  blob in place and holds it until it ends; an unknown blob is `blob_missing` (400). An `{"image": PATH}` option reads a host file and is refused.
- **Models:** a value in `params.context` whose key ends in `_path`, a `_path` param, or a
  `params.loras[].path` is a string path (used only if inside a `--models` root, else
  `input_invalid`) or a handle `{"name": "flux/x.gguf", "sha256", "size"}`. A handle is looked up as
  `<root>/<name>`, `<root>/<type folder>/<name>` (`vae`, `text_encoders`, `diffusion_models`, ...),
  then any file under the roots (recursive, symlinks followed, dot-names skipped) whose relative
  path ends with `name`, then one whose basename matches. `size`, when given, must match (checked
  first, it is cheap). `sha256` (`sha256:<hex>` or bare hex), when given, makes the content the
  identity (spec 8.9): of the files that match by name, the first whose SHA-256 equals it is taken;
  a file of the same name and another content is never used. A hash is computed once per (path,
  size, mtime) and kept in memory and in `model-hashes.json` under `$XDG_STATE_HOME/fugue/`
  (`~/.local/state/fugue/`), so a restart does not read a 10 GB file again. A handle without
  `sha256` is taken by name as before, except that a `name` that is a listed file's exact relative path (what `models` lists)
  is that file first, in the order of the roots (`src/model_pick.h`, #814): Fugue runs a job on a file it matched by name and
  size before the host hashed it, and the job must read the very file the host is asked to hash. The roots are indexed at start and once more on a miss. A
  name with `..`, an absolute one or a malformed `sha256` is `input_invalid`; no file is
  `model_missing`, naming the file and the roots searched, or, when files had the name but not the
  content, listing them ("the sha256 differs"). Hashing can take a minute on first use, so a
  handle with a `sha256` is resolved in the job, not in the submit request: `submit` replies at
  once, the job is `running` with stage `models`, and a missing model ends it in state `error`
  with `model_missing`. Handles without `sha256` are still resolved in the request (HTTP 400).
  A part the job's stage does not read is not refused when the host lacks it (`src/stage_reads.h`):
  only `text.encode` reads the text encoders (`llm_path`, `t5xxl_path`, `clip_l_path`, `clip_g_path`,
  `clip_vision_path`, `tokenizer`), and a `latent.sample` with `ref_images` of a model the header names
  Qwen Image, Qwen Image 2.1 or MOSS-Image (decided in the job, after the other parts), so a sample or a decode whose text encoder is not on the host
  gets a path that names it and is not there (`<first root>/fugue-absent/<name>`), which its program
  never opens. Fugue asks a host for only the parts its stages read there.

### Pairing (`fugue pair`)

`fugue pair <ssh-host>` does the paired-host steps above in one command, over the system `ssh` (BatchMode: keys or an agent,
the host as your ssh config names it). Nothing is hidden: it prints every command the host will run and asks once on a terminal
(`needs_confirmation` with none; no flag answers for you). No sudo.

```sh
fugue pair gx10                                  # builds on the host from HEAD; a release build carrying checksums installs the release asset
fugue pair gx10 --models ~/models:/mnt/big/comfy # the folders the host serves; else the unit's, else it lists candidates
fugue pair gx10 --build [--dirty]                # copy helper/ (at HEAD, or as is) to the host and build it there (an hour cold on a GB10),
                                                 # with the CUDA tarball's ONNX Runtime bundle from helper/onnxruntime.pins in lib/
fugue pair gx10 --remove [--forget-key]          # stop and remove the unit and the program, and the entry here
fugue pair --ssh gx10 [--jump bastion] [--models <dir>] # an SSH host: the same install or upgrade, no unit, tailnet or key; Fugue starts the helper per session
fugue pair --ssh gx10 --remove [--uninstall]            # remove the entry here (--uninstall: the program on the host too)
```

It reads the host first (arch, NVIDIA GPU, `tailscale ip -4`, `systemctl --user`, an existing unit and its port, folders and key),
installs the program in `~/.local/lib/fugue/fugue-helper-cuda` in one rename (the old one stays as `.prev`), makes
`~/.config/fugue/helper.key` (0600) if there is none and reads it back into `providers.json`, writes
`~/.config/systemd/user/fugue-helper.service` bound to the tailnet address (`0.0.0.0` is refused; with no tailnet name an address with
`--listen`), enables and restarts it, adds or updates the provider here and checks `describe`. A release asset (`--from-release`, or the rolling build with `--from-main`) is checked on the host against the line of the release's `SHA256SUMS`, whose Ed25519 signature Fugue verifies first with the key it carries ([docs/release.md](../docs/release.md)); a release without a valid signature is refused, and `--build` builds on the host instead. A host set up this way is *managed*: Settings > Providers offers Update when its helper is another engine build than Fugue's (or does it alone with "Update my hosts", except for a helper built on the host with `--build`: the mark records where the program came from, and Fugue never replaces a build of yours on its own). A failed restart or a helper that does not answer puts the previous program (`.prev`) back. Run it again to upgrade: the key, port and folders are kept.
Links under the model folders that leave them are warned about (the helper refuses them); it offers to add their folders.
`loginctl enable-linger` is run only if you say yes. Specification: [spec 8.7](../docs/spec.md#87-shipped-providers); code: `src/engine/pairing.*`.

### Started by ssh (an `ssh` provider, #735)

An `ssh` provider instance (Settings > Providers > SSH host; spec 8.7) needs no unit, no listener on the network and no key file kept
on the host: Fugue runs `ssh ... -L <local socket>:127.0.0.1:<port> -- <destination> /bin/sh -s` and sends the script below on ssh's
stdin (`sshScript` in `src/engine/ssh_session.cpp`; every person's value is single-quoted, and `~/` is the host's home). The helper
is today's `--serve-http`, unchanged: only this wrapper is new. The contract the script keeps, and a helper must not break:

- **A per-session key.** The script writes it (64 hex digits, new for each session, never in a command line) to a 0600 file in a
  0700 folder made by `mktemp -d` and gives that file as `--key-file`. The helper refuses a key file others can read.
- **Loopback or a private socket only.** A helper that lists `--socket` gets `--socket /tmp/fugue-ssh-<32 hex>/sock`, in a folder the
  script makes with `mkdir -m 700` (a name that is taken is never used: then it is TCP), and ssh carries it with a second forward,
  `-L <local>/u:<that socket>` (OpenSSH's Unix-to-Unix form, beside the TCP one, which costs nothing until a request goes through it).
  An older helper gets `--listen 127.0.0.1 --port <random 20000-60999>`; the port is reached only through the tunnel.
- **The serving line.** Fugue sends nothing until the helper prints `fugue-helper: serving http://127.0.0.1:<port>/fugue/v1/` (or
  `fugue-helper: serving unix:<socket>`, which also says which forward carries the session). It does, after its bind succeeded:
  `fugue-helper: cannot listen on ...` makes Fugue try another port, three times; a bind that fails ends the helper at once.
- **It ends with the session.** A helper that lists `--exit-on-stdin-eof` is given the session's stdin and ends itself when it closes
  (Fugue closed it, exited or died, or ssh did); the script only waits for it and removes the key, uploads and socket folders (a helper
  left a zombie, on a host whose PID 1 never reaps, such as a container without an init, counts as ended). An older
  helper gets no stdin, and the script holds the session's stdin (as fd 3, because a background job's stdin is /dev/null) in a
  watcher: when it reaches the end, the watcher kills the helper and removes the folders. The script's own trap does the same when the
  helper exits by itself.
- **A safety net behind that.** A helper that lists `--idle-exit` is given `--idle-exit <idle_timeout_s + 60>` (none when the setting is 0, never): a
  black-holed network keeps sshd, and so the session, for hours.
- **Only the options the helper lists.** The script runs `<helper> --serve-http` alone and reads its usage (as the image's entrypoint does), and gives `--upload-dir`, `--cache` and `--cache-max` only when they are listed: a helper installed before them is used as it is, with its default uploads folder (which the session does not remove).
- **Per-session uploads.** `--upload-dir ~/.cache/fugue/ssh-uploads/<session>` (older ones, over a day, are removed at the start), so two
  helpers of one user never share a blob store. The fetch `--cache` (`cache`, `cache_max_gb`) is shared on purpose.
- **Its own lines** on stderr that Fugue shows as they are (trimmed): `fugue-ssh: no helper at <path>` (exit 4) and
  `fugue-ssh: no model folders` (exit 3).

The helper is the `helper` setting, else the first executable of `~/.local/lib/fugue/fugue-helper-{cuda,vulkan,cpu}` (where
`fugue pair` installs it); the models are the `models` setting, else the usual folders that exist
(`~/ComfyUI/models`, `~/fugue-models`, `~/.local/share/omarchy/agent-local/models`).

### Options for a session someone else starts (`src/serve_flags.h`)

Listed in `--serve-http`'s usage, so the script's probe finds them. They reach a host only with a helper built from this change: the
A helper installed earlier gets them after `fugue pair --ssh <host> --upgrade` (a RunPod pod's is updated by Fugue itself); until then the script's old path (TCP and the stdin watcher) runs.

| Option | What it does |
| --- | --- |
| `--exit-on-stdin-eof` | The helper ends, as on SIGTERM (jobs die with it, the work folder and the socket are removed), when its stdin reaches the end. It reads stdin only to learn that, and drops what comes: no job data goes in that way. |
| `--idle-exit SECONDS` | Ends after that long with no job queued or running, no download, and no request that counts as activity (`countsAsActivity`, so `describe`, `models`, `fetch_status` and `shutdown` do not). It only exits. The clock starts at launch. |
| `--socket PATH` | In place of `--listen` and `--port`: serves on a Unix socket, created 0600 and removed on exit. The folder must exist, be the user's own and mode exactly 0700, and not be a link; a path that exists, a relative path or one too long for a socket is refused. |

Every TCP listener now leaves out SO_REUSEPORT (cpp-httplib sets it by default): a second helper on a port that is taken fails with
`cannot listen on ...` instead of sharing it. Tests: `helper/test/serve_flags_test.cpp`
(`cmake --build build-helper-cpu --target fugue-helper-serve-flags-test && ctest --test-dir build-helper-cpu`), and
`tests/engine/test_ssh_session.cpp` for the script.

## Fetching models (`--cache`, #735)

A host that lacks a model can fetch it itself, from the model's source, so the bytes come from the datacenter and not through the
person's line. It is off unless the host's owner gives a cache folder:

```sh
fugue-helper-cuda --serve-http ... --models ~/models --cache ~/fugue-cache --cache-max 200 [--fetch-hosts models.example.org]
```

`--cache DIR` is a writable model root, listed by `models` and searched for handles like the `--models` roots (last). It must be a folder
of its own: the helper refuses to start when it is, holds or lies inside a `--models` folder, because the cache removes files to make room.
`--cache-max GB` caps the files in it; with or without it a reserve of the smaller of 20 GB and 10% of the disk is never used. Room is made
only after the source has answered 200 or 206 with the right length (never for a declared size alone), by removing stale parts and then the
files **this fetcher fetched** (a manifest, `DIR/.fetched.json`, by name, size and hash, written when a file is renamed into place) that were
used longest ago, never while a job is queued or running (checked again before each removal): a file the person put in the folder is not
in the manifest and is never removed (`fetch_quota` otherwise). `--fetch-hosts a.example.org,b.example.org` adds source hosts to the
default, `huggingface.co`: DNS names with a dot, not IP addresses, ports or single-label names.

| Request | Reply |
| --- | --- |
| `POST /fugue/v1/fetch` `{"name", "sha256", "size", "source"}` | `{"name", "state": "queued" \| "done", "received", "size"}`, or an error. `name` is `<folder>/<file>` under the cache (`diffusion_models/z.gguf`, the folder as the host's layout names the type); `done` at once only when a file of that content is under a root **at that name** (a file of the same content at another name is fetched again) |
| `POST /fugue/v1/fetch_status` `{"name"?}` | one download: `{"name", "state": "queued" \| "running" \| "done" \| "failed" \| "cancelled", "phase"?, "received", "size", "error"?}`; with no name `{"cache": {...}, "fetches": [...]}` (the last 32 finished, oldest dropped first) |
| `POST /fugue/v1/fetch_cancel` `{"name"}` | the download's state; the part is removed |

The same bearer key as every operation. `models` and `fetch_status` carry the cache: `{"enabled", "free_bytes", "used_bytes", "quota_bytes" or
null, "hosts": [...]}`, and `describe`'s `operations` has `fetch` when it is on. Errors: `fetch_disabled` (no `--cache`, or built without
TLS), `fetch_refused` (the source), `fetch_quota`, `fetch_busy` (8 waiting), `input_invalid` (the name or digest), HTTP 400; a download that
fails later says why in `fetch_status`'s `error` (`fetch_hash_mismatch`, `fetch_size_mismatch`, `fetch_gated`, `fetch_timeout`,
`fetch_failed`, `fetch_exists`).

What it will and will not do:

- **Sources:** https only, `https://huggingface.co/<owner>/<repo>/resolve/<40-hex commit>/<file>` (a branch name moves, so the hash would
  not name what arrives), `https://github.com/<owner>/<repo>/releases/download/<tag>/<asset>` (exactly those six parts, a fixed tag, never
  `latest`) or any path on a `--fetch-hosts` host; no query, no user info, no port but 443, no `..` or encoded slash. A redirect
  goes only to those hosts and to Hugging Face's own CDN hosts (`cdn-lfs*.hf.co`, `cas-bridge.xethub.hf.co`, `transfer.xethub.hf.co`,
  `*.cdn.hf.co`; a file really goes to `us.aws.cdn.hf.co`) and GitHub's asset hosts (`release-assets.githubusercontent.com`, `objects.githubusercontent.com`;
  a release asset really goes to the first, checked 2026-12), at most 5 hops, never to http, file or another host. A redirect's signed query is
  sent exactly as given, on that hop only. Before connecting, the host name is resolved and refused if any address is private, loopback,
  link-local, carrier-grade NAT or multicast; the helper connects to the address it checked, with the name as the TLS name.
- **Gated models:** the helper sends no credential and never the key, so a gated or private model answers 401 or 403 and the download fails
  as `fetch_gated` ("needs a token, which a host does not use"). Fugue cannot tell a gated model beforehand, so it still offers it; the
  failure comes back in the row.
- **Names and types:** relative, with a folder first, no control character, no `..`, no hidden part, no link under the cache that leaves it;
  only `.safetensors`, `.gguf`, `.sft`, a tokenizer's `.json`, and an ONNX graph (`.onnx`) with its external weights (`.onnx.data`,
  `.onnx_data`), which are trusted. The pickle formats (`.pkl`, `.ckpt`, `.pt`, `.pth`) and `.bin` (torch's by default) are refused, since
  loading them can run code. Model uploads follow the same rule.
  The ONNX names are read in any letter case, the same in the listing (`models`) and in the fetch's check.
- **An ONNX graph and its weights:** ONNX Runtime reads a graph's weights from the graph's own folder. When a handle resolves to a `.onnx` whose
  weights (the files its initializers name) are not beside it (the graph in a `--models` root, the weights fetched into `--cache`, or the
  reverse), the helper finds the weights by the name the graph gives, in the roots' order, and puts both in a folder of their own,
  `CACHE/.staged/<key>/` (hard links, else copies: a symlink out of the folder is refused by newer ONNX Runtimes), and the job loads the graph
  from there. The folder is found again for the same files, and removed after a week unused. With no `--cache` nothing is staged and the job
  fails with `model_missing` naming the weights. A weights file is matched by name only (the helper has no hash for it), so two exports with the
  same weights name in different folders can pair wrongly: the first in the roots' order wins. Weights in a models root on another filesystem than `--cache` are copied whole into `.staged` (hard links need one filesystem) and kept up to 7 days; the cache's size count and eviction leave `.staged` out.
- **Integrity:** the size must be the file's; the bytes are hashed as they arrive into `DIR/.parts/<sha256>.part`, which is renamed into place
  only when the sha256 is the one asked for (else deleted). A break of the connection is resumed with a Range request (that part is kept; a
  part that is whole is renamed with no request; a server that cannot do ranges restarts the file); a mismatch, a refusal, a cancel or a failure
  removes the part, and a part nobody has touched for a day is removed. A file already at the name is verified, never replaced. A download
  that averages under 128 KB a second (after 2 minutes' grace) fails as `fetch_timeout`. One download runs at a time.
- **TLS:** a client of the helper's own (`src/http_get.h`) over OpenSSL (`find_package(OpenSSL)`; the package needs `openssl` at run time),
  TLS 1.2 or later, the certificate always verified against the system's store and the host's name. The portable tarballs link OpenSSL
  statically (`-DFUGUE_HELPER_STATIC_OPENSSL=ON`, `src/tls_trust.h`): they read no `openssl.cnf` and trust `SSL_CERT_FILE` / `SSL_CERT_DIR` when
  set, else the first CA bundle found (`/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`, `/etc/ssl/ca-bundle.pem`,
  `/etc/ssl/cert.pem` and the files those link to), else `/etc/ssl/certs/`; with none, a fetch fails with `no trusted certificates: none of ...`.
  `helper/smoke-https.sh <binary>` fetches a small file from huggingface.co over it. It is not cpp-httplib's client because that
  re-encodes a query and a signed link then fails. Built without OpenSSL the helper still serves and `fetch` answers `fetch_disabled`. The
  SHA-256 is OpenSSL's when it is linked.

Tests: `helper/test/fetch_test.cpp` (no engine; `cmake --build build-helper-cpu --target fugue-helper-fetch-test && ctest --test-dir
build-helper-cpu`) runs the program against a server on loopback through a seam of its own, and `smoke-http.sh` runs the endpoints and
the startup refusals through the built helper.

## Uploads (#735)

A job's inputs inline in `submit` go as base64 in one request, and a split run (the
encode on Fugue's machine, the sampler on another host) sends hundreds of MB of conditioning. So a large file goes first, in chunks, into the
helper's upload store, and the job names it by its sha256. Code: `src/upload.h` (the store and the routes), `src/http_gate.h` (the
door every request goes through: the key, the chunk size before the body is read).

| Request | Reply |
| --- | --- |
| `POST /fugue/v1/upload_begin` `{"sha256", "size", "kind"?: "input"}` | `{"id", "state": "receiving" \| "done" \| "hashing", "received", "size", "chunk_most"}`. The id is the sha256. `done`: the helper has that content already ("already have it"); nothing is sent. `hashing` (`received` 0, `hashed`: the bytes read so far): it reads the part kept from an earlier upload again, in the background; ask again after a short wait (the client does, with a growing backoff, under its stop) |
| `POST /fugue/v1/upload_chunk?id=<id>&offset=<n>`, the raw bytes, `Content-Type: application/octet-stream` | `{"id", "received", "size"}`. At most `chunk_most` bytes (32 MB; more is 413 before the body is read); the offset must be the bytes received so far, else 409 `upload_offset`. A form content type is refused by the HTTP layer (413) |
| `POST /fugue/v1/upload_status` `{"id"}` | `{"id", "state": "receiving" \| "done", "received", "size"}`, or 404: where to resume |
| `POST /fugue/v1/upload_end` `{"id"}` | `{"id", "state": "done", "blob", "size"}`; `upload_incomplete` before every byte is there; `upload_hash_mismatch` removes the part |
| `POST /fugue/v1/upload_cancel` `{"id"}` | `{"id", "state": "cancelled"}`; the part is removed (Fugue sends it when a run is cancelled) |
| `POST /fugue/v1/blob_keep` `{"blobs": [sha256, ...], "minutes"?: 30}` | `{"have": [...], "missing": [...]}`; each blob it has is leased for that long (at most a day) |
| `GET /fugue/v1/blob/<sha256>` | the blob's bytes, streamed (`application/octet-stream`); 404 when it is not here |

A chunk needs a `Content-Length` (411 without one, so a chunked body cannot be read up to the server's 512 MB before the size check).

### Linked jobs (#735 step 3)

An input a job reads (`conditioning` or `init_latent` of a sample, `latent` of a decode; never one it writes, which would make it write into the producer's file) may name the output of another job of this helper, `{"job": "<id>", "output": "conditioning"|"latent"}`, in place of a file. Fugue submits an encode, the sample that reads it and the decode that reads that, back to back, before the first has ended; the helper runs them in order, and each starts from the file the one before wrote in its own work dir. Nothing is fetched and nothing is sent between the stages, and no round trip of the client's sits on the GPU's critical path. `describe` lists `job_refs` in `operations` (HTTP only) and carries `build` (the engine commits), so the client sends linked jobs only to a helper of the engine build it was made for.

- **At submit** a ref to a job the helper does not have is `job_missing` (400); to one that has failed or was cancelled, `input_invalid` saying so; a ref in a list, in an input the capability does not read as a stage file (`image`, `mask`, an encode's or a VAE encode's, a sample's own `latent`), or naming an output that is not `conditioning` or `latent` is `input_invalid`. A job that is only queued or running is accepted: it is not checked yet.
- **At start** the job reads the producer's file for the output it names. A producer that is not done (it cannot be: jobs run in order, so this is a defect) fails the job; one that made no such output fails it.
- **A producer that fails or is cancelled** fails its queued readers at once (`upstream_failed`, `upstream_cancelled`: no GPU time), and their readers in turn. A reader that already runs has read its file.
- **Retention.** A finished job's work dir stays while a job that reads it has not ended (the purge by age or count skips it), and the file is read in place, so the lease of a kept blob (`keep_outputs`) does not matter to a linked input. A job that is read and then purged anyway (a restart) is `job_missing`: the client sends the input by blob or by data, as it does for any stage run on its own.
- Tests: `helper/test/job_refs_test.cpp` (the rules and the bookkeeping, no engine: `cmake --build build-helper-cpu --target fugue-helper-job-refs-test && ctest --test-dir build-helper-cpu`); `smoke-http.sh` (refusals, and a consumer of a failed producer, on the real binary); Fugue's `tests/engine/test_linked_jobs.cpp` (the scheduler and the provider against a fake helper). The success path on a model is checked on a pod: Klein 4B linked against per-stage must give the same PNG.

### Kept outputs (results by reference)

A `submit` with `"keep_outputs": true` keeps the job's stage files (`conditioning`, `latent`; never a picture or a video) in the same
store when the job ends: hard-linked from the job's work dir, or copied and hashed in one pass when that is on another file system
(the work dir is under `TMPDIR`), on the job's worker thread. The result's entry then carries `"blob": sha256` beside `file`, `format`
and `size`, and Fugue does not download it: the next stage on this host names it as `{"blob"}`. A kept output is leased for 30 minutes
against eviction; `blob_keep` renews the lease and says which blobs are still here (Fugue asks before it serves a cached result that
names one, and runs the node again for a missing one). `GET blob/<sha>` hands a kept output over when a node on Fugue's machine needs it.
`describe` lists `blob` in `operations` for these three. An output of a cancelled job is not kept. An adopt's temporary file (`.parts/adopt-<pid>-<n>.tmp`) left by a
crash is counted at start and removed like an orphan part. An uploaded blob is leased for 15 minutes from `upload_end`, so a slow second
file of the same job does not push the first out before the submit; blob renames are followed by an fsync of the store's folder.

- **Storage:** `--upload-dir DIR` (default `$XDG_CACHE_HOME/fugue/helper-uploads`, else `~/.cache/fugue/helper-uploads`; in the
  container that is the container's own disk, not the volume), a folder of its own (refused when it is, holds or lies in a `--models`
  folder or the `--cache`). Bytes go to `DIR/.parts/<sha256>.part` in order, hashed as they arrive; `upload_end` renames the part to
  `DIR/<sha256>` only when the size and sha256 match, so a partial upload is never a blob. A folder that cannot be made turns uploads
  off (inline only, and `describe` does not list them).
- **Quota:** `--upload-max GB` (default 20) for blobs and parts together, and the disk keeps the smaller of 4 GB and 5% free. Room for
  the whole size is made at `upload_begin` by removing the blobs used longest ago (a job's use and a begin of the same content count as use)
  that no queued or running job holds and no lease keeps, after the parts no upload owns (oldest first); else `upload_quota`. Only files
  the store named are removed. A part is written with `O_NOFOLLOW` and synced before it becomes a blob.
- **Resume:** a part untouched for a day is removed (one found at start: an hour). A helper that restarted takes up a part from its end:
  `upload_begin` again hashes what is there, in the background (a part of many GB would pass the proxy's 100 s in the request): it answers `hashing` until that is done, then `received`. The same holds for a model's part.
- **Slots:** when all 4 are taken, the upload untouched longest, if for 2 minutes or more, gives its slot to the new one; its part stays
  (counted, and the first thing removed to make room), and a later `upload_begin` resumes it.
- `describe` lists `upload` in `operations` and carries `"upload": {"chunk_most", "quota_bytes", "free_bytes", "used_bytes"}`, so Fugue
  tells an older helper, which gets every file inline as before.
- **Models (#756):** `upload_begin` with `{"sha256", "size", "kind": "model", "name": "<folder>/<file>"}` takes a model into the `--cache` folder (`src/model_upload.h`; `describe` lists `upload_model` in `operations`). The name follows the `fetch` rules (a model folder first, a model extension, no `..`). The id is `model-<sha256>`, and `upload_chunk`, `upload_status`, `upload_end` and `upload_cancel` take it as for inputs (resume too). Bytes go to `<cache>/.parts/up-<sha256>.part` (the pod's volume, so the file is moved, not copied); `upload_end` renames the part to `<cache>/<name>` only when the size and sha256 match (else `upload_hash_mismatch`, the part removed), then lists it like a fetched file (manifest, evictable, in `models`). The room comes from the cache's quota, as for a download (`upload_quota`); a file already at that name is never replaced (`fetch_exists`); a file of that content already there makes `upload_begin` answer `done`. Two uploads at a time (`upload_busy`); a chunk touches its upload at the door, before its body is read, so one that is still arriving keeps its slot. The room is made without holding the room lock while candidates are hashed (they are read first, then the decision and the reservation are made again under the lock; a file whose bytes are not the manifest's is dropped from it and is no room). A second `upload_end` after a failed one (a hash mismatch, a placing failure) answers the same error for 2 minutes, not "no upload". The room an open upload (or download) still owes is reserved, so concurrent ones cannot overrun the quota or the disk reserve, and a size that cannot fit even with every removable file gone evicts nothing. The file is placed without replacing (`RENAME_NOREPLACE`, else a hard link whose unlink, if it fails, takes the new link away again so the file never has two names; the folder is synced after the manifest's rename too); a placing failure that may pass keeps the received part, and `upload_end` again answers `done` once the file is in place. `upload_cancel` drops the part even when no upload is open. `models` says `fetch.upload` only when these routes are served. No `--cache`: `fetch_disabled`. Every request is activity for the idle stop.

Tests: `helper/test/upload_test.cpp` (no engine; `cmake --build build-helper-cpu --target fugue-helper-upload-test && ctest --test-dir
build-helper-cpu`) runs the store and the routes behind the real door on loopback: a whole upload, a hash mismatch, a dropped chunk and a
restart, the quota with a held blob, "already have it", and requests without the key. `smoke-http.sh` uploads through the
built helper and submits a job that names the blob.

## Video (Wan)

A context that makes video is run with the same operations and capabilities as an image model
(spec 8.10): `text.encode` writes the conditioning, `latent.sample` the latent (both Wan 2.2 passes
when the context has `high_noise_diffusion_model_path`), `latent.decode` the video. A video's
generation options are the library's (`video_frames`, `fps`, `width`, `height`, `sample.*`). The
decoded video is `video.y4m` (YUV4MPEG2, format `y4m` over HTTP); `ffmpeg -i video.y4m out.mp4` makes
it a clip. A request for a video model, one operation per process:

```sh
fugue-helper-cuda enc.json   # {"op": "encode", "conditioning": "c.bin", "params": {...}, "context": {...}}
fugue-helper-cuda smp.json   # {"op": "sample", "conditioning": "c.bin", "latent": "l.bin", "params": {...}}
fugue-helper-cuda dec.json   # {"op": "decode", "latent": "l.bin", "video": "out.y4m", "params": {...}}
```

with `"context": {"diffusion_model_path": "…LowNoise….gguf", "high_noise_diffusion_model_path": "…HighNoise….gguf",
"t5xxl_path": "umt5_xxl….safetensors", "vae_path": "wan_2.1_vae.safetensors"}` and `"params"`
`{"prompt", "negative_prompt", "width", "height", "video_frames", "fps", "seed", "sample.steps",
"sample.guidance.txt_cfg", "sample.flow_shift"}`, the same in all three. Starting from a clip is
video to video (below); a video model cannot start from an image latent.

An image-to-video model (Wan 2.2 I2V, TI2V) takes its first frame as `"image": "start.png"` in the
`encode` and the `sample` request (job input `image` through `--serve`; data over HTTP), the same
picture in both, with the clip's `width`, `height` and `video_frames` in `params`: the encode makes the model's extra input
from it. An image model given an `image` and no mask answers `input_invalid` (with a mask, see Masks).

### Video to video

`vae_encode` of a video model takes `"video": "in.y4m"` (job input `video` through `--serve`; data with format `y4m`
over HTTP) instead of an `image`, and writes the clip's latent: a YUV4MPEG2 file in the layout `decode`
writes, 4:2:0, full range BT.601, a size that is a multiple of 16 and 4 n + 1 frames. The size, rate and
length are the file's and replace `width`, `height`, `fps` and `video_frames` of the request (the other stages of
the generation must be given the same values; Fugue's latent descriptor carries them). A `sample` takes that
latent as `"init_latent"` with `params.strength` (0 to 1: the part of the sampling schedule that is run, as for
an image; Wan 2.2's high-noise pass is skipped when `strength` leaves only the low-noise steps), and a
`generate` takes the clip as `"init_video"`; the staged run and the `generate` run give the same pixels. A
latent or clip of another size or length than the request's is `input_invalid`; so is `init_video` for an image
model, and a model that does LTX audio, S2V or a latent upscale. MiniMax H3 is the exception that cannot start from a
clip (its latent carries the sound); it follows one as a reference video (The seam).

```sh
fugue-helper-cuda vae.json   # {"op": "vae_encode", "video": "src.y4m", "latent": "init.bin", "context": {...}, "params": {...}}
fugue-helper-cuda smp.json   # {"op": "sample", "conditioning": "c.bin", "init_latent": "init.bin", "latent": "l.bin",
                             #  "context": {...}, "params": {..., "strength": 0.6}}
```

## Masks (inpainting)

`sample` and `generate` of an image model take `"mask": "mask.png"` (job input `mask` through `--serve`,
data `{"data", "format": "png"}` over HTTP; in a `generate` request the picture is `params.init_image`,
`{"image": PATH}`). The mask is read with one channel (`stbi_load(..., 1)`: a color PNG becomes gray)
and must be the request's `width` and `height`; it is checked before any model loads. White is redrawn;
the library rounds it to 0 or 1 and scales it to the latent's size, so a soft mask is hard here, unless
`fugue.soft_mask` is set (see Opt-in hunks).

What the helper does with it depends on the model, by `sd_get_model_version_name`:

- An inpaint model (`SD 1.x Inpaint`, `SD 2.x Inpaint`, `SDXL Inpaint`, `Flux Fill`, `Flex.2`): the
  `sample` needs `"image"` (the picture, as `init_image`) and ignores `init_latent`. The model's
  masked picture is a predictor input (`concat = inpaint_condition`), which the `sample` program builds
  from its own picture and mask, as a single run does; the `encode` has neither.
- Any other image model (FLUX.2 Klein, Qwen-Image Edit, FLUX.1 dev, Z-Image, SDXL, SD 1.5): the
  `sample` needs `init_latent` (the one `vae_encode` made); `image` is ignored. The library puts the
  start latent back outside the mask at every step.

`input_invalid`: a mask for a video model, for `encode`, `decode` or `vae_encode`, one of another size
than the request, an unreadable one, an inpaint model without `image`, a mask with neither
`init_latent` nor `init_image`. `smoke-http.sh` checks the size and the unreadable mask without a
model; the others need a loaded one (see the pin-move checklist).

## Step previews (`latent.sample`)

`{"op": "submit", "capability": "latent.sample", ..., "preview": "proj"}` (a key of the message, not of
`params`) makes the helper register the library's `sd_set_preview_callback` for that job. `proj` is the
cheap latent-to-RGB projection (a picture of the latent's size, a few ms), `vae` decodes the denoised latent
with the full VAE each time, `tae` uses the tiny autoencoder of the context's `taesd_path` (without one it is
`proj`); anything else is none. The interval is every Nth step so that about 8 pictures come (`ceil(steps / 8)`, from
`sample.steps`). Each picture is written beside `<output_dir>/preview.png` and renamed over it, and a status line
`{"op": "status", ..., "preview": "<output_dir>/preview.png"}` says it is new. Video models and the one-shot
mode make none. Over `--serve-http` there is no status line to push: the frames are written the same way, `submit` takes the same
`"preview"` key (Fugue sends it to a host as to a local helper, from `step_preview`), `status` carries `"preview_seq"` (how many frames the
job has written, absent before the first) and `GET /fugue/v1/preview/<job>` answers the newest as `image/png`. Fugue polls `status`, and
fetches the frame when `preview_seq` grew, one request at a time; it keeps a frame only when it is a PNG of at most 8 MB, ends the transfer
past that, follows no redirect, and sends the key as for any request. A failed or odd frame is no error: the run goes on without it. The
key and the status fields are ignored by a helper and a Fugue that do not know them: an older helper gives a newer Fugue no frames, and
an older Fugue never asks a newer helper for one. Pin move: `sd_set_preview_callback`, `sd_get_preview_info` and the `U8 [C,W,H]` frames are in
`stable-diffusion.h` of the pin (checked at `3b12781`); a `proj` mode that does not know the model's latent
(it logs "No latent to RGB projection known") gives no pictures, and the run is not affected.

## Upscaling (`image.upscale`)

An image through an upscale model, with the library's own ESRGAN and MoSR upscaler (spec 8.1). No
sd context is loaded. The upscaler stays loaded between jobs, keyed by the model file and the tile
size, and is freed before a diffusion context loads or when memory runs out, like the contexts. The
tiling is the library's (`tile_size`, a quarter of overlap), which reports each tile as progress. A
request, one operation per process:

```sh
fugue-helper-cuda up.json   # {"op": "upscale", "image": "in.png", "output": "out.png",
                            #  "context": {"model_path": "RealESRGAN_x4plus.safetensors"}, "params": {"tile_size": 512}}
```

The reply is `{"outputs": [{"image": "out.png"}], "scale": 4}`. Through `--serve` the capability is
`image.upscale`, the input is `inputs.image` and the model is `params.context.model_path` (a handle
over HTTP, like any `_path`). The input is 8-bit RGB; Fugue keeps an alpha channel itself. The
supported models are ESRGAN RRDBNet (4x) and MoSR, as `.safetensors`, `.pth` or GGUF; a 2x model
(Real-ESRGAN x2plus, whose first convolution takes 12 channels) is refused with `model_unsupported`.

A video comes as a folder of frames, a chunk at a time (Upscale Video with Model, #138): `"frames":
"in/"` and `"frames_output": "out/"` instead of `image` and `output` (through `--serve`,
`inputs.frames` and the job's `frames-out/` folder). Every PNG of the folder goes through in file-name
order, one at a time, into the other folder under the same name (written as `.part`, then renamed);
progress is the frames done; the reply is `{"outputs": [{"frames": "out/"}], "scale": 4, "frames": N}`.
The folder is on the helper's disk, so a paired host (`--serve-http`) does not take it. A cancel is
heard between frames (`cancelled`); inside one image the library has no hook, and Fugue ends the
helper after its grace period. No change to the fork: the upscaler API is the library's own.

## Strength (image to image)

`params.strength` below 1 is the library's step fraction by default: it keeps the last `int(steps * strength) + 1` sigmas
of the schedule. On a shifted flow schedule (FLUX.2 at 4 steps: 1.0, 0.96, 0.88, 0.72) that is a coarse and misleading
scale (0.5 starts at 0.96, 0.75 is a full redraw), so for every model that is not of the Stable Diffusion family the helper
adds `strength_as_noise_level=true,force_first_sigma=true` to `sample.args`: strength is the sigma the start picture is
noised to, the same at any step count (`src/strength_args.h`, tested by `tests/engine/test_helper_strength.cpp`; numbers in
`docs/inpaint-outpaint-research.md` 4.7). A request that sends either key itself is not changed; a video model is not
touched. Upstream's DGL engine dropped both options, so the fork keeps them: `fugue_stage.cpp` reads them from
`sample.args` and replaces the `sigmas` statement with `fugue::noise_level_sigmas`, the old algorithm on the denoiser's
`noise_level_to_sigma`. Re-check at a pin move that `slice_sigmas_by_strength` is still how the templates trim, and that
new version names in `src/model/integrations/` are not step-fraction models.

## The fork

The engine is [github.com/bmaltais/stable-diffusion.cpp](https://github.com/bmaltais/stable-diffusion.cpp) (MIT, like
upstream), branch `fugue`: leejet's commit `3b12781f` plus Fugue's changes as commits, replayed on 2026-11-24 from
the history of the `sdcpp.patch` this folder used to hold (#410). `CMakeLists.txt` pins a fork commit, the one a tag
`fugue-<date>` names, and fetches its tarball with the SHA-256 (`curl -sL <tarball URL> | sha256sum`, twice: it must
not change). The tree of the replayed branch's last commit was checked equal to upstream plus the last `sdcpp.patch`, byte for byte.
Since 2026-11-30 upstream comes in by merge commits (the first: upstream `b3319c0`), so every earlier fork commit, and the
Fugue pins on them, stay reachable. The fork follows upstream and adds no model support of its own; Fugue's glue and
speed work stay (owner, 2026-11-30).

| Fork commit | From Fugue | What it changes |
| --- | --- | --- |
| `502dc31` Fugue changes as of the 3b12781f port | `b7ca74c4` .. `ba4afa47` (#77, #105, #173, #179, #130, #356): one commit, as those were written against older upstream commits | The stage patch and what it carries up to the port: stage options and runs, video stages, staged inpainting, soft mask, video to video (the tables below) |
| `d63ec3f` Text Encode: reference_size | `b7c1e25f`, `bc55967b` (#342) | `ref_image_args=resize_before_vae=false`, in both stages; a side that is not a multiple of the VAE's is cut from the middle |
| `5e66c73` Helper logs the schedule | `51c7b779` (#359) | `sampling sigmas: ...` |
| `15a3acc` time a lazy model load | `fbaa1ea9` (#382) | Performance table, first row |
| `14c9195` no Stream-K for int8 GEMMs on Ampere | `dc16dd15` (#382) | idem |
| `06bf16b` SageAttention by default, V cast in one copy | `f1c1e527` (#382) | idem |
| `0abd5db` keep a VAE's encodes | `5018bfaa` (#382) | idem |
| `8a5d720` fuse a FLUX single block's swiglu and concat | `cb82df6f` (#382) | idem |
| `6bc6fc9` one kernel for a VAE's group norm | `28a208b3` (#382) | idem |
| `667ed40` SageAttention only where it beats flash attention | `858ab29e` (#382) | idem |
| `314a4a4` a CUTLASS convolution for VAE decoding | `85af2362` (#382) | idem |
| `0b3ff56` fix the upstream code the build warns about | `b919007f` | Warnings commit |
| `0bcd3ab` the CUTLASS convolution for AutoEncoderKL decoding only | `b083a041` (#382) | idem (the last row of the Performance table); the tag `fugue-2026-11-24` |
| `06986ec` VAE conv: the output takes the group norm's scratch when it fits | (#382, made in the fork) | VAE decode compute buffer at 1024: 3328 -> 3073 MB, pictures byte-identical; the tag `fugue-2026-11-24b` |
| `1148b3c` LoRA on INT8 weights: auto applies it at runtime (an immediate merge staged an unmerged copy and ran out of VRAM at full residency); a failed compute reports its cause | (#446, made in the fork) | INT8 + LoKr at 1024 matches GGUF + LoKr (31 dB); the error was `diffusion output shape []`; the tag `fugue-2026-11-24c` |
| `06986ec` VAE conv: the output takes the group norm's scratch when it fits | — (fork only, #382) | a 1024x1024 decode's compute buffer 3328 -> 3073 MB; pinned (in d4befb9 and every pin since) |
| `03da399` Krea 2 Edit layout (`krea2_edit_format=krea2edit`, `krea2_ref_boost(_a)`, `krea2_ref_position(_a)`, `krea2_grounding_px`) | `e76aacc0` (#718) | The layout of the Krea 2 Identity Edit / General Edit LoRAs, ported from ComfyUI-Krea2Edit (Apache-2.0): references at the current timestep, fitted to the output and centred on its RoPE grid, placement, attention boost, vision at most 768 px without `Picture N:`; pinned by #718 |
| `a664366`, `41b7e1c` MiniMax-H3-Image: an empty negative prompt is the positive zeroed; an empty H3 prompt is one pad token | (#812, made in the fork; [PR 1](https://github.com/bmaltais/stable-diffusion.cpp/pull/1)) | An empty negative at a CFG other than 1 is `zero_out(positive_text, fields = ["crossattn"])` (ComfyUI's ConditioningZeroOut, as its MiniMax-H3-Image templates); the H3 conditioner encodes an empty prompt as one pad token (as ComfyUI's tokenizer) instead of failing. Engine test `fugue_tests/empty_prompt_test.cpp` (`-DSD_BUILD_TESTS=ON`, no weights) |
| `8ac6bbd` Merge upstream master b3319c0 into fugue | (made in the fork; [PR 2](https://github.com/bmaltais/stable-diffusion.cpp/pull/2)) | Upstream's 36 commits since `3b12781`, merged; ggml `e9e6fe2`. Conflicts: LoRA auto mode keeps both upstream's fp8 rule and the fork's INT8 one; upstream's device-memory error and the fork's `sd::ComputeFailure` both kept (the shortage line still says `not enough memory`); `DeviceInfo::minor` restored and upstream's new gated-residual tile follows `use_stream_k` (no Stream-K on Ampere). Klein 9B, Qwen Image 2.1 edit and Krea 2 t2i byte-identical to `41b7e1c` on the 3090, warm sampling within noise |
| `bb2a427` LoRA and LoKr at runtime: less work on wide outputs; a LoKr with factored weights no longer aborts | (#448, made in the fork; [PR 3](https://github.com/bmaltais/stable-diffusion.cpp/pull/3)) | Klein 9B INT8, 4 steps at 1024 on the 3090, warm sampling: LoKr 5.1 -> 3.8 s, plain LoRA 2.99 -> 2.77 s. Pictures change by rounding only (a LoKr strength moved by 1e-6 changes them as much); a LoRA at strength 1.0 is byte-identical. Two CUDA kernels for the LoKr (2.9 s) were left out on the fork's branch `lokr-fast` |
| `d1844d2` Merge upstream master 5fdf590 into fugue, then `279eb07`, `cf080fd`, `f393048` (format) | (made in the fork, pushed without a fork PR) | Upstream's 29 commits since `b3319c0` (Kandinsky ImageSR 2.0, Nucleus-Image, weight residency, a split conditioner), ggml `a30080c`. Conflicts: listed in `d1844d2`'s message. `279eb07`: the dense-w1 LoKr path keeps a batched input's shape (upstream `ac0441a`; it merged cleanly and was wrong). `cf080fd`: `keep_one_token` moved to `sd::` for its engine test. No fork commit became redundant. Ming-Image t2i, Klein 9B INT8 (staged too) and a Krea 2 Edit with its LoRA are pixel-identical to `bb2a427` on the 3090. `sd_dgl_tensor_input_t` is now `sd_dgl_input_t` |
| `ad750f8`, `d62edf0` Ming-Image reference pictures (`ref_images`): the text encoder's vision tower reads each, and each is a frame of the DiT at the output size, cut from the middle to its shape | (made in the fork, on its branch `ming-refs` off `fugue` at `f393048`, not merged into `fugue` yet) | Upstream refuses Ming references and nobody has them in progress. Text-to-image output pixel-identical. Offering it upstream is the owner's call |
| `6fa7354` Merge upstream master 1f84309 into fugue (Ideogram 4.6 Dev, leejet#2565), then the Sage rule | (made in the fork; [PR 4](https://github.com/bmaltais/stable-diffusion.cpp/pull/4)) | Upstream's 31 commits since `5fdf590`; ggml `5db9ef6`. Upstream's C API moved progress and previews to per-context callbacks (`sd_ctx_set_progress_callback`, `sd_upscaler_set_progress_callback`, `sd_set_log_callback` takes `use_output_thread`): `helper/src/main.cpp` follows (`forwardProgress`, `PreviewScope(ctx, ...)`). Execution engine: `ensure_capacity` moved to `weights/residency_capacity.cpp`, the fork's failure notes with it. Klein 9B INT8 512x512 4 steps on the 3090: byte-identical to `7b9e178` with `sage_attn=false`, 30 dB with Sage (the default here; upstream's CUDA attention path replaced the fork's Sage block, the fork's "only where it beats flash" rule kept); Ideogram 4.6 Dev Q8_0 + INT8 ConvRot Qwen3-VL encoder loads and draws |
| `c1e5870` MiniMax-H3 video runs in stages: the sample's latent file carries `audio_scale`, the decode unpacks the sound with it (`fugue_stage.cpp` `run_video`); a start latent or `init_video` is refused for H3 | (#1143, made in the fork; the fork PR is open until it merges, then this pin moves to the fork's commit) | Encode, sample and decode as separate processes should equal one `generate`, the video and its sound; the GB10 check (Moving the pin) was not run yet when this row was written |
| `4c57e68` Merge upstream master 9496c7b into fugue (leejet 39 commits: Spark-Attn for Wan/LTX/H3, weight prefetch, Krea 2 reference conditioning, DGL templates), tag `fugue-2026-12-25` | (made in the fork; [PR 6](https://github.com/bmaltais/stable-diffusion.cpp/pull/6)) | Conflicts: Krea 2 vision references (the fork's `krea2edit` layout, no labels, runs for `image_labels=false`; upstream's labelled path otherwise), execution engine (both kept), attention dispatch (Sage rule plus SPARK), `ggml_extensions.cpp` (fork's conv2d/group_norm ops plus upstream's `sparse_attn_infer`), `lora.hpp` (upstream's fused-scale path dropped: the fork scales the rank-wide down projection), three docs; LoRA auto mode keeps INT8 on the runtime path and takes upstream's CPU-offload merge. ggml unchanged (`5db9ef6`). Klein 9B INT8 (staged too) and Krea 2 Edit with its LoRA pixel-identical to `c1e5870` on the 3090; MiniMax H3 t2v on the GB10 samples in the same time (151.5 s vs 152.5 s at 864x480, 124 frames) but pixels differ (deterministic per build; same scene and quality) |

Each fork commit's message says which Fugue commit it came from. New engine commits go on the fork alone; add a row
here with the fork's short hash.

### Changing the engine

```sh
git clone https://github.com/bmaltais/stable-diffusion.cpp ~/github/stable-diffusion.cpp
git -C ~/github/stable-diffusion.cpp remote add upstream https://github.com/leejet/stable-diffusion.cpp
git -C ~/github/stable-diffusion.cpp checkout fugue
# edit in the clone, then build the helper from it: only the files you touched recompile
FUGUE_SDCPP_SOURCE=~/github/stable-diffusion.cpp bin/build-helper cuda
```

1. Edit in the clone and build with `FUGUE_SDCPP_SOURCE` (it only passes `-DFETCHCONTENT_SOURCE_DIR_SDCPP`; a build
   without it afterwards goes back to the pinned tarball).
2. Commit on `fugue`, with the Fugue issue number in the subject and a line `Fugue: bmaltais/fugue#NNN`. Push.
3. Tag the commit `fugue-<date>` and push the tag. Bump the pin: `sdcpp_commit` and `sdcpp_sha256` in
   `CMakeLists.txt`, `_sdcpp` and its `sha256sums` entry in `packaging/PKGBUILD` (`tests/pins.sh` checks the two name the same commits and hashes; the local suite runs it as `packaging_pins`, and CI's Helper job too).
4. Add a row to the table above, and in the Fugue PR describe the behaviour; reviewers read the engine diff in the
   fork's own commits, not here.

### Upgrading upstream

Merge the new upstream commit into a branch off `fugue` (`git fetch upstream && git merge upstream/master`; never a
rebase, which would orphan the commits older pins name), resolve the conflicts, build with `-DSD_BUILD_TESTS=ON` and run
`ctest`, run the checks of [Moving the pin](#moving-the-pin), open a fork PR against `fugue` listing each conflict and
its resolution, merge it as a merge commit, and bump the pin to that merge commit (with the new ggml and CUTLASS
commits, below). Re-read the opt-in changes and the performance commits against the new commit: an upstream change can
make one of them moot or undo it (in the `b3319c0` merge, a new GEMM tile took Stream-K on Ampere again).

### Upstream's AI policy

leejet's `AGENTS.md` and `CONTRIBUTING.md` apply to pull requests sent to upstream, not to the fork. Only the owner
sends pull requests upstream: an agent works in the fork, never opens a PR to `leejet/stable-diffusion.cpp`.

## Opt-in changes (not stage seams)

The fork is stage hooks, plus these changes, which change behaviour only when an option is set and leave
upstream's output byte-identical when it is off (spec 8.10). Each is listed here with its upstream PR
and checked at every upstream upgrade.

| Option | What it does | Files | Upstream PR |
| --- | --- | --- | --- |
| `fugue.soft_mask` (bool, image) | Differential diffusion ([arXiv 2306.00950](https://arxiv.org/abs/2306.00950), written from the paper: its repository has no licence). A mask's gray is a change strength: a latent cell with value `m` is redrawn from step `i` of `k` when `m > (k - 1 - i) / k` and held to the start latent before | `config.h`, `api/options.cpp` (the option); `api/fugue_stage.cpp` (no threshold on `mask_pixels` when on, kept for an inpaint model; `soft_mask = true` on `sample`); `dgl/models/diffusion_prediction.h` (`blend_mask`), `dgl/ops/sampling.*`, `dgl/bindings/arguments.cpp`, `registration.cpp` (a defaulted `soft_mask` argument of `sample`) | not sent yet: [the description](../docs/differential-diffusion-upstream.md) is ready for the owner (#179) |
| `fugue.variation_seed` (int), `fugue.variation_strength` (0 to 1; image) | Variation seeds (#553): the start noise is `fugue::slerp(noise(seed), noise(variation_seed), strength)`, a per-batch-item spherical blend (ComfyUI_essentials' KSamplerVariationsWithNoise form), drawn from a second generator so `rng` keeps the main seed's stream; a variation seed equal to the seed is seed + 1. Strength 0: the program is unchanged. Image, edit and inpaint programs only (not hires, layered, HiDream-O1's `eta` noise is blended before the multiply, video) | `config.h`, `api/options.cpp` (the options); `api/fugue_stage.cpp` (`sampling_edits` rewrites `start`; the `fugue::slerp` operation) | not proposed |
| `fugue.init_video` (string, video; with `fugue.init_latent_in` / `_out` for a video) | Video to video: a YUV4MPEG2 clip is encoded with the VAE (or its latent is read) and replaces the start latent, and `strength` below 1 drops the first sigmas of the schedule (the high-noise pass of Wan 2.2 first), as image to image does. Not for LTX, MiniMax H3 (it follows a clip as a reference video instead), S2V or a latent upscale | `config.h`, `api/options.cpp` (the option); `api/fugue_stage.cpp` (`read_y4m`, `fugue::load_clip`, `base` and `sigmas` of the Wan program) | not sent yet; library `strength` for a video is read by LTX only upstream |

When an upstream PR is merged and the fork is rebased onto it, drop the commit.

## Warnings commit

One commit (`fix the upstream code the build warns about`) fixes what the helper's build warns about in upstream code, with
no change in behaviour, so the build stays warning-free: `.template` on dependent member-template calls
in `sageattention/attn_utils.cuh` (#174), hand-written UTF conversions instead of the deprecated
`std::wstring_convert` (`core/util.cpp`, `api/image_metadata.cpp`, same errors on invalid input), and
two GCC 16 `-Wstringop-overflow` false positives (`thirdparty/stb_image.h`: an explicit bound the code
already had; `conditioning/conditioner.hpp`: `reshape_` for the same `unsqueeze_`). Send them upstream with
the rest when the owner says so.

## Performance commits (#382)

The last commits of the fork make sampling faster and leaves the pictures alone, except
SageAttention, which the helper turns on (below). Each change is commented in the source. Numbers are
Klein 9B INT8 ConvRot on an RTX 3090, warm (models loaded), 6 steps at 1024x1024; an edit has three
1024x1024 references.

| Files | What it does | Pixels | Upstreamable |
| --- | --- | --- | --- |
| `model_loader.*`, `dgl/ops/sampling.cpp` | A lazy weight load during sampling is logged on its own line (`sampling loaded the model weights first`) and left out of `sampling completed` | identical | yes |
| `core/cuda/i8_gemm.cu`, `i8_gated_residual.cu` | No Stream-K for the int8 GEMMs on Ampere (sm_80/86); Ada and newer keep it from 8192 rows. Edit sampling 19.4 s -> 18.5 s | identical | yes |
| `core/ggml_extend.cpp` | With SageAttention, V is permuted and cast to F16 in one copy | identical | yes |
| `core/cuda/int8.cu` | A FLUX single block's linear2 input, `concat(attention, swiglu(linear1's MLP half))`, and its ConvRot quantize run as one kernel reading both in place: the activation and the concat are never written (`swiglu_concat_match`). Text to image 3.20 s -> 2.98 s, edit 16.3 s -> 15.3 s | identical | yes |
| `core/ggml_extend.cpp`, `core/ggml_extensions.*`, `core/cuda/group_norm.cu`, `CMakeLists.txt`, `registration.cu` | A group norm with its affine is one op (`sd.group_norm_affine`) where a kernel runs it, and the CUDA kernel takes the SiLU after it too: one pass instead of four, with ggml's sums and rounding. Elsewhere the ggml ops as before. VAE decode at 1024x1024 0.43 s -> 0.37 s | identical | yes |
| `core/cuda/conv2d_f16.cu`, `group_norm.cuh`, `core/ggml_extend.*`, `core/ggml_extensions.*`, `core/ggml_runner.*`, `model/common/*block.hpp`, `model/vae/auto_encoder_kl.hpp`, `CMakeLists.txt`, `registration.cu` | An AutoEncoderKL decoder's (FLUX.1/2, Z-Image, SD) 2D convolutions with their bias are one op (`sd.conv2d_f16`) run by a CUTLASS implicit-GEMM kernel (F16 in, F32 accumulate, NHWC, 120-145 TFLOPS on an RTX 3090 against ggml's 27). The nearest 2x upsample before a convolution is read in place, a residual ADD after one is folded into its output pass, and a group norm and SiLU before one hand it F16. Elsewhere, on other backends and for channels not in eights, ggml's convolution. The encoder keeps ggml's: its 0.20 -> 0.12 s would change an edit's picture to 37-38 dB through the DiT. Other VAEs (SeedVR2's, video VAEs) keep ggml's. Klein decode at 1024x1024 0.37 s -> 0.21 s; Z-Image's VAE too | 67-70 dB | yes |
| `dgl/models/vae.*` | A VAE keeps its encodes of the same pixels (content hashes, shape, posterior, tiling; at most 32 latents and 256 MB, dropped when its weights change or the context goes), only where the encode does not use the RNG (the FLUX.2 VAE). An edit's references are encoded once, not for every seed: -0.7 s a warm edit job | identical | yes |

SageAttention: on CUDA the helper adds `"sage_attn": true` to every context that does not set it
(`withDefaults` in `src/main.cpp`). The fork (`core/ggml_extend.cpp`) takes SageAttention only where
it beats flash attention: no mask, a head of 64 or 128, and no K/V range scaling (Z-Image scales K
and V and was 3% slower a step with it, so it keeps flash attention and its pictures are unchanged);
elsewhere flash attention as before. Text to image 3.38 s -> 3.20 s, edit 18.5 s -> 16.2 s; against flash attention
the pictures are 33-40 dB PSNR apart and look the same. A request that sends `"sage_attn": false` in
its context keeps flash attention.

## Moving the pin

The pin moves only on purpose (spec 8.10).

1. Merge the new upstream commit into the fork's `fugue` branch ([Upgrading upstream](#upgrading-upstream)).
   Keep the changes to the cut and its hooks: no change to sampling or model code, except the opt-in
   changes and the performance commits above. Re-read each one against the new commit: the template names the cut depends on (The
   seam), `blend_mask` and the `sample` arguments may have moved or changed. `SDCondition` is guarded by
   a `static_assert` in `fugue_stages.h`.
2. Tag the fork, then update the commits and hashes in `CMakeLists.txt` and `packaging/PKGBUILD` together (the fork's tag commit
   for the engine).
   `git ls-tree <new upstream commit> ggml thirdparty/cutlass` gives the ggml and CUTLASS commits;
   `curl -sL <tarball URL> | sha256sum` gives each hash.
3. Build, then check where the fork can break. The model families are stable-diffusion.cpp's
   to test. Run each stage as its own process:
   - Z-Image Turbo, plus one `generate` run with the same request: the pixels must be the same;
   - SDXL with a negative prompt (CLIP conditioning, two sets);
   - image-to-image from a latent (`vae_encode`, then `sample` with `init_latent`);
   - IP-Adapter, PhotoMaker or PuLID: at 3b12781 the library's generation API refuses their options (they are DGL-only
     upstream) and no Fugue node sends them; a conditioning file that holds their state is refused. If a node comes to
     need one, it needs its own stage work;
   - Wan (T2V) staged: encode, sample and decode as separate processes, and one `generate`
     run of the same request: the frames must be the same;
   - MiniMax H3 video staged (#1143): `encode`, `sample`, `decode` as separate processes against one `generate` of the same
     request (256x256, 22 frames, 24 fps, 2 steps, the turbo LoRA, a fixed seed), for text to video, a first and last frame
     (`params.init_image` and `params.end_image` in each stage) and a reference video with sound (`ref_video`,
     `ref_video_audio`): `video.y4m` and `audio.wav` must be byte for byte the same. The decode must read `audio_scale`
     from the latent file (`sound_latent` in `video_h3.dgl` is the binding it rewrites);
   - Wan 2.2 I2V the same way, with `"image"` in the encode and the sample and `params.init_image`
     (`{"image": PATH}`) in the `generate` run;
   - Wan video to video: `vae_encode` of a clip (`"video"`), `encode`, `sample` with `"init_latent"` and
     `strength` 0.6, `decode`, against one `generate` with `"init_video"` and the same `strength`: the
     frames must be the same, and differ from the clip (`run_video` in `fugue_stage.cpp` reads the clip,
     encodes it, replaces `base` and drops the first sigmas);

   - an inpaint model staged equals one `generate` run: `encode`, `vae_encode` (not used by an inpaint
     model, but the stage runs), `sample` with `"mask"`, `"image"` and `"init_latent"`, `decode`,
     against one `generate` with `params.init_image` and `"mask"`; the pixels must be the same (FLUX.1 Fill
     `fluxFillFP8_v10.safetensors`, SDXL Inpaint as `model_path` plus its `diffusion_model_path`).
     If the sample stops rebuilding `inpaint_condition` from its picture and mask, the FLUX.1 Fill pictures
     differ: that is the check that the cut keeps those statements. Also staged FLUX.2 Klein 4B with a mask and `init_latent` against `generate`;
   - soft mask (`fugue.soft_mask`, #179), FLUX.2 Klein 4B with a gradient mask: (1) off, the picture is
     the same as with the hunks' original expression, and a hard mask gives the same picture on or off;
     (2) on, with a gray mask: the picture changes smoothly with the gray (white redrawn, black kept),
     and staged (`encode`, `vae_encode`, `sample` with `"mask"`, `decode`) equals one `generate` run:
     the inpainting guard test below with `FUGUE_REAL_HELPER_SOFT=1` and a gray `FUGUE_REAL_HELPER_MASK`
     (`build/test_helper_provider aRealHelperInpaintsStagedAsInOneRun`);
   - the version names: `grep -rn 'definition.name' src/model/integrations/` at the new commit, and
     which of them set `traits.is_inpaint` (`sd.cpp`, `flux.cpp` at the pin): `isInpaintVersion` in
     `src/main.cpp` and the list above must be the same set.

   These need a GPU and model files, so they are run by hand, not in CI.

   Record of the move to 3b12781 (#356, RTX 3090, CUDA). Staged equals `generate`, byte for byte: Z-Image Turbo,
   Klein 9B, SDXL with a negative prompt, image-to-image (Klein 4B, SDXL), masked Klein 4B and 9B, soft mask, FLUX.1 Fill,
   SDXL Inpaint, Wan 2.2 T2V, I2V and video to video (which also differs from its clip). Through `--serve`: stages, `proj` and `vae` previews, cancel, upscale.
   **Not run:** Wan video to video on the old helper (so no old-against-new picture for it); the two `aRealHelper*` provider tests (so the soft-mask guard through them);
   `smoke-http.sh` and any `--serve-http` job; a `tae` preview with a real `taesd_path` (no such model here); a real
   out-of-memory; any picture from the Vulkan helper (built only); IP-Adapter, PhotoMaker, PuLID; the refusal of a
   conditioning file with adapter state (added after the GPU runs).
   **Accepted by the owner, old against new pictures:** Wan 2.2 T2V (22.0 dB) and I2V (32.3 dB) and SDXL Inpaint
   (54.1 dB) differ, cause not investigated. SDXL (37.3 dB) and SDXL image-to-image (43.6 dB) differ too. The likely cause, not
   isolated: upstream now applies CFG after scaling each branch (one SDXL step is byte-identical at CFG 1 and off by 2e-5 at CFG 7). Z-Image, Klein, the masks, FLUX.1 Fill
   and upscaling are byte-identical to the old helper.
4. Run the stages once through Fugue's provider, as the app does (`--serve`, models kept loaded):
   ```sh
   FUGUE_REAL_HELPER=$PWD/build-helper-cuda/fugue-helper-cuda \
   FUGUE_REAL_HELPER_REQUEST=params.json \
   build/test_helper_provider aRealHelperRunsTheStagesWarm
   ```
   `params.json` holds the generation options with their `context`, for example
   `{"prompt": "…", "width": 1024, "height": 1024, "sample.steps": 8, "sample.guidance.txt_cfg": 1,
   "context": {"diffusion_model_path": "…", "llm_path": "…", "vae_path": "…"}}`. Set
   `FUGUE_REAL_HELPER_KEEP=out.png` to keep the image: it is the same as the one-shot staged run's.
