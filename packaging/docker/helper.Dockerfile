# The Fugue helper (CUDA, x86_64) as a container image, for a rented GPU such as a RunPod pod (#735).
#
#   bin/build-helper-image        # builds it locally as fugue-helper:dev
#
# The image does not compile the helper: it unpacks the x86_64 CUDA tarball that bin/package-helper makes (the same pinned
# toolchain, portable CUDA architectures 75, 86, 89 and 120 with PTX for the rest, glibc 2.35), so the image and the release tarball
# are one build. The tarball arrives in the build context, in helper-dist/ beside its own .sha256 (a tag build: the release's, checked
# against SHA256SUMS and its attestation by the workflow; a build from main or by hand: made by bin/package-helper with the CI's
# ccache; bin/build-helper-image does both steps locally). Only the binary and the licences are taken: the CUDA runtime and cuBLAS
# come from the base image, libgomp from apt, the tarball's bundled libraries are left behind. OpenSSL is linked into the binary;
# ca-certificates is the CA bundle its https client trusts (the pod's idle stop, `fetch`; docs/helper.md, OpenSSL).
# The runtime stage holds that binary on NVIDIA's runtime image with cuDNN (the CUDA runtime and cuBLAS it links, nothing to compile with).
# The GPU driver is not in the image: the container runtime injects it (docker --gpus all, podman --device nvidia.com/gpu=all,
# RunPod). Pins: the runtime image is the same CUDA 12.9.1 as bin/package-helper's build image, on Ubuntu 22.04, by digest. Move both together.
# image.reconstruct (the 3D View) on the pod's GPU: ONNX Runtime's CUDA 12 build, from Microsoft's NuGet package
# Microsoft.ML.OnnxRuntime.Gpu.Linux (pinned with its sha256; 1.26 is the last CUDA 12 one there, and the version of the headers
# bin/package-helper builds the helper with: move them together), in /opt/onnxruntime/lib; its CUDA provider needs cuDNN 9, which is why
# the base is the cudnn-runtime image (NVIDIA's, so cuDNN comes under NVIDIA's own terms, not redistributed by us). The tarball's CPU copy
# of ONNX Runtime is left behind like its other libraries.

