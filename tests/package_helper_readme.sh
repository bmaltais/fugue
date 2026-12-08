#!/usr/bin/env bash
# shellcheck disable=SC2034 # onnxruntime_version, cudnn_version and ort_gpu_source are read by the eval'd function
# bin/package-helper's licenses/README of a CUDA tarball, for the lib/ each arch bundles: it names every file of lib/ and only those, says
# where the CUDA runtime comes from, and refuses a file it cannot place or a licence it names that is missing. Uses the script's own function
# (cut out of it) on fake folders: no build, no network.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
script="$root/bin/package-helper"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
die() { echo "package-helper: $*" >&2; exit 2; }
body="$(sed -n '/^write_cuda_readme() {/,/^}/p' "$script")"
[[ -n $body ]] || fail "write_cuda_readme() not found in bin/package-helper"
eval "$body"
onnxruntime_version=1.32.0 cudnn_version=9.29.0.40

common=(libonnxruntime.so.1 libonnxruntime_providers_cuda.so libonnxruntime_providers_shared.so libcurand.so.10 libcurand.so.10.4.0.35
  libnvrtc.so.13 libnvrtc.so.13.0.88 libnvrtc-builtins.so.13.0 libnvrtc-builtins.so.13.0.88 libcudnn.so.9 libcudnn.so.9.29.0
  libcudnn_graph.so.9 libcudnn_engines_precompiled.so.9)
licences=(onnxruntime-LICENSE.txt onnxruntime-ThirdPartyNotices.txt libcurand-LICENSE.txt cuda_nvrtc-LICENSE.txt cudnn-LICENSE.txt
  OpenSSL-LICENSE-Apache-2.0.txt OpenSSL-copyright.txt)
make_tarball() { # folder lib-file...
  local d=$1; shift
  mkdir -p "$d/lib" "$d/licenses"
  for f in "$@"; do : >"$d/lib/$f"; done
  for f in "${licences[@]}"; do : >"$d/licenses/$f"; done
}
check_names_lib() { # folder: every file of lib/ is named, and no lib*.so name that is not in lib/
  local f readme
  readme="$(tr '\n' ' ' <"$1/licenses/README")"
  for f in "$1"/lib/*; do grep -qF "${f##*/}" <<<"$readme" || fail "$1: README does not name lib/${f##*/}"; done
  while read -r f; do
    [[ $f == libcuda.so.1 || -e $1/lib/$f ]] || fail "$1: README names $f, which is not in lib/"
  done < <(grep -oE 'lib[a-zA-Z_.-]*\.so[.0-9]*[0-9]' <<<"$readme" | sort -u)
}

# x86_64: libgomp, the CUDA runtime and cuBLAS bundled, NVRTC with its .alt build, ONNX Runtime from NuGet
x="$work/x86_64"
make_tarball "$x" "${common[@]}" libgomp.so.1 libcudart.so.13 libcublas.so.13 libcublasLt.so.13 libnvrtc.alt.so.13 libnvrtc.alt.so.13.0.88
: >"$x/licenses/libgomp-copyright.txt"; : >"$x/licenses/NVIDIA-CUDA-EULA.txt"
ort_gpu_source="Microsoft's NuGet package Microsoft.ML.OnnxRuntime.Gpu.Linux"
write_cuda_readme "$x"
check_names_lib "$x"
grep -q 'NuGet' "$x/licenses/README" || fail "x86_64: README does not name the NuGet package"
grep -q 'NVIDIA-CUDA-EULA.txt' "$x/licenses/README" || fail "x86_64: README does not name the CUDA EULA"
grep -q "host's CUDA 13" "$x/licenses/README" && fail "x86_64: README says the CUDA runtime comes from the host"
awk 'length > 120 { exit 1 }' "$x/licenses/README" || fail "x86_64: README has a line over 120 columns"

# aarch64: no libgomp, the host's CUDA runtime and cuBLAS, no .alt NVRTC, ONNX Runtime from PyPI
a="$work/aarch64"
make_tarball "$a" "${common[@]}"
ort_gpu_source="Microsoft's PyPI wheel onnxruntime-gpu"
write_cuda_readme "$a"
check_names_lib "$a"
grep -q "PyPI wheel onnxruntime-gpu" "$a/licenses/README" || fail "aarch64: README does not name the PyPI wheel"
grep -q "host's CUDA 13" "$a/licenses/README" || fail "aarch64: README does not say the CUDA runtime comes from the host"
grep -qE 'NVIDIA-CUDA-EULA|libgomp|\.alt' "$a/licenses/README" && fail "aarch64: README names what the aarch64 tarball lacks"

# a file it cannot place, and a licence it names that is missing, are refused
: >"$a/lib/libmystery.so.1"
(write_cuda_readme "$a") 2>/dev/null && fail "a lib/ file with no known licence was accepted"
rm "$a/lib/libmystery.so.1" "$a/licenses/cudnn-LICENSE.txt"
(write_cuda_readme "$a") 2>/dev/null && fail "a missing licence file was accepted"
echo "package_helper_readme: ok"
