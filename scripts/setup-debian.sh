#!/bin/sh
# Everything a clean Debian 13 needs to build/test Lws in CI.
# Usage: scripts/setup-debian.sh [build|tests]
#   build (default): Android NDK r27c via sdkmanager + Java + wayland-scanner
#   tests: host toolchain, Wayland headers/scanner, Pillow, qemu and Android
#          system-image extraction tools (no Android SDK/NDK)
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
      libwayland-bin libwayland-dev"

if [ "$mode" = tests ]; then
  apt-get install -y --no-install-recommends $pkgs \
    python3 python3-pil qemu-user-static e2fsprogs android-sdk-libsparse-utils
  exit 0
fi

# Only the NDK is needed now: Lws is pure C and links Android system libraries
# (bionic, libandroid at runtime) instead of a Java/dex helper.
apt-get install -y --no-install-recommends $pkgs openjdk-21-jdk-headless sdkmanager

export ANDROID_HOME="$sdk" ANDROID_SDK_ROOT="$sdk"
mkdir -p "$sdk"
yes | sdkmanager --sdk_root="$sdk" --licenses >/dev/null 2>&1 || true
sdkmanager --sdk_root="$sdk" --install "ndk;$ndk_version"
