#!/usr/bin/env bash
# Builds Fugue-<version>-<arch>.AppImage from this checkout. Decisions and what is rejected: docs/appimage.md.
#
#   QT_ROOT=/opt/qt/6.12.1/gcc_64 packaging/appimage/build-appimage.sh [--out DIR] [--work DIR]
#
# QT_ROOT is a Qt 6.12 (or newer) with qtmultimedia, qtimageformats and qtshadertools; the workflow
# (.github/workflows/appimage.yml) installs it with aqtinstall in an Ubuntu 22.04 container, the oldest glibc
# that Qt 6.12 supports. Needs cmake, ninja or make, a C++17 compiler, libvips 8.15+ (found by pkg-config) and libarchive headers, the Vulkan
# loader headers, zlib and patchelf; curl and sha256sum for the tools below; zsyncmake (the `zsync` package) for the .zsync file.
#
# The output is Fugue-<version>-x86_64.AppImage, its .zsync (what AppImageUpdate reads, docs/appimage.md) and a .sha256 of each.
#
# Third-party tools are downloaded once into $WORK/tools and checked against the sha256 below. Set
# LINUXDEPLOY, LINUXDEPLOY_PLUGIN_QT, APPIMAGETOOL and APPIMAGE_RUNTIME to use copies you already trust.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
here=$root/packaging/appimage
out=$root/dist
work=$root/build-appimage
while (($#)); do
  case "$1" in
    --out) out=${2:?--out needs a folder}; shift ;;
    --work) work=${2:?--work needs a folder}; shift ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "build-appimage: unknown option $1" >&2; exit 2 ;;
  esac
  shift
done
die() { echo "build-appimage: $*" >&2; exit 1; }
say() { echo "==> $*"; }

arch=$(uname -m)
[[ $arch == x86_64 ]] || die "only x86_64 is built so far (see docs/appimage.md); this is $arch"
qt=${QT_ROOT:-}
[[ -x $qt/bin/qmake ]] || die "set QT_ROOT to a Qt 6.12 folder (the one with bin/qmake)"

# --- pinned third-party tools (versions and sha256 of the release assets) ----------------------------------
ld_url=https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage
ld_sha=c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d
ldqt_url=https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/1-alpha-20250213-1/linuxdeploy-plugin-qt-x86_64.AppImage
ldqt_sha=15106be885c1c48a021198e7e1e9a48ce9d02a86dd0a1848f00bdbf3c1c92724
tool_url=https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage
tool_sha=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
rt_url=https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64
rt_sha=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d

fetch() { # fetch URL SHA256 FILE: reuse FILE when it already matches
  local url=$1 sha=$2 file=$3
  if [[ -f $file ]] && [[ $(sha256sum "$file" | cut -d' ' -f1) == "$sha" ]]; then return; fi
  say "downloading ${url##*/}"
  curl -fsSL --retry 3 -o "$file.part" "$url"
  [[ $(sha256sum "$file.part" | cut -d' ' -f1) == "$sha" ]] || { rm -f "$file.part"; die "checksum mismatch for $url"; }
  mv "$file.part" "$file"
  chmod +x "$file"
}
mkdir -p "$work/tools" "$out"
out=$(cd "$out" && pwd) # zsyncmake writes its file to the working folder, so the pack step below runs in $out
linuxdeploy=${LINUXDEPLOY:-$work/tools/linuxdeploy-x86_64.AppImage}
ldqt=${LINUXDEPLOY_PLUGIN_QT:-$work/tools/linuxdeploy-plugin-qt-x86_64.AppImage}
appimagetool=${APPIMAGETOOL:-$work/tools/appimagetool-x86_64.AppImage}
runtime=${APPIMAGE_RUNTIME:-$work/tools/runtime-x86_64}
[[ -n ${LINUXDEPLOY:-} ]] || fetch "$ld_url" "$ld_sha" "$linuxdeploy"
[[ -n ${LINUXDEPLOY_PLUGIN_QT:-} ]] || fetch "$ldqt_url" "$ldqt_sha" "$ldqt"
[[ -n ${APPIMAGETOOL:-} ]] || fetch "$tool_url" "$tool_sha" "$appimagetool"
[[ -n ${APPIMAGE_RUNTIME:-} ]] || fetch "$rt_url" "$rt_sha" "$runtime"
# linuxdeploy finds its plugins as linuxdeploy-plugin-<name>* on PATH, so give it the pinned one under that name.
mkdir -p "$work/plugins"
ln -sf "$ldqt" "$work/plugins/linuxdeploy-plugin-qt"

