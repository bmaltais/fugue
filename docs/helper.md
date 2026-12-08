# Portable helper tarballs

The generation helper (`fugue-helper`, stable-diffusion.cpp with Fugue's changes, [helper/README.md](../helper/README.md))
reaches a machine in three ways: the Arch packages (`fugue` holds the Vulkan helper, `fugue-helper-cuda` the CUDA one),
the aarch64 CUDA tarball for a DGX Spark ([helper/README.md](../helper/README.md#aarch64-cuda-asset-a-dgx-spark)), and, for the
AppImage and every other x86_64 distribution, these tarballs (issue #334):

| Release asset | For | Size (compressed) |
|---|---|---|
| `fugue-helper-cuda-x86_64-linux.tar.zst` | an NVIDIA GPU from the RTX 20 series on, with the host's driver | 589 MiB |
| `fugue-helper-vulkan-x86_64-linux.tar.zst` | any GPU with a Vulkan driver (AMD, Intel, NVIDIA) | 22 MiB |
| `fugue-helper-cpu-x86_64-linux.tar.zst` | no usable GPU (slow); `install.sh --helper cpu` | 18 MiB |

Each has its line in the release's `SHA256SUMS`.

## Getting one

`install.sh` does it on a host without pacman (it picks CUDA when an NVIDIA driver is present, else Vulkan when a Vulkan loader
is) and the in-app notice copies `install.sh --helper-only` for a host that has the AppImage already:

```sh
curl -fsSL https://raw.githubusercontent.com/bmaltais/fugue/main/install.sh | bash -s -- --helper-only
```

`--no-helper` skips it, `--helper cuda|vulkan|cpu` chooses, `--dry-run` shows the plan. By hand, from the release page:

```sh
sha256sum -c --ignore-missing SHA256SUMS   # in the folder with the download
mkdir -p ~/.local/share/fugue/helper
tar --zstd --strip-components=1 -xf fugue-helper-cuda-x86_64-linux.tar.zst -C ~/.local/share/fugue/helper
```

The AppImage's `AppRun` looks for `fugue-helper-cuda` (on an NVIDIA machine), then `-vulkan`, then `-cpu` in that folder
(`~/.local/lib/fugue`, `/usr/local/lib/fugue` and `/usr/lib/fugue` after it; [appimage.md](appimage.md)). Restart Fugue.

## What each holds

One folder, `fugue-helper-<backend>-x86_64-linux/`:

- `fugue-helper-<backend>`: the binary, stripped, built with `-DGGML_NATIVE=OFF` (no `-march=native`; ggml's AVX2, FMA and F16C
  CPU code, so a CPU from 2013 on). Its RUNPATH is `$ORIGIN/lib`.
- `fugue-helper.service`: the systemd user unit for a paired host.
- `lib/libgomp.so.1` (GCC's OpenMP runtime, which a minimal host lacks; GPLv3 with the GCC Runtime Library Exception) and
  `licenses/libgomp-copyright.txt`.
- OpenSSL, linked into the binary (Ubuntu 22.04's `libssl.a` and `libcrypto.a`, OpenSSL 3.0 with Ubuntu's security fixes; Apache-2.0,
  `licenses/OpenSSL-LICENSE-Apache-2.0.txt` and `licenses/OpenSSL-copyright.txt`). See "OpenSSL" below.
- CUDA only: `lib/libcudart.so.13`, `lib/libcublas.so.13`, `lib/libcublasLt.so.13` (CUDA 13.0.3, unmodified), and the NVIDIA licence
  with a note in `licenses/`. NCCL is not used (`-DGGML_CUDA_NCCL=OFF`: multi-GPU, and a library hosts lack).
- `lib/libonnxruntime.so.1`: ONNX Runtime 1.32.0's CPU build, for the 3D View's `image.reconstruct` (MIT,
  `licenses/onnxruntime-LICENSE.txt` and `onnxruntime-ThirdPartyNotices.txt`). See "ONNX Runtime" below.

Not inside, on purpose: the CA certificates (the host's `ca-certificates`), `libcuda.so.1` and every other NVIDIA driver library (the host's driver provides them; the driver must be
580 or newer, for CUDA 13.0), the Vulkan loader (`libvulkan.so.1`) and the GPU's Vulkan driver.
`bin/package-helper` fails the build when `ldd` finds any other library missing, or resolves a driver library on the build machine.

## How they are built

`bin/package-helper [--container] cuda|vulkan|cpu [outdir]` is the one script, for CI and for a local run (`--container` starts
podman, else docker; `FUGUE_JOBS` caps the compiles; the output goes to `~/.cache/fugue-package-helper/dist` (or the `outdir` argument) with its `SHA256SUMS` line).
The compiler cache and the downloaded tools live in `~/.cache/fugue-package-helper/ccache` for every build, native aarch64 included (`CCACHE_DIR` overrides; `XDG_CACHE_HOME` moves
both), outside the checkout, so removing a worktree keeps a 50-minute build's cache and tarball. Worktrees share the output folder, its `SHA256SUMS` and the downloads, so each is changed under a `flock` on a `.lock` file in it (tested by `tests/package_helper_lock.sh`): two runs at once wait for each other, neither loses a line. The build folder is
`build-package-<backend>/` in the checkout (`FUGUE_HELPER_BUILD_DIR`, read by `bin/build-helper`), so it never overwrites the native
`build-helper-<backend>/` that local GPU runs use. It runs `bin/build-helper` with the portable settings inside a container pinned in the script, then bundles, strips, checks
and packs:

| Backend | Image | Build tools |
|---|---|---|
| CUDA | `nvidia/cuda:13.0.3-devel-ubuntu22.04`, by digest | the image's `nvcc` 13.0 and GCC 11; CMake 3.31.12 (Kitware's tarball, sha256 pinned; Ubuntu 22.04 has 3.22 and the helper needs 3.25) |
| Vulkan | `ubuntu:22.04`, by digest | the LunarG Vulkan SDK 1.4.363.1 (sha256 pinned) for `glslc` and the headers (Ubuntu 22.04's are from 2022, older than ggml-vulkan wants), Ubuntu's `libvulkan-dev` to link the loader |
| CPU | `ubuntu:22.04`, by digest | CMake as above |

- **glibc floor 2.35.** The images are Ubuntu 22.04, the AppImage's own base ([appimage.md](appimage.md)), and the script fails if the
  binary needs a newer glibc. A host with an older one (Ubuntu 20.04, Debian 11, RHEL 8) cannot run them, nor the AppImage.
- **GPU architectures (CUDA).** `75-real;86-real;89-real;120-real;75-virtual`: machine code for Turing (RTX 20, GTX 16), Ampere
  (RTX 30), Ada (RTX 40) and Blackwell (RTX 50), and PTX of 75 that the driver compiles for any other card on first use (an A100, an
  H100: it works, with a slow first start). Pascal, Volta and older are not supported (CUDA 13 dropped them). Adding 80 and 90 for the
  data-centre cards is a one-line change to `cuda_archs`. The toolkit stays on 13.0, not a newer 13.x: PTX from a newer toolkit does not
  JIT on a 580 driver, the floor CUDA 13.0 sets (`kCudaMinDriver`). Every CUDA build (this tarball, the aarch64 one, the ONNX CUDA add-on)
  is CUDA 13.0, so one driver floor holds for all; `fugue pair` gives an x86_64 host with an older driver the Vulkan helper instead.
- **CI.** `.github/workflows/helper-tarballs.yml` runs the script on a hosted runner for each of the three backends, and for the
  aarch64 CUDA tarball on an arm runner. A `v*` tag
  adds the files and their `.sha256` files to the release `package.yml` makes (`release-sums.yml` writes and signs `SHA256SUMS`, [release.md](release.md)); a pull request that changes the script or the
  workflow builds them without uploading; a push to main that changes the helper, and a manual run on main, publish them to the
  rolling `helper-main` pre-release with a signed `SHA256SUMS` (`fugue pair --from-main`). The CPU and Vulkan tarballs are also
  unpacked in clean `ubuntu:22.04` (OpenSSL 3) and `fedora:latest` (OpenSSL 4) containers and checked with `helper/smoke-http.sh` and
  `helper/smoke-https.sh` (a real fetch over https); the CUDA one, which needs a driver to start, has its links checked there. The compiler cache (`.ccache`, with the
  downloaded tools; the workflow sets `CCACHE_DIR` and the output folder `dist` itself) is cached per backend.
- **Locally**: `bin/package-helper --container cuda` needs about 16 GB of disk for the image and a cold build takes the time under
  Sizes; later builds hit ccache. Nothing needs a GPU to compile.

## OpenSSL

The helper's `fetch` speaks https over OpenSSL (`src/http_get.h`). A binary that NEEDs `libssl.so.3` does not
start on a host with only OpenSSL 4 (`libssl.so.4`: Fedora 45, Arch; found with v0.1.0-test9), and one built against 4 would not start
on Ubuntu or Debian. So the tarballs link it statically (`-DFUGUE_HELPER_STATIC_OPENSSL=ON`, set by `bin/package-helper`), and
`bin/package-helper` fails when the binary NEEDs `libssl` or `libcrypto` or the build did not link the `.a` files. The Arch packages
built from source (`packaging/PKGBUILD`) link the system's OpenSSL as before; `fugue-helper-cuda` is the CUDA tarball repackaged, so it has
OpenSSL inside and depends on `ca-certificates`, not `openssl`.

A static OpenSSL carries the build distribution's paths (`OPENSSLDIR` `/usr/lib/ssl`), which other distributions do not have. So that
build (`src/tls_trust.h`):

- reads no configuration file (`OPENSSL_INIT_NO_LOAD_CONFIG` first thing in `main`): the host's `openssl.cnf` is written for the host's
  OpenSSL, perhaps another major version. TLS 1.2 and 1.3 need nothing from it: the default provider is built into libcrypto, and no
  engine or provider module is loaded from a folder.
- trusts `SSL_CERT_FILE` and `SSL_CERT_DIR` when either is set, else the first of `/etc/ssl/certs/ca-certificates.crt` (Debian, Ubuntu,
  Arch, Alpine), `/etc/pki/tls/certs/ca-bundle.crt` and `/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem` (Fedora, RHEL),
  `/etc/ssl/ca-bundle.pem` and `/var/lib/ca-certificates/ca-bundle.pem` (openSUSE), `/etc/ssl/cert.pem`, else the hashed folder
  `/etc/ssl/certs/`. With none a fetch fails with `no trusted certificates: none of ... (install the ca-certificates package, or set
  SSL_CERT_FILE)`, never by trusting everything.

| Option | Decision |
|---|---|
| Static `libssl.a` from Ubuntu 22.04's `libssl-dev` (chosen) | One binary for every host, nothing to resolve at start, the CA bundle is the host's. Ubuntu patches 22.04's OpenSSL 3.0 (upstream support of 3.0 ended in September 2026; Ubuntu's standard support runs to April 2027) and each build takes the current package (`package-helper` prints its version). About 2 MB more per tarball. |
| Bundle `libssl.so.3` and `libcrypto.so.3` in `lib/` | The same paths problem, plus a second copy of a soname the host may also load (`LD_LIBRARY_PATH` comes before RUNPATH). |
| A pinned OpenSSL 3.5 LTS built from source | Supported to 2030, but a build step and a pin to keep. Do it when the build images leave Ubuntu 22.04 (its OpenSSL is then gone). |
| No OpenSSL (another TLS library) | A second TLS stack to review for one client. |

Checked with the CPU tarball (2026-11-29): it starts and passes `helper/smoke-http.sh` and `helper/smoke-https.sh` (a real fetch from
huggingface.co, and a refused one with `SSL_CERT_FILE` naming no file) on `ubuntu:22.04` (OpenSSL 3.0.2), on `fedora:latest` (Fedora 45,
OpenSSL 4.0.3 only), with a malformed `openssl.cnf` at `OPENSSL_CONF` and `/usr/lib/ssl`, and with the host's `libssl` and `libcrypto`
deleted; with every CA bundle removed the fetch fails with the message above.

## ONNX Runtime (the 3D View)

`image.reconstruct` (VGGT, [helper/README.md](../helper/README.md#reconstruct-imagereconstruct-vggt)) runs through ONNX Runtime, which the
helper opens at run time (`FUGUE_ONNXRUNTIME`, then beside the binary, then `lib/`, then the system's). Where each target gets it:
`image.object3d` (TripoSplat, [helper/README.md](../helper/README.md#object-to-3d-imageobject3d-triposplat)) uses the same library, only
where it has the CUDA provider: of the targets below, Arch with `onnxruntime-cuda`.
`image.removebg` (BiRefNet, [helper/README.md](../helper/README.md#remove-background-imageremovebg-birefnet)) uses it too, on the processor or the card, so the
portable tarballs' CPU library runs Remove Background Mask on an ssh host or a pod with no pack and no Python.
`image.segment` (SAM 2.1, [helper/README.md](../helper/README.md#select-subject-imagesegment-sam-21)) the same for Segment by Points or Box, with the bundle unpacked once from its `.zip`.
`image.find` (GroundingDINO, [helper/README.md](../helper/README.md#find-by-text-imagefind-groundingdino)) the same for Find by Text, with BERT's vocabulary compiled into the helper.
`image.removeobject` (LaMa, [helper/README.md](../helper/README.md#remove-object-imageremoveobject-lama)) and `image.depth` (Depth Anything V2, [helper/README.md](../helper/README.md#depth-estimate-imagedepth-depth-anything-v2)) the same for Remove Object (LaMa Fill) and Depth Estimate.

| Target | Build (headers) | Run time |
|---|---|---|
| Arch (`fugue`, `fugue-helper-cuda`), x86_64 | `depends_x86_64=('onnxruntime>=1.26')` (a hard dependency; any variant) | the user's `onnxruntime-cuda` (on the card) or `onnxruntime-cpu` (the card variant is an `optdepends`); nothing bundled, so the binary CUDA package drops the tarball's copy |
| Arch, aarch64 | none: Arch Linux ARM has no onnxruntime | no reconstruct |
| x86_64 tarballs (AppImage, other distributions) | 1.32.0 from NuGet | the CPU build in `lib/`, on the processor |
| aarch64 CUDA tarball (DGX Spark) | 1.32.0 from NuGet | the aarch64 CPU build in `lib/`, on the processor |

- **Source.** `bin/package-helper` downloads Microsoft's NuGet package `Microsoft.ML.OnnxRuntime` (pinned version and sha256, about
  184 MB, kept with the other tool downloads): its `build/native/include` headers and its `runtimes/linux-{x64,arm64}/native/libonnxruntime.so`,
  copied unmodified as `lib/libonnxruntime.so.1` (its soname). The release tarballs on github.com/microsoft/onnxruntime would be smaller, but
  that repository answered 404 on 2026-11-30; NuGet is Microsoft's own channel for the same builds.
- **Version.** The headers set the oldest library the helper accepts (the C API version), so a tarball's helper loads 1.32.0 or newer and refuses an older
  library (Arch's 1.29 through `FUGUE_ONNXRUNTIME`: "older than this helper was built for"). 1.32 is the newest release, chosen because
  1.26 failed to load GroundingDINO fp16 on the processor and ran LaMa at half 1.32's speed (2026-12, real-model checks). The Arch packages
  build against Arch's own headers and keep taking its library. Move the version in `bin/package-helper`.
- **Why the CPU build in the tarballs.** The GPU build adds about 370 MB unpacked (its CUDA provider alone is 344 MB) and needs cuDNN 9
  (about 1 GB more), which few hosts outside Arch have; a reconstruct is one run per photo (the node keeps the cloud), so the processor's
  minute is acceptable (1.26.0's CPU build on a 12-thread Ryzen 5 5600X: 50 to 90 s with other work running, 2026-11-30; 1.32's took
  24 to 57 s in the same runs). The CPU library adds about 7 MB to each tarball's download and 23 MB unpacked (aarch64: 6.6 MB and 20 MB); the CUDA tarball built
  with it on 2026-11-30 was 627 MB. A user with a GPU build of ONNX Runtime (1.32 or
  newer, with cuDNN 9) points `FUGUE_ONNXRUNTIME` at its `libonnxruntime.so.1`; Device `auto` then runs on the card.
- **cuDNN.** NVIDIA's cuDNN licence (Supplement) lets an application redistribute the runtime `.so` files, unmodified and incorporated in the
  application. Fugue ships none: the tarballs use the processor.
- **aarch64 GPU.** pip's `onnxruntime-gpu` 1.32 has an aarch64 wheel (CUDA 13); a DGX Spark with cuDNN 9 could use its library through
  `FUGUE_ONNXRUNTIME` (not tried).

## The ONNX CUDA add-on: where the helper finds it, and what it does without it

The add-on (`fugue-helper-onnx-cuda-<arch>-linux.tar.zst`, built by `bin/package-onnx-cuda`) is a folder with `lib/` (ONNX Runtime's GPU
build, its CUDA provider, cuRAND, NVRTC and cuDNN 9), `licenses/` and `manifest.json`. The CUDA runtime and cuBLAS (`libcudart.so.13`,
`libcublas.so.13`, `libcublasLt.so.13`) are not in it since add-on 2 (2026-12-07; 0.7 GB instead of 1.1 GB on x86_64): they are the helper's
own. Every CUDA helper links them, so they are loaded before ONNX Runtime opens: the x86_64 tarball's `lib/` (CUDA 13.0 since #1050), the
aarch64 helper the host's CUDA 13. The provider's `RUNPATH` is `$ORIGIN:$ORIGIN/../../lib` (the add-on's own folder, then the helper's
`lib/`). A helper without them (an x86_64 tarball from before CUDA 13, whose `lib/` has `libcublas.so.12`) cannot run the add-on: the
install refuses it before the download ("the helper here is older than the ONNX CUDA add-on ...: update the helper first"), and such a helper
with an add-on 2 placed by hand says "this helper has no libcublas.so.13 for the ONNX CUDA add-on (it needs a CUDA 13 helper); update the
helper, or use the processor". The helper finds it, once, here
(`helper/src/onnx_addon.h`):

1. `FUGUE_ONNXRUNTIME` at the add-on's `lib/libonnxruntime.so.1` (the folder must hold `libonnxruntime_providers_cuda.so`; a CPU library there is no add-on), else
2. `onnx-cuda/lib/libonnxruntime.so.1` beside the helper binary (`<helper-dir>/onnx-cuda/`; unpack the tarball there).

Without an add-on the order is what it was (`FUGUE_ONNXRUNTIME`, beside the binary, its `lib/`, the system's) and cuDNN comes from the system
(Arch's `onnxruntime-cuda`). With one, before the provider loads, the helper checks that the driver speaks the add-on's CUDA
(`manifest.json` `cuda_major` against `cuDriverGetVersion` of `libcuda.so.1`: CUDA 13 needs driver 580 or newer), then opens the helper's
cudart and cuBLAS (cuBLASLt first) by soname, which gives the copies already loaded, and the add-on's cuRAND and cuDNN **by full path**, so a
cuDNN of the system never takes their place; the provider's `RUNPATH` finds the rest in the same folder.

**Installing it on a host.** `fugue pair`, the host updates ("Update <host>") and a RunPod start put it beside the helper
(`src/engine/onnx_addon.h`, `pairing.cpp`), on a release install only, **last**: after the helper is switched, running, checked and its marker
removed, so a slow or failing download can never cancel the run or put the helper back. The host is read in the same ssh read as before: the NVIDIA
driver (`nvidia-smi --query-gpu=driver_version`) and the add-on in place (`onnx-cuda/manifest.json`, and `onnx-cuda/.tarball-sha256`, the sha256 of the
tarball the install unpacked). It is installed when the host has an NVIDIA card, the driver is 580 or newer (CUDA 13), the signed `SHA256SUMS` of the
release lists the add-on for the host's architecture, and that sha256 is not the one stamped there. An older driver skips it with the warning "driver
N is too old for the ONNX CUDA add-on (needs 580)"; no card, nothing (a release helper install needs a card anyway). The host downloads it itself with
the tools the helper install already needs (curl, tar, zstd; no Python), into a `mktemp -d` folder (`onnx-cuda.tmp.XXXXXX`) in the helper's folder (the
target's disk, not a small `/tmp`; a stale one older than three hours is removed), after checking the free space there (about 4 GB, 6 GB when it
replaces one; less is a note "not enough free space: needs about N GB"). The download has a hard cap (`curl --max-time`, 25 minutes; a RunPod start
gives it what is left of its ready limit, and none when under 2 minutes). It checks the signed sha256, unpacks, checks the add-on's manifest and
libraries, and only then swaps with **two renames**: the old `onnx-cuda/` moves into the temp folder, the new one takes its place, and the first is
put back if the second fails. A failure at any point before the swap leaves the old add-on untouched. In the milliseconds between the two renames
there is no `onnx-cuda/`: a helper that starts loading it then finds none (`device auto` runs that job on the processor, `cuda` fails plainly); a
helper that has already opened the old libraries keeps them (the files stay mapped). The helper opens ONNX Runtime once, at its start (the
client's describe asks what it can run, which opens it), and a second ONNX Runtime in one process is unsafe. So a helper that was running when
an add-on was installed or reinstalled (a different file: device and inode) runs each ONNX job that may use CUDA (device `cuda`, or `auto` where a
CUDA device shows; object3d always) in a child process of its own, `fugue-helper --run-job`, which loads the new add-on; it logs "ONNX CUDA
add-on installed since start: CUDA ONNX jobs run in a new process each" once and "<op> runs in process <pid>" per job. Nothing restarts and the
client changes nothing: the job's progress, cancel, outputs, kept blobs and linked jobs are the parent's as before. Each such job pays about 0.6 s
of process and CUDA start, and segment's embeddings cache is not kept between them; a child that runs out of memory is tried once more after the
parent frees its loaded models. describe offers object3d once the add-on is there and a device shows, and the plain ONNX ops once the add-on
is there even when ONNX Runtime did not open in the helper (a child runs them). The client asks describe again at each run, so the next run
sees them. A helper started after the swap loads
the add-on itself and runs every job in-process.
The step is optional: a failure (no space, a bad download, a tarball that is no add-on, a stop) is a note ("The ONNX CUDA add-on was not installed
(...); ONNX ops run on the processor until it is installed" or "the add-on already there stays in use"), never a failed pairing, and the cancelling
of the run (a RunPod ready limit, Ctrl-C) cannot undo a helper that is running. The result of `fugue pair` carries `onnx_cuda_addon` (`state`:
installed, outdated, not_installed, not_needed, driver_too_old, not_in_release; `text`: "ONNX CUDA add-on: installed v1, ONNX Runtime 1.32.0");
the Providers row data (`HostUpdates`) gets the notes as its hint and the status as `onnxAddon`; a RunPod start says the notes in its progress.
`--uninstall` removes the add-on with the helper.

In the window the add-on installs in the background (#997): a RunPod pod is Ready, and an ssh host is Done, when the helper answers; the add-on
follows on a worker of its own (`engine/addon_install.h`, one seam for both, state in `engine/host_addon.h`), under its own cap. A run's job
of an op that runs on it (`capabilityNeedsOnnxAddon`: depth, remove background, segment, find by text, 3D object, remove object, 3D reconstruct; never one with device `cpu`) waits for an
install in flight and shows its progress on the node; no other job waits, and this computer never does. If the install failed, or could not be
tried for want of time, the node asks once for the run (size, time): yes installs it and the node goes on, no fails a device `cuda` node plainly (a device `auto` node runs on the processor). A host
that cannot run it (driver too old, no add-on in the release) fails a node set to device `cuda` with the reason; with device `auto` the run goes on and the
helper falls back to the processor, saying why in its log, as it did before the add-on was a window step. A no to the offer is remembered for the run's host. `fugue pair`
has no window and installs inline as before. A pod's end, and a host that is removed or whose helper is being updated, reset its add-on state.

On the command line (fugue#997 RunPod check): `fugue runpod start` waits for the pod's add-on before it exits (a process that ended first stopped
the install), with the download as one line rewritten in place on a terminal, and ends with how it went; a failed add-on leaves the pod Ready and
says so. Run on a ready pod, `fugue runpod start` rents nothing: it reads the pod and installs the add-on when it is missing; when that fails
(no key, no ssh, a pod an older Fugue started without ssh) it warns and still reports the pod and succeeds. Where the add-on ended is recorded in
`runpod.json` (`addon`: installed, failed, unusable; `addon_note`), so a later `fugue run` on the pod knows it: a device cuda step that needs a
missing one fails before its job is sent (`onnx_addon_missing`, with `fugue runpod start --provider <name>` as the hint); a device auto step runs
on the pod's processor. In the window, a pod recorded as "failed" is offered, and a yes runs the same look and install. A process that finds
another Fugue on this computer installing the add-on on the pod (it holds the pod's install lock) leaves it, and its record, to that one, and
counts it as installing until that lock is free (a waiting node keeps waiting); then it reads what that install recorded, which is written
before the lock goes. The look at the lock never takes it (it reads the holder's pid, as QLockFile judges a stale lock). The pod log ends the add-on with "The
ONNX CUDA add-on is installed on the pod." or the reason it was not.

A CUDA that cannot start (a library missing from `lib/`, the driver too old) is one plain sentence, not a Conv node's error: `device cuda`
fails with `input_invalid` ("cuDNN is missing for ONNX Runtime's CUDA provider; install the ONNX CUDA add-on, or use the processor", "the NVIDIA driver is
too old ... update the driver to 580 or newer"), and `device auto` runs on the processor and says the same in one log line. The check runs
once per job in `cudaProviderOrFail` (`helper/src/ops/onnx_support.h`), so all seven ops share it. What the add-on needs at run time on a
card: see the list in `bin/package-onnx-cuda` (libraries never loaded by any op are left out).

## The CUDA libraries and their licence

The CUDA tarball redistributes NVIDIA's runtime and cuBLAS under the CUDA Toolkit EULA (`licenses/NVIDIA-CUDA-EULA.txt` is
the `copyright` file of the toolkit's packages, the same text). Section 2.2 of it says:

> The portions of the SDK that are distributable under the Agreement are listed in Attachment A.

Section 2.3:

> Those portions of the SDK designed exclusively for use on the Linux or FreeBSD operating systems [...] may be copied and
> redistributed for use in accordance with this Agreement, provided that the object code files are not modified in any way
> (except for unzipping of compressed files).

and Attachment A (2.6) lists, for Linux, "CUDA Runtime: libcudart.so, libcudart_static.a, libcudadevrt.a" and
"CUDA BLAS Library: libcublas.so, libcublasLt.so, libcublas_static.a, libcublasLt_static.a", "including certain variations of
these files that have version number or architecture specific information embedded in the file name" (`libcudart.so.13`).
So the three files are copied byte for byte (`cp -L`, no `patchelf`, no strip) and the helper binary is the application
that carries them; the tarball is not the toolkit as a stand-alone product (1.2, limitation 2). `libcuda.so` is not on the list
and is never shipped. The CUDA build image's own licence (NGC Deep Learning Container License) covers the image, not the files taken
from it.

## Sizes and times

First local build, 2026-11-26 (12 cores shared with other jobs, `-j8` under `nice`, cold ccache, rootless podman):

| Tarball | Compressed | Unpacked | Cold build |
|---|---|---|---|
| CUDA | 614 MB (586 MiB) | about 1.05 GB (`libcublasLt` alone is 750 MB, `fugue-helper-cuda` 200 MB) | about 50 minutes (209 CUDA files, 4 architectures); the same on a 4-core hosted runner is untimed and expected near 2 hours, inside the 6 hour limit |
| Vulkan | 23 MB | about 89 MB | about 10 minutes |
| CPU | 16 MB | about 46 MB | under 1 minute after the Vulkan build (the engine's objects hit ccache) |

A rebuild with a warm ccache takes seconds. Changing a compile flag (an architecture, `GGML_CUDA_NCCL`) misses every CUDA object.
Adding 80 and 90 to `cuda_archs` adds about a third to the CUDA build and about as much to the download, for data-centre cards that
the PTX already runs; they were left out.

## Checked

CUDA tarball unpacked into a clean `ubuntu:22.04` container's `~/.local/share/fugue/helper` with the AppImage's host libraries
installed (the list in [appimage.md](appimage.md)) and the GPU passed through (`podman run --device nvidia.com/gpu=all`): the
v0.1.0-test5 AppImage found `fugue-helper-cuda` through `AppRun` and ran the FLUX.2 Klein 4B template to a 1024 x 1024 picture in
about 50 s (models loaded from the folder, RTX 3090). The Vulkan and CPU helpers start in a clean `ubuntu:22.04` and pass
`helper/smoke-http.sh`.
