#!/bin/sh
# Everything a clean Debian 13 needs to cross-build Lws in CI.
# Usage: scripts/setup-debian.sh [build|tests]
#   build (default): musl ARM64 cross compiler, Android SDK/NDK and JDK
#   tests: only what the test job needs (no Android SDK)
set -e
mode=${1:-build}
sdk=${ANDROID_HOME:-/opt/android-sdk}
bindir=/usr/local/bin

[ "$(dpkg --print-architecture)" = amd64 ] || {
  echo "setup-debian.sh expects an amd64 Debian host" >&2
  exit 1
}

apt-get update
pkgs="ca-certificates git make gcc libc6-dev file python3 python3-pil \
      libwayland-bin libwayland-dev libffi-dev wayland-protocols"
if [ "$mode" = tests ]; then
  apt-get install -y --no-install-recommends $pkgs qemu-user-static
  exit 0
fi

dpkg --add-architecture arm64
apt-get update
apt-get install -y --no-install-recommends $pkgs \
  musl-dev:arm64 gcc-aarch64-linux-gnu linux-libc-dev:arm64 \
  openjdk-21-jdk-headless sdkmanager unzip

# Debian's musl and cross gcc behind an aarch64-linux-musl-gcc wrapper, as
# Zygone's setup does. musl ships no kernel headers, so lend it the arch ones.
k=/usr/local/lib/lws-kernel-headers/aarch64-linux-musl
mkdir -p "$k"
for d in linux asm-generic mtd rdma scsi sound video xen drm misc; do
  [ -d "/usr/include/$d" ] && ln -sfn "/usr/include/$d" "$k/$d"
done
ln -sfn "/usr/include/aarch64-linux-gnu/asm" "$k/asm"
cat >"$bindir/aarch64-linux-musl-gcc" <<EOF
#!/bin/sh
exec aarch64-linux-gnu-gcc -specs /usr/lib/aarch64-linux-musl/musl-gcc.specs -idirafter $k "\$@"
EOF
for t in ar ranlib nm strip; do
  printf '#!/bin/sh\nexec aarch64-linux-gnu-%s "$@"\n' "$t" >"$bindir/aarch64-linux-musl-$t"
  chmod 755 "$bindir/aarch64-linux-musl-$t"
done
chmod 755 "$bindir/aarch64-linux-musl-gcc"

# Android 10 is API 29; the NDK still builds with API 29 as the minimum.
export ANDROID_HOME="$sdk" ANDROID_SDK_ROOT="$sdk"
mkdir -p "$sdk"
yes | sdkmanager --sdk_root="$sdk" --licenses >/dev/null 2>&1 || true
sdkmanager --sdk_root="$sdk" --install \
  "platforms;android-36" "build-tools;36.0.0" "ndk;27.2.12479018"
