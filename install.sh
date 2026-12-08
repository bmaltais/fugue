#!/usr/bin/env bash
# Install or upgrade Fugue from its latest GitHub release.
#
#   curl -fsSL https://raw.githubusercontent.com/bmaltais/fugue/main/install.sh | bash
#   curl -fsSL .../install.sh | bash -s -- --dry-run      # show what would happen, change nothing
#   curl -fsSL .../install.sh | bash -s -- --version v0.1.0-test12
#
# On Arch Linux, Omarchy, Arch Linux ARM and Asahi it downloads the packages for the system, verifies them
# against the release's SHA256SUMS, and installs them with `sudo pacman -U`. On any other Linux (no pacman) it
# falls back to the AppImage (x86_64): it goes to ~/.local/bin/fugue (--dir to change it), is verified the same
# way, and gets a launcher entry, an icon and the file types in ~/.local/share (--no-desktop to skip that).
# --appimage chooses the AppImage on an Arch system too.
#
# The packages use the system's libraries, so the downloaded program is started before sudo, and the installed one afterwards. One built for
# newer libraries than the system has fails in the loader: nothing is installed then, and the AppImage, which carries its own, is suggested.
#
# SHA256SUMS is signed (Ed25519, over "<tag>\n" and the file; docs/release.md) and the signature is checked with the public key below,
# so a file replaced in the release is refused, not only a damaged download. It needs the openssl command, 3.0 or newer.
# --allow-unsigned goes on when nothing can be checked: a release before v0.1.0-test10, which has no signature, or no such openssl.
# A signature that can be checked and is wrong, or is missing from a newer release, is always refused.
#
# The AppImage ships no generation helper. On x86_64 without pacman the script then also downloads the helper
# tarball for the machine: the CUDA one when an NVIDIA driver is present, else the Vulkan one when a Vulkan loader
# is, and unpacks it into ~/.local/share/fugue/helper, where the AppImage looks (docs/helper.md). --no-helper skips
# that, --helper cuda|vulkan|cpu chooses the backend, --helper-only installs only the helper (what the window's
# "faster generation" notice copies) and works with an AppImage already installed. A helper install replaces the helper before it (binary, libs,
# licences, markers): AppRun prefers cuda, then vulkan, then cpu, so a leftover cuda binary would shadow a cpu install. Unpacking
# needs zstd, checked before anything is downloaded. A release without the tarball is reported and the rest carries on.
#
# Everything is downloaded and unpacked in a folder beside the helper's (~/.local/share/fugue/.install.*), not in /tmp, which is often memory:
# the CUDA tarball is 1.2 GB and unpacks to 2.2 GB, and the unpacked helper then moves in without a copy. The free space there is checked
# before anything is written, and the folder goes when the script ends, done or not.
set -euo pipefail

repo="bmaltais/fugue"
dry=0
want=""
cuda=auto # auto | yes | no
mode=auto # auto | appimage
bindir="${HOME}/.local/bin"
desktop=1
helper=auto # auto | none | cuda | vulkan | cpu: the helper tarball (x86_64, no pacman)
helper_only=0
allow_unsigned=0
installed_bin=/usr/bin/fugue # what the pacman package installs (the install_helper test puts a stand-in here)
# packaging/release-signing-public.pem, the key Fugue itself trusts (the install_helper test compares them).
public_key='-----BEGIN PUBLIC KEY-----
MCowBQYDK2VwAyEAgseIiYFaqyM9yyIpkgjJfcSJzZYxbqzjDES71i0DkRo=
-----END PUBLIC KEY-----'

