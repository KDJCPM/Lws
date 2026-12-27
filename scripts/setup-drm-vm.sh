#!/bin/sh
# Host tools for the DRM/KMS VM smoke test (x86-64 CI): QEMU, busybox, a
# kernel with virtio-gpu, and the usual host build deps.
set -e
apt-get update
apt-get install -y --no-install-recommends \
  ca-certificates git make gcc libc6-dev file binutils cpio gzip \
  libwayland-bin libwayland-dev meson ninja-build pkg-config python3 \
  qemu-system-x86 busybox-static linux-image-amd64 kmod zstd xz-utils
