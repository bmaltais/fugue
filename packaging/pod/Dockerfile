# Fugue's RunPod pod image (ghcr.io/bmaltais/fugue-pod): the smallest base a pod needs before Fugue installs its helper over ssh
# (docs/spec.md 8.12). No CUDA toolkit and no helper: the helper tarball carries its CUDA runtime and cuBLAS, the ONNX CUDA add-on its
# cuDNN, cuRAND and NVRTC, and the host's NVIDIA runtime injects the driver (libcuda, nvidia-smi). Built and pushed by
# .github/workflows/pod-image.yml; bump VERSION with every change here.
#
# What the pod's scripts run, besides the base image's coreutils, findutils, grep, sed, mawk and util-linux (setsid):
#   openssh-server   sshd, started from PUBLIC_KEY by start.sh
#   curl, ca-certificates   the helper download (pairing's release plan) and the watchdog's RunPod API call
#   zstd             the helper tarballs are .tar.zst (tar is in the base)
#   tini             PID 1: reaps the orphans of ended ssh sessions, and keeps RunPod's env (RUNPOD_API_KEY, RUNPOD_POD_ID) in
#                    /proc/1/environ, where the bootstrap and the watchdog read it
FROM ubuntu:24.04

RUN apt-get update \
    && apt-get install -y --no-install-recommends openssh-server curl ca-certificates zstd tini \
    && rm -rf /var/lib/apt/lists/* /etc/ssh/ssh_host_*_key* \
    && mkdir -p /run/sshd

# The NVIDIA container runtime injects the driver's compute library (libcuda) and nvidia-smi only for the capabilities named here.
ENV NVIDIA_VISIBLE_DEVICES=all \
    NVIDIA_DRIVER_CAPABILITIES=compute,utility

COPY start.sh /start.sh
EXPOSE 22
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["/start.sh"]