usage() { echo "usage: install.sh [--dry-run] [--version TAG] [--cuda | --no-cuda] [--appimage] [--dir FOLDER] [--no-desktop] [--no-helper | --helper cuda|vulkan|cpu | --helper-only] [--allow-unsigned]"; }
die() { echo "fugue install: $*" >&2; exit 1; }
say() { echo "==> $*"; }
appimage_hint="add --appimage (curl -fsSL https://raw.githubusercontent.com/bmaltais/fugue/main/install.sh | bash -s -- --appimage)"
# starts <program>: it runs here. Every symbol is bound at start, so a missing one shows now; $start_out keeps what it said.
starts() { start_out="$(LD_BIND_NOW=1 "$1" --version 2>&1)"; }
# need_space <folder> <bytes>: stop before anything is written unless <folder> (or, while it does not exist, the folder it would be made in) has
# room for <bytes> and a margin, saying how much is needed there.
# A helper tarball needs its download and what it unpacks to (under twice its size: the CUDA one is 1.2 GB and unpacks to 2.2 GB; the small ones
# unpack to 3.5 times, which the margin covers). src/engine/pairing.cpp asks the same of a paired host (kUnpackedPerDownloaded, kFreeSpaceMarginBytes).
unpacked_per_downloaded=2
space_margin=$((256 * 1024 * 1024))
need_space() {
  local free_kb need_kb at=$1
  while [[ ! -e $at && $at == */* ]]; do at="${at%/*}"; done
  free_kb="$(df -Pk "${at:-/}" 2>/dev/null | awk 'NR==2 {print $4}' || true)"
  [[ $free_kb =~ ^[0-9]+$ ]] || return 0 # df could not tell: a download that runs out of room still fails
  need_kb=$((($2 + space_margin) / 1024))
  ((free_kb >= need_kb)) || die "not enough free space in $1: this needs about $((need_kb / 1024 + 1)) MB there (the downloads and the unpacked helper), and $((free_kb / 1024)) MB are free. Nothing was installed or changed"
}
check_installed() {
  starts "$installed_bin" || die "fugue is installed but does not start. It said: $start_out
Remove it with \`sudo pacman -R fugue\`, then install the AppImage, which carries its own libraries: $appimage_hint"
}

while (($#)); do
  case "$1" in
    --dry-run) dry=1 ;;
    --version) want="${2:-}"; [[ -n $want ]] || die "--version needs a tag, e.g. v0.1.0-test12"; shift ;;
    --cuda) cuda=yes ;;
    --no-cuda) cuda=no ;;
    --appimage) mode=appimage ;;
    --dir) bindir="${2:-}"; [[ -n $bindir ]] || die "--dir needs a folder"; shift ;;
    --no-desktop) desktop=0 ;;
    --no-helper) helper=none ;;
    --helper) helper="${2:-}"; [[ $helper =~ ^(cuda|vulkan|cpu)$ ]] || die "--helper needs cuda, vulkan or cpu"; shift ;;
    --helper-only) helper_only=1 ;;
    --allow-unsigned) allow_unsigned=1 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown option: $1 (try --help)" ;;
  esac
  shift
done

# --- the system ---------------------------------------------------------------------------------
if ((helper_only)); then
  mode=appimage # only the tarball is installed, which needs no pacman
  [[ $helper != none ]] || die "--helper-only and --no-helper contradict each other"
elif [[ $mode == auto ]]; then
  if command -v pacman >/dev/null; then mode=pacman; else mode=appimage; fi
else
  command -v curl >/dev/null || die "missing tool: curl"
fi
if [[ $mode == pacman ]]; then
  for tool in curl sha256sum; do command -v "$tool" >/dev/null || die "missing tool: $tool"; done
else
  for tool in curl sha256sum; do command -v "$tool" >/dev/null || die "missing tool: $tool"; done
fi
can_verify=0
if command -v openssl >/dev/null && [[ "$(openssl pkeyutl -help 2>&1 || true)" == *-rawin* ]]; then can_verify=1; fi
if ((! can_verify && ! allow_unsigned)); then
  die "the openssl command, 3.0 or newer, is needed to check the release's signature: install the openssl package, or pass --allow-unsigned to rely on the checksums alone. Nothing was downloaded or changed"
fi
case "$(uname -m)" in
  x86_64) arch=x86_64 ;;
  aarch64) arch=aarch64 ;;
  *) die "unsupported architecture: $(uname -m) (packages exist for x86_64 and aarch64)" ;;
esac
if [[ $mode == appimage && $arch != x86_64 ]]; then
  die "the AppImage exists for x86_64 only, and this is $arch. On Arch Linux ARM or Asahi use the pacman packages; elsewhere build from source: https://github.com/$repo#install-by-hand"
fi
have_nvidia=0
if command -v nvidia-smi >/dev/null && nvidia-smi -L >/dev/null 2>&1; then have_nvidia=1
elif [[ -e /proc/driver/nvidia/version ]]; then have_nvidia=1; fi
# The CUDA helper is CUDA 13.0, which needs driver 580 or newer (kCudaMinDriver in src/engine/pairing.h); an unknown version counts as new enough.
driver_major="$(nvidia-smi --query-gpu=driver_version --format=csv,noheader 2>/dev/null | head -n 1 | cut -d. -f1 || true)"
old_nvidia_driver() { [[ $driver_major =~ ^[0-9]+$ ]] && ((driver_major < 580)); }
have_vulkan=0
ldconfig_bin="$(command -v ldconfig || echo /sbin/ldconfig)"
if { [[ -x $ldconfig_bin ]] && "$ldconfig_bin" -p 2>/dev/null | grep -q 'libvulkan\.so\.1'; } \
  || compgen -G '/usr/lib*/libvulkan.so.1' >/dev/null || compgen -G '/usr/lib/*-linux-gnu/libvulkan.so.1' >/dev/null; then have_vulkan=1; fi
want_helper=0
if [[ $cuda == yes || ( $cuda == auto && $have_nvidia == 1 ) ]]; then want_helper=1; fi
if [[ $mode == appimage ]]; then
  want_helper=0
fi
if ((want_helper)) && [[ $arch != x86_64 ]]; then
  say "the CUDA helper package exists for x86_64 only; on $arch see docs for the helper tarball. Installing Fugue alone."
  want_helper=0
fi
if ((want_helper)) && old_nvidia_driver; then
  # fugue-helper-cuda depends on nvidia-utils>=580, so pacman would refuse the whole transaction; the fugue package carries the Vulkan helper.
  # An installed fugue-helper-cuda is still the one Fugue prefers, so the Vulkan helper runs only once it is gone (never removed here).
  if pacman -Q fugue-helper-cuda >/dev/null 2>&1; then
    say "the NVIDIA driver is $driver_major; the installed fugue-helper-cuda (CUDA 13.0) needs 580 or newer: update the driver, or run \`sudo pacman -R fugue-helper-cuda\` to use the Vulkan helper. Installing Fugue without updating it"
  else
    say "the NVIDIA driver is $driver_major; the CUDA helper (CUDA 13.0) needs 580 or newer: installing Fugue without it (its Vulkan helper runs instead; update the driver for CUDA)"
  fi
  want_helper=0
fi
# The helper tarball: the AppImage has none inside (docs/helper.md). Portable builds exist for x86_64.
tarball=""
if [[ $mode == appimage && $helper != none ]]; then
  if [[ $arch != x86_64 ]]; then
    say "the helper tarballs exist for x86_64 only; skipping the helper on $arch"
  elif [[ $helper != auto ]]; then tarball=$helper
  elif [[ $cuda != no && $have_nvidia == 1 ]] && ! old_nvidia_driver; then tarball=cuda
  elif [[ $have_vulkan == 1 ]]; then
    tarball=vulkan
    [[ $cuda != no && $have_nvidia == 1 ]] && say "the NVIDIA driver is $driver_major; the CUDA helper (CUDA 13.0) needs 580 or newer: installing the Vulkan helper (update the driver for CUDA)"
  elif [[ $have_nvidia == 1 ]] && old_nvidia_driver; then
    say "the NVIDIA driver is $driver_major; the CUDA helper (CUDA 13.0) needs 580 or newer, and no Vulkan loader was found: no generation helper installed (update the driver, or --helper cpu)"
  else say "no NVIDIA driver and no Vulkan loader found: no generation helper installed (--helper cpu for the slow CPU one)"
  fi
fi
if ((helper_only)) && [[ -z $tarball ]]; then exit 0; fi # said above why
if [[ $mode == appimage ]]; then
  what="no pacman: using the AppImage"; ((helper_only)) && what="helper only"
  say "system: $arch, $what, NVIDIA GPU: $([[ $have_nvidia == 1 ]] && echo yes || echo no), Vulkan loader: $([[ $have_vulkan == 1 ]] && echo yes || echo no), helper tarball: ${tarball:-none}"
else
  say "system: $arch, NVIDIA GPU: $([[ $have_nvidia == 1 ]] && echo yes || echo no), CUDA helper: $([[ $want_helper == 1 ]] && echo yes || echo no)"
fi

# A version as sort -V orders it: "~" before a pre-release, so v0.1.0-test12 and 0.1.0_test12-1 come before v0.1.0 and 0.1.0-1.
ver_key() { printf '%s\n' "$1" | sed -E 's/^v//; s/[-_]([A-Za-z])/~\1/'; }
older() { # older A B: A is an older version than B
  local a b
  a="$(ver_key "$1")"; b="$(ver_key "$2")"
  [[ $a != "$b" && $(printf '%s\n' "$a" "$b" | sort -V | sed -n 1p) == "$a" ]]
}

# --- the release ---------------------------------------------------------------------------------
api="https://api.github.com/repos/$repo/releases"
if [[ -n $want ]]; then url="$api/tags/$want"; else url="$api"; fi
json="$(curl -fsSL -H 'Accept: application/vnd.github+json' "$url")" || die "could not read the release list ($url)"
urls="$(printf '%s' "$json" | grep -o '"browser_download_url": *"[^"]*"' | sed 's/.*"\(https[^"]*\)"/\1/' || true)"
[[ -n $urls ]] || die "no release assets found"
# "<url> <bytes>" of each asset: in the API's JSON an asset's "size" comes before its "browser_download_url" (0: not given).
sizes="$(printf '%s' "$json" | grep -oE '"size": *[0-9]+|"browser_download_url": *"[^"]*"' | awk -F'"' '$2 == "size" {s = $3; gsub(/[^0-9]/, "", s); next} {print $4, s + 0; s = 0}' || true)"
size_of() { printf '%s\n' "$sizes" | awk -v u="$1" '$1 == u {print $2; found = 1; exit} END {if (!found) print 0}'; }
if [[ -n $want ]]; then
  tag="$want"
else
  # The newest version with a SHA256SUMS (a release still being built has none yet), pre-releases included (Fugue is still a test
  # release). By version, never by the list's order: the rolling helper-main release is in it too, often first.
  tag=""
  for t in $(printf '%s\n' "$urls" | sed -n 's|.*/download/\(v[0-9][A-Za-z0-9._-]*\)/SHA256SUMS$|\1|p'); do
    if [[ -z $tag ]] || older "$tag" "$t"; then tag="$t"; fi
  done
  [[ -n $tag ]] || die "no release with a SHA256SUMS found"
fi
[[ $tag =~ ^[A-Za-z0-9._-]+$ ]] || die "\"$tag\" is not a release tag"
urls="$(printf '%s\n' "$urls" | grep -F "/download/$tag/" || true)"
say "release: $tag"

pick() { printf '%s\n' "$urls" | grep -E "/$1-[0-9][^/]*-$arch\.pkg\.tar\.zst\$" | head -1 || true; }
helper_url=""
tarball_url=""
if ((helper_only)); then
  fugue_url=""
elif [[ $mode == appimage ]]; then
  fugue_url="$(printf '%s\n' "$urls" | grep -E "/Fugue-[0-9][^/]*-$arch\.AppImage\$" | head -1 || true)"
  [[ -n $fugue_url ]] || die "release $tag has no AppImage for $arch"
else
  fugue_url="$(pick fugue)"
  [[ -n $fugue_url ]] || die "release $tag has no fugue package for $arch"
  if ((want_helper)); then
    helper_url="$(pick fugue-helper-cuda)"
    [[ -n $helper_url ]] || { say "release $tag has no CUDA helper package for $arch; installing Fugue alone"; want_helper=0; }
  fi
fi
if [[ -n $tarball ]]; then
  tarball_url="$(printf '%s\n' "$urls" | grep -E "/fugue-helper-$tarball-$arch-linux\.tar\.zst\$" | head -1 || true)"
  if [[ -z $tarball_url ]]; then
    say "release $tag has no $tarball helper tarball for $arch: installing without it (docs/helper.md says how to build one)"
    ((helper_only)) && exit 0
    tarball=""
  fi
  # A tarball is unpacked with zstd: find out now, before anything is downloaded (the CUDA one is about 1.2 GB).
  if [[ -n $tarball_url ]]; then
    command -v zstd >/dev/null || die "missing tool: zstd (install the zstd package: the helper tarball needs it to unpack; or pass --no-helper). Nothing was downloaded or changed"
  fi
fi
sums_url="$(printf '%s\n' "$urls" | grep '/SHA256SUMS$' | head -1 || true)"
[[ -n $sums_url ]] || die "release $tag has no SHA256SUMS: refusing to install unverified files"

# --- install or upgrade? ---------------------------------------------------------------------------
pkgver_of() { # .../fugue-0.1.0_test2-1-x86_64.pkg.tar.zst -> 0.1.0_test2-1
  local f="${1##*/}"
  f="${f%"-$arch.pkg.tar.zst"}"
  echo "${f#fugue-}"
}
app_ver() { # Fugue-0.1.0_test2-x86_64.AppImage -> 0.1.0_test2
  local f="${1#Fugue-}"
  echo "${f%"-$arch.AppImage"}"
}
helper_dir="${XDG_DATA_HOME:-$HOME/.local/share}/fugue/helper"
app_current=0
if ((helper_only)); then
  say "installing the $tarball helper into $helper_dir"
elif [[ $mode == appimage ]]; then
  # The AppImage prints no release name, so the file name of what this script installed is kept beside it.
  dest="$bindir/fugue"
  marker="${XDG_DATA_HOME:-$HOME/.local/share}/fugue/appimage-installed"
  new_name="${fugue_url##*/}"
  if [[ -x $dest && -f $marker && $(cat "$marker") == "$new_name" && -z $want ]]; then
    app_current=1
    say "$dest is $new_name, the latest"
  elif [[ -x $dest && -f $marker && -z $want ]] && older "$(app_ver "$new_name")" "$(app_ver "$(cat "$marker")")"; then
    die "$dest is $(cat "$marker"), newer than $tag, the newest release to be had: not going back (--version $tag does)"
  else
    say "$([[ -x $dest ]] && echo upgrading || echo installing) $new_name to $dest"
  fi
else
  new_ver="$(pkgver_of "$fugue_url")"
  if old_ver="$(pacman -Q fugue 2>/dev/null | cut -d' ' -f2)" && [[ -n $old_ver ]]; then
    if [[ -z $want ]] && ! older "$old_ver" "$new_ver"; then
      ((dry)) || check_installed
      say "fugue $old_ver is installed and is up to date (latest: $new_ver)"; exit 0
    fi
    say "upgrading fugue $old_ver -> $new_ver"
  else
    say "installing fugue $new_ver"
  fi
fi

# --- what to download ---------------------------------------------------------------------------------
# SHA256SUMS is read into memory, its exact bytes kept (the "." guards its last newline): it says whether the helper is already current, so
# what to download and the room that needs, which is checked before anything is written. Its signature is checked after, before any download.
# Up to that check nothing touches the disk, not even a here-string's temp file: on a full disk the plain message comes first.
sums="$(curl -fsSL "$sums_url" && echo .)" || die "could not download $tag's SHA256SUMS ($sums_url)"
sums="${sums%.}"
sum_of() { printf '%s' "$sums" | awk -v name="$1" '$2 == name || $2 == "*" name { print $1; exit }'; }
todo=()
((helper_only || app_current)) || todo+=("$fugue_url")
[[ -n $helper_url ]] && todo+=("$helper_url")
helper_marker=""
if [[ -n $tarball_url ]]; then
  tarball_file="${tarball_url##*/}"
  tarball_sum="$(sum_of "$tarball_file")"
  [[ -n $tarball_sum ]] || die "$tarball_file is not in SHA256SUMS"
  helper_marker="$helper_dir/.installed-$tarball"
  if [[ -z $want && -f $helper_marker && -x $helper_dir/fugue-helper-$tarball ]] && older "$tag" "$(cut -d' ' -f1 "$helper_marker")"; then
    die "the $tarball helper in $helper_dir is $(cut -d' ' -f1 "$helper_marker")'s, newer than $tag, the newest release to be had: not going back (--version $tag does)"
  fi
  if [[ -f $helper_marker && -x $helper_dir/fugue-helper-$tarball && $(cat "$helper_marker") == "$tag $tarball_sum" ]]; then
    say "the $tarball helper in $helper_dir is $tag's: nothing to do for it"
  else
    todo+=("$tarball_url")
  fi
fi
if ((${#todo[@]} == 0)); then say "nothing to do"; exit 0; fi
stage_root="$(dirname "$helper_dir")"
bytes=0
for u in "${todo[@]}"; do
  size="$(size_of "$u")"
  bytes=$((bytes + size))
  if [[ $u == "$tarball_url" ]]; then bytes=$((bytes + unpacked_per_downloaded * size)); fi
done
need_space "$stage_root" "$bytes"

mkdir -p "$stage_root"
work="$(mktemp -d "$stage_root/.install.XXXXXX")"; trap 'rm -rf "$work"; rmdir "$stage_root" 2>/dev/null || true' EXIT
printf '%s' "$sums" >"$work/SHA256SUMS"
sig_url="$(printf '%s\n' "$urls" | grep '/SHA256SUMS\.sig$' | head -1 || true)"
if [[ -n $sig_url ]] && ((can_verify)); then
  curl -fsSL -o "$work/SHA256SUMS.sig" "$sig_url"
  printf '%s\n' "$public_key" >"$work/key.pem"
  again="If $tag came out in the last minutes, try again later."
  { printf '%s\n' "$tag"; cat "$work/SHA256SUMS"; } >"$work/message"
  openssl base64 -d -A -in "$work/SHA256SUMS.sig" -out "$work/signature" 2>/dev/null || true
  [[ -s $work/signature ]] || die "the signature of $tag's SHA256SUMS is not readable: refusing to install. $again"
  if ! openssl pkeyutl -verify -rawin -pubin -inkey "$work/key.pem" -in "$work/message" -sigfile "$work/signature" >"$work/verify" 2>&1; then
    grep -q 'Signature Verification Failure' "$work/verify" \
      || die "openssl could not check the signature of $tag's SHA256SUMS: refusing to install. It said: $(sed -n 1,3p "$work/verify")"
    die "the signature of $tag's SHA256SUMS does not verify: the release's files are not what Fugue signed. Refusing to install. $again"
  fi
  say "signature of $tag verified"
elif ((can_verify)) && ! older "$tag" v0.1.0-test10; then
  die "release $tag has no signature, and every release since v0.1.0-test10 is signed: refusing to install. If it came out in the last minutes, try again later"
elif ((! allow_unsigned)); then
  die "release $tag has no signature (releases before v0.1.0-test10 have none): pass --allow-unsigned to rely on the checksums alone"
else
  say "signature of $tag NOT checked (--allow-unsigned): the checksums catch a damaged download, not a replaced one"
fi
if ((dry)); then
  say "dry run: would download and verify:"; printf '    %s\n' "${todo[@]}"
  if [[ $mode == appimage ]]; then
    ((helper_only || app_current)) || say "dry run: would install it as $dest (mode 755)"
    ((desktop && ! helper_only && ! app_current)) && say "dry run: would add the launcher entry, icon and file types under ${XDG_DATA_HOME:-$HOME/.local/share} (applications, icons/hicolor, mime/packages)"
    [[ -n $tarball_url ]] && say "dry run: would unpack the $tarball helper into $helper_dir (the AppImage looks there)"
    case ":$PATH:" in *":$bindir:"*) ;; *) say "dry run: $bindir is not in PATH; you would add it to run \`fugue\` from a terminal" ;; esac
  else
    say "dry run: would install with sudo pacman -U"
  fi
  exit 0
fi

# --- download, verify, install -----------------------------------------------------------------------
files=()
for u in "${todo[@]}"; do
  f="${u##*/}"; say "downloading $f"
  curl -fL --progress-bar -o "$work/$f" "$u"
  want_sum="$(sum_of "$f")"
  [[ -n $want_sum ]] || die "$f is not in SHA256SUMS"
  got_sum="$(sha256sum "$work/$f" | awk '{print $1}')"
  [[ $got_sum == "$want_sum" ]] || die "checksum mismatch for $f: refusing to install"
  [[ $f == *.AppImage || $f == *.pkg.tar.zst ]] && files+=("$work/$f")
done
if [[ $mode == pacman ]]; then
  say "checksums match; checking that fugue starts here"
  pkg="${fugue_url##*/}"
  mkdir "$work/probe"
  bsdtar -xf "$work/$pkg" -C "$work/probe" usr/bin/fugue || die "could not read usr/bin/fugue out of $pkg"
  # Only a version mismatch refuses: a library that is not here at all is one pacman is about to install.
  if ! starts "$work/probe/usr/bin/fugue" && why="$(grep -m1 -E "symbol lookup error|undefined symbol|version \`[^']*' not found" <<<"$start_out")"; then
    die "this fugue does not start on this system: it was built for other library versions. Nothing was installed or changed. It said: $why
Install the AppImage, which carries its own libraries: $appimage_hint
Or, if this system is behind on updates, update it and run this again."
  fi
  say "installing with sudo pacman -U"
  sudo pacman -U --noconfirm "${files[@]}" || die "pacman did not install fugue (see above). If it needs a newer library than your mirror offers, install the AppImage instead: $appimage_hint"
  check_installed
  say "done: run \`fugue\`"
  exit 0
fi

if [[ -n $tarball_url && -f $work/$tarball_file ]]; then
  # The tarball holds one folder; its content goes into the folder AppRun searches. A CUDA one carries its own lib/.
  say "unpacking the $tarball helper into $helper_dir"
  mkdir -p "$work/helper" "$helper_dir"
  tar --zstd --strip-components=1 -xf "$work/$tarball_file" -C "$work/helper"
  # One backend at a time: AppRun prefers cuda, then vulkan, then cpu, so a leftover binary of another backend
  # would shadow the one just installed. Its libraries, licences and marker go with it.
  rm -rf "${helper_dir:?}/lib" "${helper_dir:?}/licenses" "${helper_dir:?}"/fugue-helper-{cuda,vulkan,cpu} "${helper_dir:?}"/.installed-{cuda,vulkan,cpu}
  # Each unpacked entry replaces its namesake: a rename, as $work is beside the helper folder, so no second copy needs room.
  for entry in "$work/helper"/* "$work/helper"/.[!.]*; do
    [[ -e $entry ]] || continue
    rm -rf "${helper_dir:?}/${entry##*/}"
    mv "$entry" "$helper_dir/"
  done
  printf '%s %s\n' "$tag" "$tarball_sum" >"$helper_marker"
fi
if ((helper_only)); then
  say "done: the AppImage finds the helper in $helper_dir; restart Fugue"
  exit 0
fi

if ((${#files[@]})); then
  say "checksums match; installing to $dest"
  mkdir -p "$bindir"
  install -m 755 "${files[0]}" "$dest.new" && mv -f "$dest.new" "$dest"
  mkdir -p "$(dirname "$marker")" && printf '%s\n' "$new_name" >"$marker"
fi
if ((desktop && ${#files[@]})); then
  # What the pacman package installs under /usr/share, taken out of the AppImage (extracting needs no FUSE).
  data="${XDG_DATA_HOME:-$HOME/.local/share}"
  (cd "$work" && "$dest" --appimage-extract 'usr/share/applications/fugue.desktop' 'usr/share/applications/fugue-app.desktop' 'usr/share/mime/packages/fugue.xml' 'usr/share/icons/hicolor/*' >/dev/null) \
    || die "could not read the launcher files out of $dest (it is installed; rerun with --no-desktop to skip them)"
  share="$work/squashfs-root/usr/share"
  mkdir -p "$data/applications" "$data/mime/packages" "$data/icons"
  sed "s|^Exec=fugue |Exec=$dest |" "$share/applications/fugue.desktop" >"$data/applications/fugue.desktop"
  sed "s|^Exec=fugue |Exec=$dest |" "$share/applications/fugue-app.desktop" >"$data/applications/fugue-app.desktop" # opens a .fugueapp as an app
  cp "$share/mime/packages/fugue.xml" "$data/mime/packages/fugue.xml"
  cp -r "$share/icons/hicolor" "$data/icons/"
  command -v update-mime-database >/dev/null && update-mime-database "$data/mime" >/dev/null 2>&1 || true
  command -v update-desktop-database >/dev/null && update-desktop-database "$data/applications" >/dev/null 2>&1 || true
  command -v gtk-update-icon-cache >/dev/null && gtk-update-icon-cache -q -t "$data/icons/hicolor" >/dev/null 2>&1 || true
fi
case ":$PATH:" in *":$bindir:"*) ;; *) say "note: $bindir is not in your PATH" ;; esac
say "done: run \`fugue\` (window) or \`fugue run file.fugue\` (command line). It needs the host's GPU libraries, see docs/appimage.md"
