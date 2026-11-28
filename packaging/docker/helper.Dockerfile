# syntax=docker/dockerfile:1
# The Fugue helper (CUDA, x86_64) as a container image, for a rented GPU such as a RunPod pod (#735).
#
#   bin/build-helper-image        # builds it locally as fugue-helper:dev
#
# Stage 1 runs bin/package-helper's container build (the same pinned toolchain, portable CUDA architectures
# 75, 86, 89 and 120 with PTX for the rest, glibc 2.35), so the image and the release tarball are built the same way. They are not one
# artifact: the image takes only the binary (the CUDA runtime and cuBLAS come from the base image, libssl3 and libgomp from apt),
# the tarball bundles its own libraries, and the image adds libssl-dev to the build so that fetch by source is compiled in.
# Stage 2 holds the binary on NVIDIA's runtime image (the CUDA runtime and cuBLAS it links, nothing to compile with).
# The GPU driver is not in the image: the container runtime injects it (docker --gpus all, podman --device nvidia.com/gpu=all,
# RunPod). Pins: the build image is the one bin/package-helper names; the runtime image is the same CUDA 12.9.1 on
# Ubuntu 22.04, by digest. Move both together.

FROM docker.io/nvidia/cuda:12.9.1-devel-ubuntu22.04@sha256:bd4e2680a261c212f1e2fea241606f71497dc67a417f73175d794ec8212b5ba8 AS build
ARG FUGUE_JOBS=4
WORKDIR /src
COPY bin/build-helper bin/package-helper ./bin/
COPY helper ./helper
# OpenSSL's headers: the helper fetches models over TLS (--cache) only when it is built with them (helper/CMakeLists.txt).
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends libssl-dev >/dev/null && rm -rf /var/lib/apt/lists/*
RUN FUGUE_PACKAGE_IN_CONTAINER=1 FUGUE_JOBS="${FUGUE_JOBS}" CCACHE_DIR=/ccache bin/package-helper cuda /out \
 && mkdir /dist \
 && tar -C /out --use-compress-program=zstd -xf /out/fugue-helper-cuda-x86_64-linux.tar.zst \
 && cp /out/fugue-helper-cuda-x86_64-linux/fugue-helper-cuda /dist/ \
 && cp -r /out/fugue-helper-cuda-x86_64-linux/licenses /dist/licenses

FROM docker.io/nvidia/cuda:12.9.1-runtime-ubuntu22.04@sha256:d90541b92124899904e0860a4ac1955606b3bc45ad6cc9dab16567fd1111e326
RUN apt-get update -qq \
 && apt-get install -y -qq --no-install-recommends libgomp1 libssl3 ca-certificates util-linux \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --create-home --uid 10001 --shell /usr/sbin/nologin fugue \
 && mkdir -p /workspace/models /workspace/cache \
 && chown -R fugue:fugue /workspace
COPY --from=build /dist/fugue-helper-cuda /usr/local/bin/fugue-helper-cuda
COPY --from=build /dist/licenses /usr/share/doc/fugue-helper/licenses
COPY packaging/docker/helper-entrypoint.sh /usr/local/bin/fugue-helper-entrypoint
# A libgomp-less or driver-less start fails here, at build time, not on a rented GPU.
RUN ! env -u LD_LIBRARY_PATH ldd /usr/local/bin/fugue-helper-cuda | grep 'not found' | grep -v libcuda.so.1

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
