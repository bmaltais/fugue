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
# The runtime stage holds that binary on NVIDIA's runtime image (the CUDA runtime and cuBLAS it links, nothing to compile with).
# The GPU driver is not in the image: the container runtime injects it (docker --gpus all, podman --device nvidia.com/gpu=all,
# RunPod). Pins: the runtime image is the same CUDA 12.9.1 as bin/package-helper's build image, on Ubuntu 22.04, by digest. Move both together.

FROM docker.io/library/ubuntu:22.04@sha256:b000e69a50ff940390233025e7a337fb8469b509e2334fa4d018ac30f3e18cdb AS helper
ARG ASSET=fugue-helper-cuda-x86_64-linux.tar.zst
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends zstd >/dev/null && rm -rf /var/lib/apt/lists/*
# The tarball's sha256, checked by the workflow (or bin/build-helper-image) and again here against the file and its .sha256.
ARG HELPER_SHA256
WORKDIR /dl
COPY helper-dist/${ASSET} helper-dist/${ASSET}.sha256 ./
# The tarball holds one folder with the binary (rpath $ORIGIN/lib, which the runtime image does not need), lib/ and licenses/.
RUN set -eu; \
    [ -n "${HELPER_SHA256:-}" ] || { echo "needs --build-arg HELPER_SHA256=<the tarball's sha256>" >&2; exit 2; }; \
    own="$(awk '{print $1}' "$ASSET.sha256")"; have="$(sha256sum "$ASSET" | awk '{print $1}')"; \
    [ "$HELPER_SHA256" = "$have" ] && [ "$own" = "$have" ] || { echo "the checksum of $ASSET does not match: expected $HELPER_SHA256, $ASSET.sha256 says $own, the file is $have" >&2; exit 1; }; \
    mkdir /out /dist; tar --zstd -xf "$ASSET" -C /out --strip-components=1; \
    cp /out/fugue-helper-cuda /dist/ && cp -r /out/licenses /dist/licenses; \
    echo "fugue-helper, sha256 $have"

FROM docker.io/nvidia/cuda:12.9.1-runtime-ubuntu22.04@sha256:d90541b92124899904e0860a4ac1955606b3bc45ad6cc9dab16567fd1111e326 AS runtime
RUN apt-get update -qq \
 && apt-get install -y -qq --no-install-recommends libgomp1 ca-certificates util-linux \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --create-home --uid 10001 --shell /usr/sbin/nologin fugue \
 && mkdir -p /workspace/models /workspace/cache \
 && chown -R fugue:fugue /workspace
COPY --from=helper /dist/fugue-helper-cuda /usr/local/bin/fugue-helper-cuda
COPY --from=helper /dist/licenses /usr/share/doc/fugue-helper/licenses
# A libgomp-less or driver-less start fails here, at build time, not on a rented GPU.
# (Only the binary matters to this check, so it sits before the entrypoint: an entrypoint edit rebuilds the layers below it, not this one.)
RUN ! env -u LD_LIBRARY_PATH ldd /usr/local/bin/fugue-helper-cuda | grep 'not found' | grep -v libcuda.so.1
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
