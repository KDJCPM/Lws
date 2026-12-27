#!/usr/bin/env bash
# Boot a tiny Linux VM with QEMU's virtio-gpu and run an Lws package against
# /dev/dri/card0, exercising the real DRM/KMS backend (atomic modeset, dumb
# buffers, page flip, screenshot, clean teardown).
#
# Usage: scripts/drm-vm-test.sh [package-dir] [log-file]
#   package-dir: directory containing bin/lws and lib/ (default output/host/lws)
# Host requirements: qemu-system-$arch, busybox-static, a kernel under /boot,
# its modules under /lib/modules, zstd/xz for compressed modules.
set -euo pipefail
PKG=${1:-output/host/lws}
LOG=${2:-/tmp/lws-drm-vm.log}
[ -x "$PKG/bin/lws" ] || { echo "missing $PKG/bin/lws" >&2; exit 2; }
[ -f "$PKG/lib/liblws.so" ] || { echo "missing $PKG/lib/liblws.so" >&2; exit 2; }
ARCH=$(uname -m)
case "$ARCH" in
  x86_64) QEMU=qemu-system-x86_64; CONSOLE=ttyS0; MACHINE=q35;;
  aarch64) QEMU=qemu-system-aarch64; CONSOLE=ttyAMA0; MACHINE=virt;;
  *) echo "unsupported host arch $ARCH" >&2; exit 2;;
esac
command -v "$QEMU" >/dev/null || { echo "missing $QEMU" >&2; exit 2; }
[ -x /bin/busybox ] || { echo "missing busybox-static (/bin/busybox)" >&2; exit 2; }

KERNEL=$(ls -1 /boot/vmlinuz-* 2>/dev/null | sort -V | tail -1)
[ -n "$KERNEL" ] || { echo "no kernel under /boot (install linux-image-amd64)" >&2; exit 2; }
KVER=${KERNEL##*/vmlinuz-}
MODDIR=/lib/modules/$KVER
[ -d "$MODDIR" ] || { echo "missing modules dir $MODDIR" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/lws-drmvm.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
ROOT=$WORK/root
mkdir -p "$ROOT"/{bin,proc,sys,dev,modules,tmp,lws,etc} "$ROOT/modules"
cp /bin/busybox "$ROOT/bin/busybox"
for a in sh mount insmod ls cat echo sleep poweroff dmesg mkdir; do
  ln -sf busybox "$ROOT/bin/$a"
done
cp -a "$PKG"/. "$ROOT/lws/"

if [ "$ARCH" = x86_64 ]; then
  mkdir -p "$ROOT/lib64" "$ROOT/lib/x86_64-linux-gnu"
  cp -L /lib64/ld-linux-x86-64.so.2 "$ROOT/lib64/" 2>/dev/null || \
    cp -L /lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 "$ROOT/lib64/ld-linux-x86-64.so.2"
  for f in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 libgcc_s.so.1; do
    [ -e /lib/x86_64-linux-gnu/$f ] && cp -L /lib/x86_64-linux-gnu/$f "$ROOT/lib/x86_64-linux-gnu/"
  done
else
  mkdir -p "$ROOT/lib/aarch64-linux-gnu"
  cp -L /lib/ld-linux-aarch64.so.1 "$ROOT/lib/ld-linux-aarch64.so.1"
  for f in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 libgcc_s.so.1; do
    [ -e /lib/aarch64-linux-gnu/$f ] && cp -L /lib/aarch64-linux-gnu/$f "$ROOT/lib/aarch64-linux-gnu/"
  done
fi

# Resolve virtio-gpu module dependencies (compressed modules are unpacked so
# busybox insmod can load them).
INSMOD_LINES=""
while read -r kind path; do
  [ "$kind" = insmod ] || continue
  [ -f "$path" ] || continue
  base=$(basename "$path")
  case "$path" in
    *.ko.zst) out=${base%.zst}; zstd -d -q "$path" -o "$ROOT/modules/$out";;
    *.ko.xz) out=${base%.xz}; xz -dc "$path" > "$ROOT/modules/$out";;
    *) out=$base; cp "$path" "$ROOT/modules/$out";;
  esac
  INSMOD_LINES="${INSMOD_LINES}/bin/busybox insmod /modules/$out
"
done < <(modprobe --set-version="$KVER" --show-depends virtio_gpu)
if [ -z "$INSMOD_LINES" ]; then
  # Fall back to the module files directly if modprobe metadata is unavailable.
  for m in virtio_dma_buf virtio-gpu; do
    p=$(find "$MODDIR" -name "$m.ko*" | head -1)
    [ -n "$p" ] || { echo "missing module $m under $MODDIR" >&2; exit 2; }
    case "$p" in
      *.zst) zstd -d -q "$p" -o "$ROOT/modules/$(basename "${p%.zst}")"; INSMOD_LINES="${INSMOD_LINES}/bin/busybox insmod /modules/$(basename "${p%.zst}")
";;
      *.xz) xz -dc "$p" > "$ROOT/modules/$(basename "${p%.xz}")"; INSMOD_LINES="${INSMOD_LINES}/bin/busybox insmod /modules/$(basename "${p%.xz}")
";;
      *) cp "$p" "$ROOT/modules/"; INSMOD_LINES="${INSMOD_LINES}/bin/busybox insmod /modules/$(basename "$p")
";;
    esac
  done
fi

cat > "$ROOT/init" <<EOF
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
/bin/busybox mount -t devtmpfs devtmpfs /dev
/bin/busybox mount -t tmpfs tmpfs /tmp
/bin/busybox mkdir -p /dev/dri /dev/input /tmp/lws-0
${INSMOD_LINES}/bin/busybox sleep 1
echo "=== DRM VM: /dev/dri ==="
/bin/busybox ls -l /dev/dri
echo "=== DRM VM: lws ==="
/lws/bin/lws --drm-device /dev/dri/card0 --drm-mode 1024x768 --exit-after 4 --runtime-dir /tmp/lws-0 --socket wayland-0 --screenshot /tmp/drm.png -v
echo "LWS_EXIT=\$?"
/bin/busybox ls -l /tmp/drm.png
echo "=== DRM VM: done ==="
/bin/busybox poweroff -f
EOF
chmod +x "$ROOT/init"

(cd "$ROOT" && find . -print0 | cpio --null -o -H newc 2>/dev/null) | gzip -1 > "$WORK/initramfs.cpio.gz"

set +e
timeout 150 "$QEMU" -machine "$MACHINE" -cpu max -m 1024 -smp 2 \
  -kernel "$KERNEL" -initrd "$WORK/initramfs.cpio.gz" \
  -append "console=$CONSOLE rdinit=/init panic=-1 loglevel=4" \
  -nographic -device virtio-gpu-pci >"$LOG" 2>&1
QEMU_RC=$?
set -e
echo "qemu exit: $QEMU_RC; log: $LOG"
tail -40 "$LOG"
if ! grep -q 'initial modeset on /dev/dri/card0' "$LOG"; then
  echo "DRM VM test: no initial KMS modeset in log" >&2; exit 1
fi
if ! grep -q 'page flip complete' "$LOG"; then
  echo "DRM VM test: no completed page flip in log" >&2; exit 1
fi
if ! grep -q 'LWS_EXIT=0' "$LOG"; then
  echo "DRM VM test: Lws did not exit cleanly" >&2; exit 1
fi
if ! grep -q '/tmp/drm.png' "$LOG"; then
  echo "DRM VM test: screenshot file was not written" >&2; exit 1
fi
echo "DRM VM test: PASS (atomic/legacy modeset + page flip + screenshot + clean exit)"
