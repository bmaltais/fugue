# AppImage

`Fugue-<version>-x86_64.AppImage` is Fugue for Linux distributions other than Arch (issue #202). One file is the
window and the command line: started with no argument, or with a `.fugue` file, it opens the window; started with
a command (`Fugue.AppImage run flow.fugue`, `--version`, `pack add`, `skill install`) it is the CLI, because the
binary decides that itself (`src/cli/args.cpp`). It is built by `.github/workflows/appimage.yml` with
`packaging/appimage/build-appimage.sh`, from the same sources as the pacman package.

## Decisions

| Question | Decision | Rejected, and why |
|---|---|---|
| Bundling tool | linuxdeploy + linuxdeploy-plugin-qt (MIT), then appimagetool and the type2 runtime. It is what Qt AppImages use, it walks the Qt plugins and the QML imports, and it needs no source change. | `linuxdeployqt`: Qt 6 and new glibc support lag, and it refuses to build on a newer host than its target. Hand-copying libraries with `ldd`: that is linuxdeploy's job, with an exclude list we would have to keep. `appimage-builder`: unmaintained. StartAppImage (the owner's repo) only installs and updates AppImages, it builds none, so there was nothing to reuse but its release-asset naming: `Fugue-<version>-x86_64.AppImage` is what it picks for a CPU. |
| Build base | Ubuntu 22.04 container (glibc 2.35, the oldest Qt 6.12 supports); runs on Ubuntu 22.04+, Debian 12+, Fedora 36+ and anything newer. | Building on the runner's Ubuntu 24.04: raises the glibc floor for no gain. Ubuntu 20.04: Qt 6.12 does not run there. |
| Qt | Qt 6.12.1 from aqtinstall 3.3.0 (it reads the version list from download.qt.io, so it installs releases newer than itself: it installed 6.11.2 in the first CI run; modules qtmultimedia, qtimageformats, qtshadertools). The app needs Qt 6.12 (`setExternalSingletonInstance`, see [aarch64-ci.md](aarch64-ci.md)); 6.11 lacks it too, and no Ubuntu release has 6.12 (22.04 has 6.2, 24.04 6.4, 26.04 6.10). aqtinstall checks every archive against the checksums download.qt.io publishes. | Distro Qt: too old to compile. Building Qt from source: an hour or more per run. The Qt online installer: needs an account. |
| CMake | Kitware's 3.31.12 release tarball (sha256 in the workflow, cached by version), first on `PATH`; the workflow prints `cmake --version`. Qt 6.12's CMake package refuses anything older than 3.25 and Ubuntu 22.04 has 3.22. | Setting `QT_FORCE_MIN_CMAKE_VERSION_FOR_USING_QT`: runs Qt's package on a CMake it does not support. The distro's `cmake` from pip or a PPA: not pinned by hash. |
| QML imports | `linuxdeploy-plugin-qt` scans QML for imports, but Fugue's QML and its own module (`import Fugue`) are compiled into the binary, so there is nothing to scan and the plugin fails on `Missing qml module: Fugue`. It scans `packaging/appimage/qml-imports/imports.qml` instead, a list of the Qt modules the app imports; `check-qml-imports.sh` (run in CI and by the build) fails when `src/` imports a Qt module that is not listed. | Pointing it at `src/`: fails on `Fugue`. Pointing `QML_MODULES_PATHS` at the build tree's `Fugue/` folder: it would try to deploy a module that is already in the binary. |
| Video and audio | Qt Multimedia's FFmpeg backend (the player on a video or song node) is linked against VA-API and X11 libraries. They are host libraries and are not bundled (`libva*`, `libvdpau*` are deleted from the AppDir). A host without `libva` (a server or a minimal install; every desktop with Mesa has it) cannot load the backend: the players show an error, and the rest of Fugue works. Install `libva2` (Debian, Ubuntu) or `libva` (Fedora) to fix it. | Bundling libva: it looks for its drivers in the build distribution's folder, so it would find none on Fedora (`/usr/lib64/dri`) and VA-API would stay unused there; it would also hide a missing host driver. Dropping the backend: no video or audio at all. |
| libvips | Built from the pinned 8.18.7 tarball (sha256 in the workflow) with meson in the build container, only JPEG, PNG, WebP, TIFF, HEIF/AVIF, GIF, lcms and exif, no modules, GUI, introspection, docs or tests; cached by version. The app needs 8.15 or newer (`VImage::clamp`, `VIPS_FOREIGN_KEEP_*`) and Ubuntu 22.04 ships 8.12. `build-appimage.sh` refuses an older libvips and checks the bundled copy is the one it built against. | An Ubuntu 24.04 base (libvips 8.15): raises the glibc floor to 2.39 and still pins nothing. Bundling the Ubuntu 22.04 libvips: too old to compile. |
| OpenSSL | Never bundled, and `fugue` links none: the Ed25519 check of a helper download's SHA256SUMS (engine/release_signing.cpp) is the vendored Monocypher (`src/engine/third_party/`), so a host with only OpenSSL 4 (`libcrypto.so.4`, Fedora 45) starts it; when it linked `libcrypto.so.3` (#781, v0.1.0-test9) it did not start there, and `build-appimage.sh` now fails when `usr/bin/fugue` lists libssl or libcrypto as NEEDED. Qt's TLS backend loads the host's `libssl` at run time; a bundled libcrypto from the build's Ubuntu 22.04 would be loaded first and a newer host libssl would then fail to load against it (no TLS at all). The script deletes `libssl*` and `libcrypto*` from the AppDir, so both are the host's, as for the helper tarballs. | Bundling both: the certificate paths would be Ubuntu's, not the host's. Linking libcrypto for the signature check: ties the app's start to one OpenSSL soname. |
| GPU stack | Never bundled. The host provides libGL/libEGL, the Vulkan loader and its drivers, Mesa. The script deletes `libvulkan`, `libGL*`, `libEGL`, `libOpenGL`, `libgbm`, `libdrm`, `libnvidia*`, `libcuda*`, `libLLVM`, `libwayland-*` from the AppDir after linuxdeploy. | Bundling Mesa or the loader: breaks on any machine whose driver differs. |
| Bundled | Qt 6.12 and its xcb and Wayland (`libqwayland.so`, in Qt's base package: no aqt module) platform plugins, imageformats (WebP), the QtMultimedia FFmpeg backend with the FFmpeg libraries Qt ships, libvips and the libraries it pulls in (libarchive too), the bundled templates, `examples/demo.fugue`, the icons, the `.desktop` and the MIME types. | System ffmpeg/openslide: libvips brings what it links; nothing else uses them. |
| Environment | No `LD_LIBRARY_PATH` and no `QT_*` variable: linuxdeploy writes a RUNPATH and `usr/bin/qt.conf` points Qt at `usr/plugins` and `usr/qml`. A variable would leak into the programs Fugue starts (nodes, `uv`, a pack's tools) and break them against the bundled libraries. `AppRun` is a short `sh` script. | The default AppRun with plugin hooks: it exports the Qt paths for every child process. |
| Helper | The AppImage ships no `fugue-helper-*`; the release has them as separate downloads (`fugue-helper-cuda-x86_64-linux.tar.zst`, `-vulkan-`, `-cpu-`, built by `.github/workflows/helper-tarballs.yml`, [helper.md](helper.md)). `install.sh` fetches the right one on a host without pacman (CUDA with an NVIDIA driver, else Vulkan with a Vulkan loader) and unpacks it into `$XDG_DATA_HOME/fugue/helper`. `AppRun` sets `FUGUE_HELPER` (unless the user did) to the first of `fugue-helper-cuda` (NVIDIA hosts only), `-vulkan`, `-cpu` found in `$XDG_DATA_HOME/fugue/helper`, `~/.local/lib/fugue`, `/usr/local/lib/fugue`, `/usr/lib/fugue` (`FUGUE_HELPER_DIRS` replaces the list), and marks its pick with `FUGUE_HELPER_FROM_APPRUN=1` so the window's CUDA offer is hidden only for a helper the user named. Without one, Fugue still uses its other providers (model servers, SSH hosts and paired helpers, RunPod, cloud services). `CudaHelperNotice` offers the CUDA tarball (the `install.sh --helper-only` line) instead of `sudo pacman -S fugue-helper-cuda` when running from an AppImage or without pacman. | Shipping the Vulkan helper inside the AppImage: it adds the stable-diffusion.cpp build (the Vulkan SDK, the pinned tarballs) to a job that is already the longest, ties the file to one GPU stack, and the CUDA one is 800 MB with its libraries. A second AppImage with the CUDA helper bundled: not planned. |
| Read-only mount | Fugue already writes only under `QStandardPaths` (`~/.config`, `~/.local/share`, `~/.local/state`, `~/.cache`, `XDG_RUNTIME_DIR`) and reads templates from `../share/fugue/templates` of the binary, which is inside the mount. `fugue pack add` clones into the data folder; a pack's `uv` environment is built there, with the host's `uv` and Python (not bundled). The smoke test fails if a command writes next to the AppImage. | Bundling `uv`/Python: a pack picks its own interpreter. |
| Updates | None inside the file. `install.sh` upgrades it (it keeps the file name it installed to know), and StartAppImage can follow `bmaltais/fugue` releases. | AppImageUpdate with zsync: needs `.zsync` files published, a per-release asset with its own checksum, and AppImageUpdate on the user's side, for a file that already has a one-line upgrade command. Revisit if people ask. |
| Trust | Unsigned, like the pacman packages. `SHA256SUMS` catches a damaged download, not a compromised release. GPG signing of the release assets can come later (the runtime supports embedded signatures). Every third-party download in the build is pinned by version and sha256 in `build-appimage.sh`; aqtinstall is pinned by version only (its dependencies are not hashed). | |
| aarch64 | Not built yet. It needs an arm runner, aqtinstall's `linux_arm64` host and the aarch64 assets of the same tools (pin their sha256 the same way). The script refuses other architectures with a message. | |
| Flatpak | Not now. | |

Licences: linuxdeploy, its Qt plugin and appimagetool are MIT; the runtime is MIT; none of their source is here.
Qt is LGPL and is shipped as shared libraries, replaceable by extracting the AppImage (`--appimage-extract`).

## What the host needs

A desktop already has all of these; a minimal system or a container needs them installed (the smoke test installs exactly
this list, `.github/workflows/appimage.yml`, job `smoke`). They are host libraries on purpose: the GPU stack must match the
host's driver, so none is bundled.

| | Debian, Ubuntu | Fedora |
|---|---|---|
| OpenGL and EGL (GLVND) | `libopengl0 libglx0 libgl1 libegl1` | `libglvnd-opengl libglvnd-glx libglvnd-egl mesa-libGL mesa-libEGL` |
| Vulkan loader and drivers | `libvulkan1 mesa-vulkan-drivers libgl1-mesa-dri` | `vulkan-loader mesa-dri-drivers` |
| Video decoding (Qt Multimedia) | `libva2 libva-drm2 libva-x11-2` | `libva` |
| Wayland client | `libwayland-client0 libwayland-cursor0 libwayland-egl1` | `libwayland-client libwayland-cursor libwayland-egl` |
| Fonts, keyboard, D-Bus, glib | `libfontconfig1 fonts-dejavu-core libxkbcommon0 libdbus-1-3 libglib2.0-0` | `fontconfig dejavu-sans-fonts libxkbcommon dbus-libs glib2` |
| OpenSSL (Qt's TLS only, loaded at run time; Fugue starts without it) | `openssl` (it brings `libssl3`, `libssl3t64` on 24.04) | `openssl-libs` |

Wayland and X11 both work (Qt picks Wayland when `WAYLAND_DISPLAY` is set); the X11 libraries (xcb and friends) are
bundled or already on any X11 desktop. `uv` is needed for packs that use it, as with the packaged build. Packs also need
bubblewrap 0.8 or newer for their sandbox (`bubblewrap`; Ubuntu 22.04 ships 0.6, which is too old, so a pack's node there
runs only after `fugue pack sandbox-off <pack>`).

## Checking it

Locally (no Qt): `packaging/appimage/test-apprun.sh` runs `AppRun` against a fake AppDir.
In CI: `build` makes the file, `smoke` starts it on `ubuntu:22.04`, `ubuntu:24.04` and `fedora:latest`
(`packaging/appimage/smoke-test.sh`: `--version`, `fugue run` of `examples/demo.fugue`, `pack list` and `template list`,
the window opening `templates/text-to-image/workflow.fugue` offscreen and saving a screenshot, nothing written beside the file),
and on a `v*` tag `release` waits for `package.yml`'s release and adds the file and its `.sha256` (`release-sums.yml` writes `SHA256SUMS`, [release.md](release.md)).
By hand: Actions, AppImage, Run workflow, then download the `appimage` artifact. A packaging change runs the workflow
on its pull request.

Not covered by CI: a real GPU, file dialogs, drag and drop, a Wayland compositor. Those are tried on a desktop.
