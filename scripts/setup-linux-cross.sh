#!/bin/sh
# Toolchain for the Linux ARM64 package, built on Debian bookworm so the
# resulting glibc baseline (2.36) runs on Debian 12/13 and Ubuntu 22.04/24.04
# (including Linux containers/chroots on Android devices).
set -e
apt-get update
apt-get install -y --no-install-recommends \
  ca-certificates git make file binutils \
  gcc-aarch64-linux-gnu libc6-dev-arm64-cross \
  libwayland-bin meson ninja-build pkg-config python3
