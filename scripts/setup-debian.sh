#!/bin/sh
# Everything a clean Debian container needs to build/test Lws in CI.
# Usage: scripts/setup-debian.sh [build|tests]
#   build (default): Android NDK r27c + wayland-scanner + meson/ninja/libdrm build
#   tests: host toolchain, Wayland headers/scanner, meson/ninja (host libdrm),
#          Pillow, qemu, weston (nested Wayland tests), Android sysroot tools
set -e
mode=${1:-build}
sdk=${ANDROID_HOME:-/opt/android-sdk}
ndk_version=27.2.12479018

[ "$(dpkg --print-architecture)" = amd64 ] || {
  echo "setup-debian.sh expects an amd64 Debian host" >&2
  exit 1
}

apt-get update
pkgs="ca-certificates git make gcc libc6-dev file binutils curl unzip \
      libwayland-bin libwayland-dev meson ninja-build pkg-config python3"

if [ "$mode" = tests ]; then
  apt-get install -y --no-install-recommends $pkgs \
    python3-pil qemu-user-static weston wayland-utils e2fsprogs \
    libc6-arm64-cross foot wl-clipboard grim
  exit 0
fi

# The NDK is used for the Android 10 ARM64 package. JDK is only needed to run
# sdkmanager; Lws itself is pure C.
apt-get install -y --no-install-recommends $pkgs sdkmanager openjdk-21-jdk-headless

export ANDROID_HOME="$sdk" ANDROID_SDK_ROOT="$sdk"
mkdir -p "$sdk"
yes | sdkmanager --sdk_root="$sdk" --licenses >/dev/null 2>&1 || true
sdkmanager --sdk_root="$sdk" --install "ndk;$ndk_version"