# The containers have no FUSE: every AppImage tool unpacks itself and runs from there.
export APPIMAGE_EXTRACT_AND_RUN=1

# appimagetool makes the .zsync only when zsyncmake is installed, and otherwise just says "skipping": say so here instead.
command -v zsyncmake >/dev/null || die "zsyncmake is needed for the .zsync file (apt: zsync)"

# --- the version, as the package computes it (packaging/PKGBUILD pkgver) --------------------------------------
# A container runs as another user than the checkout's owner: git refuses it ("dubious ownership") and prints nothing.
gitc() { git -c safe.directory="$root" -C "$root" "$@"; }
if described=$(gitc describe --long --tags --match 'v*' 2>/dev/null); then
  version=$(sed -E 's/^v//; s/-0-g[0-9a-f]+$//; s/-([0-9]+)-g([0-9a-f]+)$/.r\1.g\2/; s/-/_/g' <<<"$described")
else
  version=$(printf '0.1.0.r%s.g%s' "$(gitc rev-list --count HEAD)" "$(gitc rev-parse --short HEAD)")
fi
[[ $version =~ ^[0-9][0-9A-Za-z_.]*[0-9A-Za-z]$ && $version != *.r.g* ]] || die "could not work out the version (got '$version'): is this a git checkout with its history?"
file=Fugue-$version-$arch.AppImage
say "building $file with Qt $("$qt/bin/qmake" -query QT_VERSION)"

# The app needs libvips 8.15 or newer (VImage::clamp, VIPS_FOREIGN_KEEP_*). Ubuntu 22.04's is 8.12, so the workflow
# builds one and puts it first on PKG_CONFIG_PATH and LD_LIBRARY_PATH; stop here if an older one would be bundled.
pkg-config --atleast-version=8.15 vips-cpp || die "libvips 8.15 or newer is needed, found $(pkg-config --modversion vips-cpp 2>&1): see the libvips step of the workflow"
vips_lib=$(pkg-config --variable=libdir vips-cpp)
say "libvips $(pkg-config --modversion vips-cpp) from $vips_lib"

# --- build the app and install it into the AppDir -------------------------------------------------------------
appdir=$work/AppDir
rm -rf "$appdir" "$work/build"
# glib's gio headers have a struct field called `signals`, which Qt's `signals` keyword turns into `public`: a
# header that reaches them after Qt's macros fails (seen with aqtinstall's Qt 6.12.1 and Ubuntu 22.04's libvips,
# whose pkg-config flags put glib on the include path). Reading gio first makes any later include a no-op.
# The Arch build does not hit it, and the flag is harmless there.
pkg-config --exists gio-2.0 || die "libglib2.0-dev (gio-2.0) is needed: libvips's headers use it"
cxxflags="-include gio/gio.h $(pkg-config --cflags gio-2.0)"
generator=(); command -v ninja >/dev/null && generator=(-G Ninja)
# A release only when the checkout is exactly a v* tag (spec 8.12: the RunPod default image).
# test14 asked plain git here and got nothing in the container ("dubious ownership"), so its AppImage was a development build.
release_build=OFF tag=
if [[ ${GITHUB_REF_TYPE:-} == tag ]]; then # a tag's CI run: that tag, which must be the checkout, or nothing is built
  [[ $(gitc rev-parse "refs/tags/${GITHUB_REF_NAME:-}^{commit}" 2>&1) == "$(gitc rev-parse HEAD 2>&1)" ]] ||
    die "this is the tag ${GITHUB_REF_NAME:-}'s build, but the tag is at $(gitc rev-parse "refs/tags/${GITHUB_REF_NAME:-}^{commit}" 2>&1) and the checkout at $(gitc rev-parse HEAD 2>&1)"
  tag=$GITHUB_REF_NAME release_build=ON
elif tag=$(gitc describe --exact-match --tags --match 'v*' 2>/dev/null); then
  release_build=ON
fi
cmake -S "$root" -B "$work/build" "${generator[@]}" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$qt" -DCMAKE_CXX_FLAGS="$cxxflags" \
  -DCMAKE_INSTALL_PREFIX=/usr -DFUGUE_RELEASE_BUILD="$release_build" -DFUGUE_RELEASE_TAG="$tag" >/dev/null
cmake --build "$work/build" --target fugue --parallel "$(nproc)"
DESTDIR=$appdir cmake --install "$work/build" --prefix /usr
[[ -d $appdir/usr/share/fugue/templates ]] || die "the templates are missing: run git submodule update --init"

