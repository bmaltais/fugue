#!/usr/bin/env bash
# install.sh against a fake release: curl, uname, pacman, sudo and the release are fixtures, HOME and XDG_DATA_HOME a scratch folder, no network, a key of
# its own. Covers the signature, which release is chosen, a package that does not start here, switching helper backends, a repair, and zstd missing
# before any download.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
work="$(mktemp -d)"; trap 'chmod -R u+w "$work"; rm -rf "$work"' EXIT # u+w: a failed full-disk case leaves a folder read-only
fail() { echo "FAIL: $*" >&2; exit 1; }
command -v zstd >/dev/null || { echo "install_helper: zstd missing, skipped"; exit 0; }

fix="$work/fixtures" fakebin="$work/fakebin" tools="$work/tools"
mkdir -p "$fix" "$fakebin" "$tools" "$work/home"
tag=v9.9.9
for backend in cuda vulkan cpu; do
  name="fugue-helper-$backend-x86_64-linux"
  mkdir -p "$work/pack/$name/lib" "$work/pack/$name/licenses"
  printf '#!/bin/sh\n' >"$work/pack/$name/fugue-helper-$backend"; chmod +x "$work/pack/$name/fugue-helper-$backend"
  echo svc >"$work/pack/$name/fugue-helper.service"
  echo "$backend" >"$work/pack/$name/lib/libgomp.so.1"
  echo notice >"$work/pack/$name/licenses/README"
  tar -C "$work/pack" --zstd -cf "$fix/$name.tar.zst" "$name"
