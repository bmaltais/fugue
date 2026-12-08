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
- `lib/libonnxruntime.so.1`: ONNX Runtime 1.32.0 for the seven ONNX ops (MIT, `licenses/onnxruntime-LICENSE.txt` and
  `onnxruntime-ThirdPartyNotices.txt`): the CPU build in the Vulkan and CPU tarballs; in the CUDA tarballs the GPU build with its CUDA
  provider, cuRAND, NVRTC and cuDNN 9 beside it. See "ONNX Runtime" below.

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
  JIT on a 580 driver, the floor CUDA 13.0 sets (`kCudaMinDriver`). Every CUDA build (this tarball, the aarch64 one, and the ONNX Runtime CUDA
  libraries in both) is CUDA 13.0, so one driver floor holds for all; `fugue pair` gives an x86_64 host with an older driver the Vulkan helper instead.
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

## ONNX Runtime (the ONNX ops)

Seven ops run through ONNX Runtime, which the helper opens at run time: `image.removebg` (BiRefNet), `image.segment` (SAM 2.1),
`image.find` (GroundingDINO), `image.removeobject` (LaMa), `image.depth` (Depth Anything V2), `image.reconstruct` (VGGT) and
`image.object3d` (TripoSplat, the card only); each is in [helper/README.md](../helper/README.md). The helper tries, once, in this order
(`helper/src/onnx_libraries.h` `onnxRuntimeCandidates`): `FUGUE_ONNXRUNTIME`, `libonnxruntime.so.1` beside the binary, the one in its
`lib/`, then the system's.

| Target | Build (headers) | Run time |
|---|---|---|
| Arch from source (`packaging/PKGBUILD`), x86_64 | `depends_x86_64=('onnxruntime>=1.26')` (any variant); the package then asks for the minor version it was built with | the user's `onnxruntime-cuda` (on the card) or `onnxruntime-cpu` |
| Arch binary `fugue-helper-cuda`, x86_64 | 1.32.0 from NuGet (the CUDA tarball repackaged) | the tarball's GPU build in `/usr/lib/fugue/cuda/lib`, on the card (its own folder, so the Vulkan helper in `/usr/lib/fugue` keeps the Arch one) |
| Arch, aarch64 | none: Arch Linux ARM has no onnxruntime | no ONNX ops |
| x86_64 CUDA tarball (AppImage, other distributions, ssh hosts, pods) | 1.32.0 from NuGet | the GPU build in `lib/`, on the card |
| aarch64 CUDA tarball (DGX Spark) | 1.32.0 from NuGet | the aarch64 GPU build in `lib/`, on the card |
| x86_64 Vulkan and CPU tarballs | 1.32.0 from NuGet | the CPU build in `lib/`, on the processor (no `image.object3d`) |