# usr/bin/qt.conf makes Qt look for its plugins and QML modules inside the AppDir, whatever the host sets.
cat >"$appdir/usr/bin/qt.conf" <<'CONF'
[Paths]
Prefix = ..
Plugins = plugins
Qml2Imports = qml
CONF

# --- bundle ------------------------------------------------------------------------------------------------------
# QML_SOURCES_PATHS: the QML is compiled into the binary and its own module (`import Fugue`) has no folder to scan, so
# linuxdeploy-plugin-qt reads qml-imports/imports.qml, the list of Qt modules the app imports (checked against src/ here).
"$here/check-qml-imports.sh"
# The Wayland client plugin (one libqwayland.so since Qt 6.5, in Qt's base package) is named because the plugin only
# deploys xcb by default. What the Qt install really has is listed first, so a wrong name is easy to read in a log.
say "Qt platform plugins: $(find "$qt/plugins/platforms" -name '*.so' -printf '%f ')"
say "Qt wayland plugin folders: $(find "$qt/plugins" -maxdepth 1 -name 'wayland-*' -printf '%f ')"
export QMAKE=$qt/bin/qmake
export QML_SOURCES_PATHS=$here/qml-imports
export EXTRA_PLATFORM_PLUGINS="libqwayland.so;libqoffscreen.so"
# Names of Qt *modules*, not of plugin folders (a name that is no module is ignored without a word). multimedia brings its
# FFmpeg backend, svg brings iconengines; imageformats, platforminputcontexts, tls and xcbglintegrations come with gui and network.
export EXTRA_QT_MODULES="multimedia;svg"
# The plugin has no deployer for the Wayland client's own plugins, and without a shell integration libqwayland.so does not
# load: Qt then falls back to xcb, an unscaled XWayland window (v0.1.0-test16). Copy the folders, and linuxdeploy adds
# what they link (--deploy-deps-only) and points their RUNPATH at usr/lib.
deps_only=()
for dir in wayland-shell-integration wayland-graphics-integration-client wayland-decoration-client; do
  [[ -d $qt/plugins/$dir ]] || die "Qt has no plugins/$dir"
  mkdir -p "$appdir/usr/plugins/$dir"
  cp "$qt/plugins/$dir"/*.so "$appdir/usr/plugins/$dir/"
  deps_only+=(--deploy-deps-only "$appdir/usr/plugins/$dir")
done
export NO_STRIP=1 # linuxdeploy's own strip is older than the toolchain's relocation format
export LD_LIBRARY_PATH=$qt/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export PATH=$work/plugins:$PATH
export LINUXDEPLOY_OUTPUT_VERSION=$version
"$linuxdeploy" --appdir "$appdir" --plugin qt "${deps_only[@]}" \
  --executable "$appdir/usr/bin/fugue" \
  --desktop-file "$appdir/usr/share/applications/fugue.desktop" \
  --icon-file "$root/share/icons/hicolor/256x256/apps/fugue.png" --icon-filename fugue \
  --custom-apprun "$here/AppRun"
# The Qt plugin wraps AppRun in a script that sources its hook, which exports QT_QPA_PLATFORMTHEME on GNOME and XFCE
# to every program Fugue starts (docs/appimage.md, "Environment"): put ours back as the entry point.
rm -rf "$appdir/apprun-hooks" "$appdir/AppRun.wrapped" "$appdir/AppRun"
install -m 755 "$here/AppRun" "$appdir/AppRun"

# --- what must not be inside --------------------------------------------------------------------------------------
# The GPU stack comes from the host: a bundled libGL, Vulkan loader or Mesa driver breaks on a machine whose driver
# differs (linuxdeploy's exclude list already skips most; this makes it certain).
find "$appdir/usr/lib" -maxdepth 2 \( -name 'libvulkan*' -o -name 'libGL.so*' -o -name 'libGLX*' -o -name 'libEGL.so*' \
  -o -name 'libOpenGL.so*' -o -name 'libGLESv2.so*' -o -name 'libgbm.so*' -o -name 'libdrm*' -o -name 'libnvidia*' \
  -o -name 'libcuda*' -o -name 'libva*' -o -name 'libvdpau*' -o -name 'libLLVM*' -o -name 'libwayland-*' \) -print -delete
# Qt 6.12's libQt6Multimedia links libva and libva-drm itself (for vaErrorStr), so on a host without libva the QtMultimedia
# QML module, and with it the whole window, failed to load (the AppImage catalog's test of v0.1.0-test12). Qt bundles stubs
# with the same symbols that open the host's libva when there is one (its FFmpeg libraries already link them): every bundled
# library is pointed at those, so libva is optional and VA-API is still used where it is installed.
while IFS= read -r -d '' elf; do
  readelf -h "$elf" >/dev/null 2>&1 || continue
  for va in libva.so.2 libva-drm.so.2 libva-x11.so.2; do
    readelf -d "$elf" 2>/dev/null | grep NEEDED | grep -qF "[$va]" || continue
    stub=libQt6FFmpegStub-${va#lib}
    [[ -f $appdir/usr/lib/$stub ]] || die "${elf#"$appdir"/} links $va and Qt's $stub is not in the AppDir"
    say "${elf#"$appdir"/}: $va -> $stub"
    patchelf --replace-needed "$va" "$stub" "$elf"
  done
done < <(find "$appdir/usr" -type f -name '*.so*' -print0)
# OpenSSL is the host's (docs/appimage.md): `fugue` links none (its Ed25519 check is the vendored Monocypher), and Qt's TLS backend
# loads the host's libssl at run time; a libssl or libcrypto some other library brought from the build's Ubuntu would shadow the host's.
find "$appdir/usr/lib" -maxdepth 2 \( -name 'libssl.so*' -o -name 'libcrypto.so*' \) -print -delete

# --- checks: a missing piece fails the build here rather than on a user's machine -------------------------------
missing=0
need() { if [[ -z $(find "$appdir/usr" -path "$1" -print -quit) ]]; then echo "build-appimage: missing from the AppDir: $1" >&2; missing=1; fi; }
need '*/plugins/platforms/libqxcb.so'
need '*/plugins/platforms/libqwayland.so'
need '*/plugins/platforms/libqoffscreen.so' # the smoke tests and headless use
need '*/plugins/wayland-shell-integration/libxdg-shell.so' # without it there is no Wayland window at all
need '*/plugins/wayland-graphics-integration-client/libqt-plugin-wayland-egl.so' # GPU drawing on Wayland
need '*/plugins/wayland-decoration-client/libadwaita.so' # title bars where the compositor draws none (GNOME)
need '*/plugins/xcbglintegrations/libqxcb-egl-integration.so'
need '*/plugins/xcbglintegrations/libqxcb-glx-integration.so'
need '*/plugins/platforminputcontexts/libcomposeplatforminputcontextplugin.so'
need '*/plugins/platforminputcontexts/libibusplatforminputcontextplugin.so'
need '*/plugins/tls/libqopensslbackend.so'
need '*/plugins/iconengines/libqsvgicon.so'
need '*/plugins/imageformats/libqwebp.so'
need '*/plugins/multimedia/libffmpegmediaplugin.so'
need '*/lib/libvips.so*'
need '*/lib/libarchive.so*'
need '*/lib/libQt6Quick.so*'
need '*/qml/QtQuick/Controls/qmldir'
need '*/qml/QtMultimedia/qmldir'
need '*/share/fugue/templates/categories.json'
need '*/share/fugue/templates/skills/ming-image-new-picture/SKILL.md'
need '*/share/fugue/templates/skills/ming-image-new-picture/LICENSE'
need '*/share/fugue/photocraft/fugue_photocraft/__init__.py'
need '*/share/mime/packages/fugue.xml'
need '*/share/applications/fugue.desktop'
need '*/share/applications/fugue-app.desktop'
need '*/share/metainfo/io.github.bmaltais.fugue.appdata.xml'
((! missing)) || die "the bundle is incomplete"
# A plugin is loaded at run time: the Qt libraries it links must be inside, and it needs its own RUNPATH to find them.
while IFS= read -r -d '' elf; do
  dynamic=$(readelf -d "$elf")
  grep -E 'RUNPATH|RPATH' <<<"$dynamic" | grep -qF "\$ORIGIN" || die "${elf#"$appdir"/} has no RUNPATH into the AppDir"
  while read -r lib; do
    [[ -f $appdir/usr/lib/$lib ]] || die "${elf#"$appdir"/} links $lib, which is not in the AppDir"
  done < <(sed -n 's/.*(NEEDED).*\[\(libQt6[^]]*\)\].*/\1/p' <<<"$dynamic")
