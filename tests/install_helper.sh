#!/usr/bin/env bash
# install.sh against a fake release: curl, uname and the release are fixtures, HOME and XDG_DATA_HOME a scratch folder, no network, a key of
# its own. Covers the signature, which release is chosen, switching helper backends, a repair, and zstd missing before any download.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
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
# One release of the list: release <tag> <asset name>...
release() {
  local t=$1 sep="" f; shift
  printf '{"tag_name": "%s", "assets": [' "$t"
  for f in "$@"; do printf '%s{"browser_download_url": "https://example.test/bmaltais/fugue/releases/download/%s/%s"}' "$sep" "$t" "$f"; sep=","; done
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
# Serves $FIXTURES: the release list for the API url, the file of that name for a download.
out="" url=""
while (($#)); do case $1 in -o) out=$2; shift ;; -*) ;; *) url=$1 ;; esac; shift; done
echo "$url" >>"$CURL_LOG"
case $url in
  https://api.github.com/*) cat "$FIXTURES/release.json" ;;
  *) cp "$FIXTURES/${url##*/}" "$out" ;;
esac
FAKE
printf '#!/bin/sh\necho x86_64\n' >"$fakebin/uname"
chmod +x "$fakebin/curl" "$fakebin/uname"
# The tools install.sh uses, without zstd, for the "missing" case.
for t in bash env grep sed awk head tail cat tar mktemp rm cp mkdir dirname printf cut sort sha256sum install mv basename tr openssl base64; do
  p="$(command -v "$t" || true)"; [[ -n $p ]] && ln -sf "$p" "$tools/$t"
done

export FIXTURES="$fix" CURL_LOG="$work/curl.log" HOME="$work/home" XDG_DATA_HOME="$work/data" FUGUE_RELEASE_PUBLIC_KEY="$work/public.pem"
hd="$work/data/fugue/helper"
install() { PATH="$fakebin:$PATH" bash "$root/install.sh" --helper-only --helper "$1" >"$work/out" 2>&1 || { cat "$work/out" >&2; fail "install $1 failed"; }; }
has() { [[ -e $hd/$1 ]]; }
need() { local f; for f in "$@"; do has "$f" || fail "missing after install: $f"; done; }

# --- the signature ---
grep -qxF "$(sed -n 2p "$root/packaging/release-signing-public.pem")" "$root/install.sh" || fail "install.sh's public key is not packaging/release-signing-public.pem"
# refused <what> <words in the message> [install.sh option]: nothing is installed and no tarball downloaded
refused() {
  : >"$work/curl.log"
  if PATH="${path:-$fakebin:$PATH}" bash "$root/install.sh" --helper-only --helper cpu ${3:+"$3"} >"$work/out" 2>&1; then fail "installed with $1"; fi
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
(unset FUGUE_RELEASE_PUBLIC_KEY; refused "another key" "does not verify")
release "$tag" "${tarballs[@]}" SHA256SUMS >"$fix/release.json"
refused "no signature" "has no signature"
PATH="$fakebin:$PATH" bash "$root/install.sh" --helper-only --helper cpu --allow-unsigned >"$work/out" 2>&1 || fail "--allow-unsigned: $(cat "$work/out")"
grep -q 'NOT checked' "$work/out" || fail "--allow-unsigned does not say that nothing was checked"
rm -rf "$hd"; cp "$work/release.json" "$fix/release.json"
rm "$tools/openssl"; path="$fakebin:$tools"; refused "no openssl" "openssl 3.0"
printf '#!/bin/sh\necho "Usage: pkeyutl -verify"\n' >"$tools/openssl"; chmod +x "$tools/openssl"; refused "an openssl with no -rawin" "openssl 3.0"
rm "$tools/openssl"; ln -s "$(PATH=${PATH#"$fakebin:"} command -v openssl)" "$tools/openssl"; path=""

# --- the release ---
echo '['"$(release helper-main "${tarballs[@]}" SHA256SUMS SHA256SUMS.sig)"']' >"$fix/release.json"
refused "no version in the list" "no release with a SHA256SUMS"
cp "$work/release.json" "$fix/release.json"
if PATH="$fakebin:$PATH" bash "$root/install.sh" --appimage --no-helper >"$work/out" 2>&1; then fail "installed an AppImage the release has not"; fi
grep -q 'has no AppImage' "$work/out" || fail "a release with no AppImage is not said: $(cat "$work/out")"

# --- the helper ---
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

# no zstd: refuse before any download (the release list is read to learn whether there is a tarball)
rm -rf "$hd"; : >"$work/curl.log"
if PATH="$fakebin:$tools" bash "$root/install.sh" --helper-only --helper cuda >"$work/out" 2>&1; then fail "installed without zstd"; fi
grep -q 'zstd' "$work/out" || fail "the missing zstd is not named: $(cat "$work/out")"
grep -q 'tar.zst' "$work/curl.log" && fail "a tarball was downloaded before the zstd check: $(cat "$work/curl.log")"
[[ ! -e $hd ]] || fail "a helper folder was made without zstd"

# no zstd and a release without the tarball: nothing to unpack, so no complaint
rm -rf "$hd"; : >"$work/curl.log"
printf '[{"tag_name": "%s", "assets": [{"browser_download_url": "https://example.test/bmaltais/fugue/releases/download/%s/SHA256SUMS"}]}]\n' "$tag" "$tag" >"$fix/release.json"
PATH="$fakebin:$tools" bash "$root/install.sh" --helper-only --helper cuda >"$work/out" 2>&1 || fail "no tarball in the release must not need zstd: $(cat "$work/out")"
grep -q 'zstd' "$work/out" && fail "zstd was asked for with no tarball to unpack"
echo "install_helper: ok"
