#!/usr/bin/env bash
# helper/onnxruntime.pins, the one list bin/package-helper bundles and `fugue pair --build` fetches on the host: every line is
# <arch> <name> <version> <sha256> <https url>, each CUDA architecture has the whole bundle, and package-helper's own reader
# (read_pins, cut out of it) finds every pin. No network.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
pins="$root/helper/onnxruntime.pins"
fail() { echo "FAIL: $*" >&2; exit 1; }
die() { fail "$*"; }
body="$(sed -n '/^read_pins() {/,/^}/p' "$root/bin/package-helper")"
[[ -n $body ]] || fail "read_pins() not found in bin/package-helper"
eval "$body"

while read -r arch name version sha url extra; do
  [[ -z $arch || $arch == \#* ]] && continue
  [[ $arch =~ ^(any|x86_64|aarch64)$ ]] || fail "$name: arch $arch"
  [[ -n $version && -z ${extra:-} ]] || fail "$name: not five fields"
  [[ $sha =~ ^[0-9a-f]{64}$ ]] || fail "$name ($arch): sha256 $sha"
  [[ $url == https://* ]] || fail "$name ($arch): $url is not https"
done <"$pins"

for arch in x86_64 aarch64; do
  onnxruntime_url="" ort_gpu_url="" cudnn_version="" nvidia_pins=()
  read_pins "$arch" "$pins"
  [[ -n $onnxruntime_url && -n $onnxruntime_version && -n $ort_gpu_url && -n $cudnn_version ]] || fail "$arch: a pin is missing"
  got="$(for pin in "${nvidia_pins[@]}"; do echo "${pin%% *}"; done | sort | paste -sd' ')"
  [[ $got == "cuda_nvrtc cudnn libcurand" ]] || fail "$arch: the NVIDIA pins are $got"
done
echo "onnxruntime_pins: ok"