- **Source.** `bin/package-helper` downloads, each pinned by version and sha256 in `helper/onnxruntime.pins` (the one list; `fugue pair
  --build` fetches the same files on the host, spec 8.7): Microsoft's NuGet package `Microsoft.ML.OnnxRuntime`
  (the headers, and the CPU library of the Vulkan and CPU tarballs); for the CUDA tarballs ONNX Runtime's GPU build (x86_64: NuGet
  `Microsoft.ML.OnnxRuntime.Gpu.Linux`; aarch64: the PyPI wheel `onnxruntime-gpu` manylinux_2_34) and NVIDIA's CUDA 13.0 and cuDNN 9.29
  redistributable archives (cuRAND, NVRTC, cuDNN). All are copied unmodified, except that the CUDA provider's `RUNPATH` is set to
  `$ORIGIN` (`bundle_onnx_cuda`). The script fails unless `ldd` resolves every library in `lib/` inside `lib/` (glibc, the compiler
  runtime, zlib and the driver excepted; on aarch64 also the host's CUDA runtime and cuBLAS).
- **Version.** The headers set the oldest library the helper accepts (the C API version), so a tarball's helper loads 1.32.0 or newer and
  refuses an older library (Arch's 1.29 through `FUGUE_ONNXRUNTIME`: "older than this helper was built for"). 1.32 was chosen because 1.26
  failed to load GroundingDINO fp16 and ran LaMa at half 1.32's speed (2026-12). Move the version in `helper/onnxruntime.pins`.
- **CUDA in the CUDA tarballs (owner, 2026-12-08; fugue#1057).** All seven ops run on the card with nothing else to install. This
  replaced the separate ONNX CUDA add-on (a 0.7 GB second download beside the helper, 2026-12-06 to 2026-12-08) at the cost of a larger
  CUDA download (sizes below). The CUDA runtime and cuBLAS are the helper's own (x86_64: in `lib/`; aarch64: the host's CUDA 13), already
  in the process when ONNX Runtime opens. Before the provider loads, the helper opens NVRTC, cuRAND and cuDNN from the folder of the ONNX
  Runtime that opened, **by full path** (`cudaPreload`), so a system cuDNN never takes their place; a system ONNX Runtime with none beside
  it gets cuDNN from the loader's search (Arch's `onnxruntime-cuda` needs it in the global scope). A helper folder left from the add-on
  (`<helper-dir>/onnx-cuda/`) is ignored, and the next helper install or update removes it.
- **Left out of `lib/`**, as no op loaded them (`LD_DEBUG=libs` on every op, 2026-12-06/07): cuFFT, nvJitLink, nvblas and `libcudnn_adv`
  (cuDNN's RNN and attention API). NVRTC stays (on x86_64 with its `.alt` build; NVIDIA's aarch64 archive has none): cuBLASLt, cuDNN and
  the provider compile kernels at run time on a card the precompiled ones miss.
- **Licences.** ONNX Runtime is MIT. NVIDIA's cuDNN licence (Supplement) and the CUDA Toolkit EULA's Attachment A let an application
  redistribute the runtime `.so` files unmodified and incorporated in it (`licenses/cudnn-LICENSE.txt`, `libcurand-LICENSE.txt`,
  `cuda_nvrtc-LICENSE.txt`). `licenses/README` in both CUDA tarballs names each file of `lib/`, where it comes from and its licence; it is
  written from `lib/` itself (`write_cuda_readme` in `bin/package-helper`), so the aarch64 one says the CUDA runtime and cuBLAS are the host's.

A CUDA that cannot start (a library missing from `lib/`, the driver too old) is one plain sentence, not a Conv node's error: `device cuda`
fails with `input_invalid` ("cuDNN is missing for ONNX Runtime's CUDA provider; reinstall the CUDA helper, which carries it, or use the
processor", "the NVIDIA driver is too old for this CUDA; update the driver (580 or newer for CUDA 13)"), and `device auto` runs on the
processor and says the same in one log line. The check runs once per job in `cudaProviderOrFail` (`helper/src/ops/onnx_support.h`), so
all seven ops share it.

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

With ONNX Runtime's GPU build and its CUDA libraries in `lib/` (2026-12-08), the x86_64 CUDA tarball is 1.23 GB (2.2 GB unpacked; cuDNN alone
is 770 MB of it). On the 3090 (driver 620, beside a system CUDA 13.5, cuDNN 9.28 and ONNX Runtime 1.29) every ONNX op ran on the card from that
tarball, each library mapped from its `lib/` (`LD_DEBUG=libs`), one cold run each on a 512 x 384 picture: removebg 0.85 s, segment 0.40 s,
find 2.9 s, removeobject 0.62 s, depth 0.44 s, reconstruct 0.75 s, object3d 12 s (8 steps); each session took 0.2 to 7 s more.

A rebuild with a warm ccache takes seconds. Changing a compile flag (an architecture, `GGML_CUDA_NCCL`) misses every CUDA object.
Adding 80 and 90 to `cuda_archs` adds about a third to the CUDA build and about as much to the download, for data-centre cards that
the PTX already runs; they were left out.

## Checked

CUDA tarball unpacked into a clean `ubuntu:22.04` container's `~/.local/share/fugue/helper` with the AppImage's host libraries
installed (the list in [appimage.md](appimage.md)) and the GPU passed through (`podman run --device nvidia.com/gpu=all`): the
v0.1.0-test5 AppImage found `fugue-helper-cuda` through `AppRun` and ran the FLUX.2 Klein 4B template to a 1024 x 1024 picture in
about 50 s (models loaded from the folder, RTX 3090). The Vulkan and CPU helpers start in a clean `ubuntu:22.04` and pass
`helper/smoke-http.sh`.