done < <(find "$appdir/usr/plugins" -type f -name '*.so' -print0)
runpath=$(readelf -d "$appdir/usr/bin/fugue" | grep -E 'RUNPATH|RPATH' || true)
[[ -n $runpath ]] || die "usr/bin/fugue has no RUNPATH: the bundled libraries would not be found"
[[ $runpath != *"$qt"* ]] || die "usr/bin/fugue still points at the build's Qt: $runpath"
# `fugue` itself links no OpenSSL: a libcrypto.so.3 in its NEEDED list kept v0.1.0-test9 from starting on Fedora 45 (OpenSSL 4 only).
needed=$(readelf -d "$appdir/usr/bin/fugue" | grep NEEDED || true)
[[ ! $needed =~ \[lib(ssl|crypto)\.so ]] || die "usr/bin/fugue links libssl or libcrypto: it would not start on a host with another OpenSSL soname"
# Nor any library or plugin bundled beside it: the OpenSSL files are deleted above, so one that names them would fail to
# load on such a host just the same. The same for libva, which the rewiring above must have taken out of every NEEDED list.
while IFS= read -r -d '' elf; do
  readelf -h "$elf" >/dev/null 2>&1 || continue
  ! readelf -d "$elf" 2>/dev/null | grep NEEDED | grep -qE '\[lib(ssl|crypto)\.so' ||
    die "${elf#"$appdir"/} links libssl or libcrypto: it would not load on a host with another OpenSSL soname"
  ! readelf -d "$elf" 2>/dev/null | grep NEEDED | grep -qE '\[libva(-[a-z0-9]+)?\.so' ||
    die "${elf#"$appdir"/} links libva: it would not load on a host without it (see the rewiring to Qt's stubs above)"
done < <(find "$appdir/usr" -type f -name '*.so*' -print0)
# The bundled libvips is the one the app was built with, not a system copy of another version. linuxdeploy copies
# a library under its soname (libvips.so.42), so the version is read from the file.
vips_version=$(pkg-config --modversion vips-cpp)
grep -aq "$vips_version" "$appdir/usr/lib/libvips.so.42" || die "the AppDir's libvips is not $vips_version, the one the app was built with ($vips_lib)"
desktop-file-validate "$appdir/usr/share/applications/fugue.desktop" 2>/dev/null || say "desktop-file-validate is not installed or complains: not fatal"

# --- pack ------------------------------------------------------------------------------------------------------------
# Update information (docs/appimage.md, "Updates"): AppImageUpdate reads the .zsync at this fixed address, the file
# `Fugue-<arch>.AppImage.zsync` on the `appimage-zsync` branch, where publish-update-pointer.sh (the release job) commits the
# newest release's .zsync. Not the `gh-releases-zsync` form: its `latest-pre` takes the first pre-release of the list, and
# `helper-main` (no AppImage) sorts among them.
update_info="zsync|https://raw.githubusercontent.com/bmaltais/fugue/appimage-zsync/Fugue-$arch.AppImage.zsync"
# A tag's .zsync names the AppImage by its release URL, so the committed copy points at the right file; a build
# that is no tag has no release, and zsyncmake's default (the file name, relative to the .zsync) stays.
file_url=()
[[ $release_build == ON ]] && file_url=(--file-url "https://github.com/bmaltais/fugue/releases/download/$tag/$file")
rm -f "$out/$file" "$out/$file.zsync"
(cd "$out" && ARCH=$arch "$appimagetool" --no-appstream --runtime-file "$runtime" -u "$update_info" "${file_url[@]}" "$appdir" "$file")
chmod +x "$out/$file"
[[ -s $out/$file.zsync ]] || die "appimagetool made no $file.zsync (it skips it when zsyncmake fails to start)"
[[ $release_build != ON ]] || grep -aq "^URL: https://github.com/bmaltais/fugue/releases/download/$tag/$file\$" "$out/$file.zsync" ||
  die "the .zsync does not name the release's AppImage by its full URL"
# Read from the runtime's .upd_info section: the file's own --appimage-updateinformation starts the app instead under
# APPIMAGE_EXTRACT_AND_RUN (exported above), and the build has no FUSE to run it any other way.
[[ $(readelf -p .upd_info "$out/$file" | sed -n 's/^ *\[ *[0-9a-f]*\] *//p') == "$update_info" ]] || die "the update information is not in $file"
(cd "$out" && sha256sum "$file" | tee "$file.sha256" && sha256sum "$file.zsync" | tee "$file.zsync.sha256")
say "done: $out/$file ($(du -h "$out/$file" | cut -f1)) and its .zsync"