FROM docker.io/library/ubuntu:22.04@sha256:b000e69a50ff940390233025e7a337fb8469b509e2334fa4d018ac30f3e18cdb AS helper
ARG ASSET=fugue-helper-cuda-x86_64-linux.tar.zst
ARG ONNXRUNTIME_VERSION=1.26.0
ARG ONNXRUNTIME_GPU_SHA256=cf7943f58b9360fe1448c4baf40ac12ce4175978ecd3fe6f21a4c00976f63a59
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends zstd ca-certificates curl unzip >/dev/null && rm -rf /var/lib/apt/lists/*
# ONNX Runtime's GPU build: the library, the shared provider bridge and the CUDA provider (TensorRT's is left out), unmodified, with its notices.
RUN set -eu; \
    pkg=microsoft.ml.onnxruntime.gpu.linux; \
    curl -fsSL --retry 3 -o /tmp/ort.nupkg "https://api.nuget.org/v3-flatcontainer/$pkg/$ONNXRUNTIME_VERSION/$pkg.$ONNXRUNTIME_VERSION.nupkg"; \
    echo "$ONNXRUNTIME_GPU_SHA256  /tmp/ort.nupkg" | sha256sum -c -; \
    mkdir -p /dist/onnxruntime /dist/licenses-onnxruntime; \
    unzip -q -j /tmp/ort.nupkg runtimes/linux-x64/native/libonnxruntime.so runtimes/linux-x64/native/libonnxruntime_providers_shared.so \
      runtimes/linux-x64/native/libonnxruntime_providers_cuda.so -d /dist/onnxruntime; \
    mv /dist/onnxruntime/libonnxruntime.so /dist/onnxruntime/libonnxruntime.so.1; \
    unzip -q -j /tmp/ort.nupkg LICENSE ThirdPartyNotices.txt -d /dist/licenses-onnxruntime; \
    rm /tmp/ort.nupkg
# The tarball's sha256, checked by the workflow (or bin/build-helper-image) and again here against the file and its .sha256.
ARG HELPER_SHA256
WORKDIR /dl
COPY helper-dist/${ASSET} helper-dist/${ASSET}.sha256 ./
# The tarball holds one folder with the binary (rpath $ORIGIN/lib, which the runtime image does not need), lib/ and licenses/.
RUN set -eu; \
    [ -n "${HELPER_SHA256:-}" ] || { echo "needs --build-arg HELPER_SHA256=<the tarball's sha256>" >&2; exit 2; }; \
    own="$(awk '{print $1}' "$ASSET.sha256")"; have="$(sha256sum "$ASSET" | awk '{print $1}')"; \
    [ "$HELPER_SHA256" = "$have" ] && [ "$own" = "$have" ] || { echo "the checksum of $ASSET does not match: expected $HELPER_SHA256, $ASSET.sha256 says $own, the file is $have" >&2; exit 1; }; \
    mkdir -p /out /dist; tar --zstd -xf "$ASSET" -C /out --strip-components=1; \
    cp /out/fugue-helper-cuda /dist/ && cp -r /out/licenses /dist/licenses; \
    echo "fugue-helper, sha256 $have"

FROM docker.io/nvidia/cuda:12.9.1-cudnn-runtime-ubuntu22.04@sha256:59e37ec1a44489f498791a0ab8143422eeec2fe9381c67350bca87bac8e0cefb AS runtime
RUN apt-get update -qq \
 && apt-get install -y -qq --no-install-recommends libgomp1 ca-certificates util-linux \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --create-home --uid 10001 --shell /usr/sbin/nologin fugue \
 && mkdir -p /workspace/models /workspace/cache \
 && chown -R fugue:fugue /workspace
COPY --from=helper /dist/fugue-helper-cuda /usr/local/bin/fugue-helper-cuda
COPY --from=helper /dist/licenses /usr/share/doc/fugue-helper/licenses
COPY --from=helper /dist/onnxruntime /opt/onnxruntime/lib
COPY --from=helper /dist/licenses-onnxruntime /usr/share/doc/fugue-helper/licenses/onnxruntime
# The helper opens libonnxruntime.so.1 by name, through the loader's cache; ONNX Runtime finds its providers beside itself.
RUN echo /opt/onnxruntime/lib >/etc/ld.so.conf.d/onnxruntime.conf && ldconfig
# A libgomp-less or driver-less start fails here, at build time, not on a rented GPU; so does a CUDA provider that misses cuDNN or a CUDA library.
# (Only the binaries matter to this check, so it sits before the entrypoint: an entrypoint edit rebuilds the layers below it, not this one.)
RUN set -e; for f in /usr/local/bin/fugue-helper-cuda /opt/onnxruntime/lib/libonnxruntime.so.1 /opt/onnxruntime/lib/libonnxruntime_providers_cuda.so; do \
      if env -u LD_LIBRARY_PATH ldd "$f" | grep 'not found' | grep -v libcuda.so.1; then echo "$f: libraries missing" >&2; exit 1; fi; \
    done; \
    ldconfig -p | grep -q 'libonnxruntime.so.1 ' && ldconfig -p | grep -q 'libcudnn.so.9 '
COPY packaging/docker/helper-entrypoint.sh /usr/local/bin/fugue-helper-entrypoint

LABEL org.opencontainers.image.source="https://github.com/bmaltais/fugue" \
      org.opencontainers.image.description="fugue-helper (CUDA): Fugue's generation helper, serving over HTTP" \
      org.opencontainers.image.licenses="MIT"
# Root at start: the entrypoint makes the volume folders for uid 10001, then drops to it with no capabilities (setpriv) before the helper runs.
ENV FUGUE_MODELS=/workspace/models PORT=8765
EXPOSE 8765
VOLUME /workspace
# A TCP check: describe needs the key, and the helper has no key-less health route.
HEALTHCHECK --interval=30s --timeout=3s --start-period=20s --retries=3 \
  CMD bash -c 'exec 3<>/dev/tcp/127.0.0.1/${PORT:-8765}' || exit 1
ENTRYPOINT ["/usr/local/bin/fugue-helper-entrypoint"]