done
(cd "$fix" && sha256sum ./*.tar.zst | sed 's| \./| |' >SHA256SUMS)
openssl genpkey -algorithm ed25519 -out "$work/key.pem" 2>/dev/null
openssl pkey -in "$work/key.pem" -pubout -out "$work/public.pem"
sign() { FUGUE_RELEASE_SIGNING_KEY="$(cat "$work/key.pem")" FUGUE_RELEASE_PUBLIC_KEY="$work/public.pem" "$root/packaging/sign-sums.sh" "$fix/SHA256SUMS" "$1" >/dev/null; }
sign "$tag"
# install.sh with the test's key in the place of Fugue's, and a scratch path in the place of the installed program: there is no option for either.
script="$work/install.sh" installed="$work/installed-fugue"
sed -e "s|^$(sed -n 2p "$root/packaging/release-signing-public.pem")\$|$(sed -n 2p "$work/public.pem")|" \
  -e "s|^installed_bin=.*|installed_bin=$installed|" "$root/install.sh" >"$script"
# One release of the list: release <tag> <asset name>... Each asset has the size of the fixture of its name, as GitHub lists it.
release() {
  local t=$1 sep="" f; shift
  printf '{"tag_name": "%s", "assets": [' "$t"
  for f in "$@"; do printf '%s{"size": %s, "browser_download_url": "https://example.test/bmaltais/fugue/releases/download/%s/%s"}' "$sep" "$(stat -c %s "$fix/$f" 2>/dev/null || echo 0)" "$t" "$f"; sep=","; done
  printf ']}\n'
}
tarballs=(fugue-helper-{cuda,vulkan,cpu}-x86_64-linux.tar.zst)
# The rolling helper-main first, an older version and a version still being built (no SHA256SUMS) beside the one to choose.
{
  echo '['; release helper-main "${tarballs[@]}" SHA256SUMS SHA256SUMS.sig
  echo ','; release v9.9.10 "${tarballs[@]}"
  echo ','; release v9.9.9-test2 "${tarballs[@]}" SHA256SUMS SHA256SUMS.sig
  echo ','; release "$tag" "${tarballs[@]}" SHA256SUMS SHA256SUMS.sig
  echo ','; release v9.9.9-test10 "${tarballs[@]}" SHA256SUMS SHA256SUMS.sig
  echo ']'
} >"$fix/release.json"

cat >"$fakebin/curl" <<'FAKE'
#!/usr/bin/env bash
# Serves $FIXTURES: the release list for the API url, the file of that name for a download (to stdout without -o).
out="" url=""
while (($#)); do case $1 in -o) out=$2; shift ;; -*) ;; *) url=$1 ;; esac; shift; done
echo "$url" >>"$CURL_LOG"
case $url in
  https://api.github.com/*) cat "$FIXTURES/release.json" ;;
  *) if [[ -n $out ]]; then cp "$FIXTURES/${url##*/}" "$out"; else cat "$FIXTURES/${url##*/}"; fi ;;
esac
FAKE
printf '#!/bin/sh\necho x86_64\n' >"$fakebin/uname"
chmod +x "$fakebin/curl" "$fakebin/uname"
# The tools install.sh uses, without zstd, for the "missing" case.
for t in bash env grep sed awk head tail cat tar mktemp rm cp mkdir dirname printf cut sort sha256sum install mv basename tr openssl; do
  p="$(command -v "$t" || true)"; [[ -n $p ]] && ln -sf "$p" "$tools/$t"
done

export FIXTURES="$fix" CURL_LOG="$work/curl.log" HOME="$work/home" XDG_DATA_HOME="$work/data"
hd="$work/data/fugue/helper"
install() { PATH="$fakebin:$PATH" bash "$script" --helper-only --helper "$1" >"$work/out" 2>&1 || { cat "$work/out" >&2; fail "install $1 failed"; }; }
has() { [[ -e $hd/$1 ]]; }
need() { local f; for f in "$@"; do has "$f" || fail "missing after install: $f"; done; }

# --- the signature ---
grep -qxF "$(sed -n 2p "$root/packaging/release-signing-public.pem")" "$root/install.sh" || fail "install.sh's public key is not packaging/release-signing-public.pem"
# refused <what> <words in the message> [install.sh option]: nothing is installed and no tarball downloaded
refused() {
  : >"$work/curl.log"
  if PATH="${path:-$fakebin:$PATH}" bash "$script" --helper-only --helper cpu ${3:+"$3"} >"$work/out" 2>&1; then fail "installed with $1"; fi
  grep -q -- "$2" "$work/out" || fail "$1: $(cat "$work/out")"
  grep -q 'tar.zst' "$work/curl.log" && fail "$1: a tarball was downloaded"
  [[ ! -e $hd ]] || fail "$1: a helper folder was made"
}
cp "$fix/SHA256SUMS" "$work/sums"; cp "$fix/SHA256SUMS.sig" "$work/sums.sig"; cp "$fix/release.json" "$work/release.json"
echo "$(printf x | sha256sum | cut -d' ' -f1)  extra" >>"$fix/SHA256SUMS"
refused "changed checksums" "does not verify"
refused "changed checksums and --allow-unsigned" "does not verify" --allow-unsigned
cp "$work/sums" "$fix/SHA256SUMS"
sign helper-main; refused "another release's signature" "does not verify"
echo '%%%' >"$fix/SHA256SUMS.sig"; refused "a signature that is no base64" "not readable"
cp "$work/sums.sig" "$fix/SHA256SUMS.sig"
script="$root/install.sh" refused "another key" "does not verify"
release "$tag" "${tarballs[@]}" SHA256SUMS >"$fix/release.json"
refused "no signature" "every release since v0.1.0-test10 is signed"
refused "no signature and --allow-unsigned" "every release since v0.1.0-test10 is signed" --allow-unsigned
release v0.1.0-test8 "${tarballs[@]}" SHA256SUMS >"$fix/release.json"
refused "an old release" "has no signature"
PATH="$fakebin:$PATH" bash "$script" --helper-only --helper cpu --allow-unsigned >"$work/out" 2>&1 || fail "--allow-unsigned: $(cat "$work/out")"
grep -q 'NOT checked' "$work/out" || fail "--allow-unsigned does not say that nothing was checked"
rm -rf "$hd"; cp "$work/release.json" "$fix/release.json"
rm "$tools/openssl"; path="$fakebin:$tools"; refused "no openssl" "openssl command, 3.0"
printf '#!/bin/sh\necho "Usage: pkeyutl -verify"\n' >"$tools/openssl"; chmod +x "$tools/openssl"; refused "an openssl with no -rawin" "openssl command, 3.0"
rm "$tools/openssl"; ln -s "$(PATH=${PATH#"$fakebin:"} command -v openssl)" "$tools/openssl"; path=""

printf '#!/bin/sh\ncase "$*" in *-help*) echo " -rawin" ;; *base64*) exec %s "$@" ;; *) echo "FIPS says no" >&2; exit 1 ;; esac\n' "$(readlink -f "$tools/openssl")" >"$tools/openssl.fake"
mv "$tools/openssl" "$tools/openssl.real"; mv "$tools/openssl.fake" "$tools/openssl"; chmod +x "$tools/openssl"; ln -sf "$(command -v zstd)" "$tools/zstd"
path="$fakebin:$tools"; refused "an openssl that cannot check" "could not check.*FIPS says no"; path=""
rm "$tools/zstd"; mv -f "$tools/openssl.real" "$tools/openssl"
# the sums and their signature whole, one file replaced: the case all of this is for
cp "$fix/${tarballs[2]}" "$work/tarball"; echo replaced >>"$fix/${tarballs[2]}"
if PATH="$fakebin:$PATH" bash "$script" --helper-only --helper cpu >"$work/out" 2>&1; then fail "installed a replaced tarball"; fi
grep -q 'checksum mismatch' "$work/out" || fail "a replaced tarball: $(cat "$work/out")"
[[ ! -e $hd/fugue-helper-cpu ]] || fail "the replaced helper is there"
cp "$work/tarball" "$fix/${tarballs[2]}"
# a name that only ends as the one listed is not listed
sed -i "s|  ${tarballs[2]}|  old-${tarballs[2]}|" "$fix/SHA256SUMS"; sign "$tag"; refused "a file not in the sums" "is not in SHA256SUMS"
cp "$work/sums" "$fix/SHA256SUMS"; cp "$work/sums.sig" "$fix/SHA256SUMS.sig"

# --- the release ---
echo '[{"tag_name": "v9.9.9", "assets": []}]' >"$fix/release.json"
refused "a release with no files" "no release assets"
echo '['"$(release helper-main "${tarballs[@]}" SHA256SUMS SHA256SUMS.sig)"']' >"$fix/release.json"
refused "no version in the list" "no release with a SHA256SUMS"
cp "$work/release.json" "$fix/release.json"
if PATH="$fakebin:$PATH" bash "$script" --appimage --no-helper >"$work/out" 2>&1; then fail "installed an AppImage the release has not"; fi
grep -q 'has no AppImage' "$work/out" || fail "a release with no AppImage is not said: $(cat "$work/out")"

# the AppImage: installed, then the newest release loses its sums (or they are being replaced): never back to an older one by itself
app=Fugue-9.9.9-x86_64.AppImage old=Fugue-9.9.9_test10-x86_64.AppImage
echo app >"$fix/$app"; echo old >"$fix/$old"
appimage() { PATH="$fakebin:$PATH" bash "$script" --appimage --no-helper --no-desktop --dir "$work/bin" "$@" >"$work/out" 2>&1; }
(cd "$fix" && sha256sum "$app" "$old" >>SHA256SUMS); sign "$tag"
{ release v9.9.9-test10 "$old" SHA256SUMS SHA256SUMS.sig; release "$tag" "$app" SHA256SUMS SHA256SUMS.sig; } >"$fix/release.json"
appimage --dry-run || fail "dry run: $(cat "$work/out")"
[[ ! -e $work/bin ]] || fail "the dry run installed"
appimage || fail "the AppImage: $(cat "$work/out")"
[[ $(cat "$work/bin/fugue") == app ]] || fail "not the final release's AppImage over its pre-release's"
release v9.9.9-test10 "$old" SHA256SUMS SHA256SUMS.sig >"$fix/release.json"; sign v9.9.9-test10
if appimage; then fail "went back to an older AppImage"; fi
grep -q 'not going back' "$work/out" || fail "going back: $(cat "$work/out")"
appimage --version v9.9.9-test10 || fail "--version of an older one: $(cat "$work/out")"
[[ $(cat "$work/bin/fugue") == old ]] || fail "--version did not go back"
# pacman: 0.1.0 is newer than 0.1.0_test12, which vercmp says it is not
# shellcheck disable=SC2016 # the fake's own variables
# -Q fugue-helper-cuda answers only when HELPER_INSTALLED is set
printf '#!/bin/sh\n[ "$1" = -Q ] || exit 1\ncase "$2" in fugue-helper-cuda) [ -n "$HELPER_INSTALLED" ] || exit 1; echo "$2 $HELPER_INSTALLED" ;; *) echo "fugue $INSTALLED" ;; esac\n' >"$fakebin/pacman"; chmod +x "$fakebin/pacman"
release v9.9.9 fugue-9.9.9-1-x86_64.pkg.tar.zst SHA256SUMS SHA256SUMS.sig >"$fix/release.json"; sign v9.9.9
# stand_in <path> [message]: a program that prints the version, or the loader's message and exit status
stand_in() {
  if (($# > 1)); then printf '#!/bin/sh\ncat >&2 <<"EOF"\n%s\nEOF\nexit 127\n' "$2" >"$1"; else printf '#!/bin/sh\necho 9.9.9\n' >"$1"; fi
  chmod +x "$1"
}
stand_in "$installed"
for have in 9.9.9_test12-1:upgrading 9.9.9-1:'up to date' 9.9.10_test1-1:'up to date'; do
  INSTALLED="${have%%:*}" PATH="$fakebin:$PATH" bash "$script" --no-cuda --dry-run >"$work/out" 2>&1 || fail "pacman: $(cat "$work/out")"
  grep -q "${have#*:}" "$work/out" || fail "${have%%:*} installed, 9.9.9 released: $(cat "$work/out")"
done
# pacman and a driver below 580: fugue-helper-cuda (nvidia-utils>=580) is left out, or pacman -U would refuse the whole transaction
printf '#!/bin/sh\ncase "$*" in *driver_version*) echo 570.86.16 ;; esac\n' >"$fakebin/nvidia-smi"; chmod +x "$fakebin/nvidia-smi"
INSTALLED=9.9.9_test12-1 PATH="$fakebin:$PATH" bash "$script" --dry-run >"$work/out" 2>&1 || fail "pacman, an old driver: $(cat "$work/out")"
grep -q 'the NVIDIA driver is 570; the CUDA helper (CUDA 13.0) needs 580 or newer: installing Fugue without it' "$work/out" || fail "pacman, an old driver is not said: $(cat "$work/out")"
grep -q 'CUDA helper: no' "$work/out" || fail "pacman, an old driver still gets fugue-helper-cuda: $(cat "$work/out")"
# ...and with fugue-helper-cuda already installed, the app keeps preferring it: say so, and how to get the Vulkan helper (never removed here)
HELPER_INSTALLED=0.1.0-1 INSTALLED=9.9.9_test12-1 PATH="$fakebin:$PATH" bash "$script" --dry-run >"$work/out" 2>&1 || fail "pacman, an old driver and fugue-helper-cuda: $(cat "$work/out")"
grep -q 'the installed fugue-helper-cuda (CUDA 13.0) needs 580 or newer: update the driver, or run .sudo pacman -R fugue-helper-cuda. to use the Vulkan helper' "$work/out" || fail "pacman, an installed fugue-helper-cuda below 580 is not said: $(cat "$work/out")"
! grep -q 'Vulkan helper runs instead' "$work/out" || fail "pacman, says the Vulkan helper runs while fugue-helper-cuda is installed: $(cat "$work/out")"
printf '#!/bin/sh\ncase "$*" in *driver_version*) echo 580.95.05 ;; esac\n' >"$fakebin/nvidia-smi"
INSTALLED=9.9.9_test12-1 PATH="$fakebin:$PATH" bash "$script" --dry-run >"$work/out" 2>&1 || fail "pacman, a 580 driver: $(cat "$work/out")"
grep -q 'CUDA helper: yes' "$work/out" || fail "pacman, a 580 driver lost fugue-helper-cuda: $(cat "$work/out")"
rm "$fakebin/nvidia-smi"
# --- the package must start here (#931) ---
symbol='fugue: symbol lookup error: fugue: undefined symbol: _ZN4vips6VErrorC1Ev'
version="fugue: /usr/lib/libQt6Core.so.6: version \`Qt_6.13' not found (required by fugue)"
library='fugue: error while loading shared libraries: libvips-cpp.so.42: cannot open shared object file: No such file or directory'
if command -v bsdtar >/dev/null; then
  pkg=fugue-9.9.9-1-x86_64.pkg.tar.zst
  # shellcheck disable=SC2016 # the fake's own variables
  printf '#!/bin/sh\necho "$*" >>"$SUDO_LOG"\nexit "${SUDO_STATUS:-0}"\n' >"$fakebin/sudo"
  printf '#!/bin/sh\nexit 1\n' >"$fakebin/pacman" # nothing installed
  chmod +x "$fakebin/sudo" "$fakebin/pacman"
  export SUDO_LOG="$work/sudo.log"
  # packaged [message]: the release's package holds a program that starts, or fails with that message
  packaged() {
    mkdir -p "$work/root/usr/bin"; stand_in "$work/root/usr/bin/fugue" "$@"
    tar -C "$work/root" --zstd -cf "$fix/$pkg" usr
    cp "$work/sums" "$fix/SHA256SUMS"; (cd "$fix" && sha256sum "$pkg" >>SHA256SUMS); sign "$tag"
    release "$tag" "$pkg" SHA256SUMS SHA256SUMS.sig >"$fix/release.json"
    : >"$SUDO_LOG"
  }
  pacman_install() { PATH="$fakebin:$PATH" bash "$script" --no-cuda >"$work/out" 2>&1; }
  said() { grep -q -- "$1" "$work/out" || fail "$2: $(cat "$work/out")"; }
  for why in "$symbol" "$version"; do
    packaged "$why"
    if pacman_install; then fail "installed a package that does not start: $why"; fi
    [[ ! -s $SUDO_LOG ]] || fail "sudo ran for a package that does not start: $(cat "$SUDO_LOG")"
    said '--appimage' "the refusal does not suggest the AppImage"
    said 'Nothing was installed' "the refusal does not say that nothing was installed"
  done
  # A library that is not there yet is pacman's to install, so the first check lets it pass.
  packaged "$library"; stand_in "$installed"
  pacman_install || fail "a missing library refused the install: $(cat "$work/out")"
  grep -q "^pacman -U .*$pkg" "$SUDO_LOG" || fail "not installed: $(cat "$SUDO_LOG")"
  # checked again once installed
  packaged; stand_in "$installed" "$symbol"
  if pacman_install; then fail "called an installed program that does not start done"; fi
  said 'pacman -R fugue' "no way out of a broken install"
  said '--appimage' "a broken install does not suggest the AppImage"
  packaged; stand_in "$installed"
  pacman_install || fail "a package that starts: $(cat "$work/out")"
  said 'done: run' "a package that starts"
  packaged
  if SUDO_STATUS=1 pacman_install; then fail "pacman failed and the script did not"; fi
  said '--appimage' "pacman refusing a dependency does not suggest the AppImage"
  # already the newest version, installed and broken: said, not "up to date" alone
  printf '#!/bin/sh\necho "fugue 9.9.9-1"\n' >"$fakebin/pacman"; stand_in "$installed" "$symbol"
  if pacman_install; then fail "a broken install of the newest version is called fine"; fi
  said '--appimage' "a broken up-to-date install does not suggest the AppImage"
  rm "$fakebin/sudo"
else
  echo "install_helper: bsdtar missing, the package start check is skipped"
fi
rm "$fakebin/pacman"
cp "$work/release.json" "$fix/release.json"; cp "$work/sums" "$fix/SHA256SUMS"; cp "$work/sums.sig" "$fix/SHA256SUMS.sig"

# --- the helper ---
rm -rf "$hd"; mkdir -p "$hd"; printf '#!/bin/sh\n' >"$hd/fugue-helper-cuda"; chmod +x "$hd/fugue-helper-cuda"; echo "v9.9.10 x" >"$hd/.installed-cuda"
if PATH="$fakebin:$PATH" bash "$script" --helper-only --helper cuda >"$work/out" 2>&1; then fail "went back to an older helper"; fi
grep -q 'not going back' "$work/out" || fail "an older helper: $(cat "$work/out")"
rm -rf "$hd"
install cuda
grep -qx "==> release: $tag" "$work/out" || fail "not the newest version with a SHA256SUMS: $(cat "$work/out")"
grep -q "signature of $tag verified" "$work/out" || fail "the signature was not checked"
need fugue-helper-cuda .installed-cuda lib/libgomp.so.1

install cpu
need fugue-helper-cpu .installed-cpu
has fugue-helper-cuda && fail "the cuda binary is still there: AppRun would pick it first"
has .installed-cuda && fail "the cuda marker is still there: a cuda reinstall would be skipped"
[[ $(cat "$hd/lib/libgomp.so.1") == cpu ]] || fail "the cuda libraries were not replaced"

install cuda
need fugue-helper-cuda .installed-cuda
has fugue-helper-cpu && fail "switching back to cuda left the cpu binary"

: >"$work/curl.log"; install cuda
grep -q 'nothing to do' "$work/out" || fail "the same release again should be skipped"
grep -q 'tar.zst' "$work/curl.log" && fail "a current helper was downloaded again"

rm "$hd/fugue-helper-cuda" # marker stays: a repair must still reinstall
install cuda
need fugue-helper-cuda
compgen -G "$work/data/fugue/.install.*" >/dev/null && fail "the download folder beside the helper is left: $(ls -A "$work/data/fugue")"

# Free space (#1059): the download and what it unpacks to (twice the tarball's listed size) and 256 MiB, beside the helper folder, checked before
# any download. A df that says $FREE_KB free.
# shellcheck disable=SC2016 # the fake's own variables
printf '#!/bin/sh\necho "Filesystem 1024-blocks Used Available Capacity Mounted on"\necho "fake 1 1 $FREE_KB 99%% $2"\n' >"$fakebin/df"; chmod +x "$fakebin/df"
rm -rf "$hd"
# A full disk: 0 free, and the folder the downloads go in cannot be written, so anything written before the check fails with its own error.
export FREE_KB=0
chmod a-w "$work/data/fugue"
refused "no free space" "not enough free space in $work/data/fugue: this needs about 257 MB there"
chmod u+w "$work/data/fugue"
[[ $(grep -vc '^==> ' "$work/out") == 1 ]] || fail "a full disk said more than the plain message: $(cat "$work/out")"
compgen -G "$work/data/fugue/.install.*" >/dev/null && fail "a refused install left its download folder"
export FREE_KB=400000 # 390 MB: room for a small tarball, not for one listed at 100 MB (300 MB and the margin)
install cpu
rm -rf "$hd"
sed -i -E "s|\"size\": [0-9]+, (\"browser_download_url\": \"[^\"]*/${tarballs[2]}\")|\"size\": 100000000, \\1|g" "$fix/release.json"
refused "a tarball listed bigger than the room" "this needs about 543 MB there (the downloads and the unpacked helper), and 390 MB are free"
cp "$work/release.json" "$fix/release.json"; rm "$fakebin/df"; unset FREE_KB

# no zstd: refuse before any download (the release list is read to learn whether there is a tarball)
rm -rf "$hd"; : >"$work/curl.log"
if PATH="$fakebin:$tools" bash "$script" --helper-only --helper cuda >"$work/out" 2>&1; then fail "installed without zstd"; fi
grep -q 'zstd' "$work/out" || fail "the missing zstd is not named: $(cat "$work/out")"
grep -q 'tar.zst' "$work/curl.log" && fail "a tarball was downloaded before the zstd check: $(cat "$work/curl.log")"
[[ ! -e $hd ]] || fail "a helper folder was made without zstd"

# no zstd and a release without the tarball: nothing to unpack, so no complaint
rm -rf "$hd"; : >"$work/curl.log"
printf '[{"tag_name": "%s", "assets": [{"browser_download_url": "https://example.test/bmaltais/fugue/releases/download/%s/SHA256SUMS"}]}]\n' "$tag" "$tag" >"$fix/release.json"
PATH="$fakebin:$tools" bash "$script" --helper-only --helper cuda >"$work/out" 2>&1 || fail "no tarball in the release must not need zstd: $(cat "$work/out")"
grep -q 'zstd' "$work/out" && fail "zstd was asked for with no tarball to unpack"

# the driver floor: the CUDA helper is CUDA 13.0, so a driver below 580 is never given it by itself (Vulkan if there is a loader)
printf '#!/bin/sh\ncase "$*" in *driver_version*) echo 570.86.16 ;; esac\n' >"$fakebin/nvidia-smi"; chmod +x "$fakebin/nvidia-smi"
PATH="$fakebin:$PATH" bash "$script" --dry-run --helper-only >"$work/out" 2>&1 || fail "an old driver: $(cat "$work/out")"
grep -q 'the NVIDIA driver is 570; the CUDA helper (CUDA 13.0) needs 580' "$work/out" || fail "an old driver is not said: $(cat "$work/out")"
grep -q 'helper tarball: cuda' "$work/out" && fail "an old driver got the CUDA helper: $(cat "$work/out")"
printf '#!/bin/sh\ncase "$*" in *driver_version*) echo 580.95.05 ;; esac\n' >"$fakebin/nvidia-smi"
PATH="$fakebin:$PATH" bash "$script" --dry-run --helper-only >"$work/out" 2>&1 || fail "a 580 driver: $(cat "$work/out")"
grep -q 'helper tarball: cuda' "$work/out" || fail "a 580 driver did not get the CUDA helper: $(cat "$work/out")"
rm "$fakebin/nvidia-smi"
echo "install_helper: ok"
