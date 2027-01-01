#!/usr/bin/env bash
# Standalone DRM/KMS test entry point (P0-2).
#
# Runs the QEMU virtio-gpu VM suite, which exercises the real DRM/KMS backend:
# atomic modeset, page flip, direct scanout of a fullscreen virtio-gpu dmabuf,
# CPU fallback for a dmabuf KMS cannot import, explicit sync (direct + Lws A ->
# nested B parent chain), screenshot and clean teardown.
#
# The container used for development has no free KMS card node (only an Adreno
# render node without syncobj), so the VM is the reproducible target. A real
# GPU host can run the same tests inside a VM or use the memfd fallback path;
# there is no generic EGL/GBM dmabuf allocator in this tree yet.
#
# Hotplug, multi-connector, VT switch, hardware cursor, libinput and libseat are
# NOT implemented/tested; they are reported as gaps below.
#
# Usage: scripts/drm-standalone-test.sh [LWS_PKG_DIR] [OUT_DIR]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PKG=${1:-$ROOT/output/host/lws}
OUT=${2:-$ROOT/tests/out-drm-standalone}
mkdir -p "$OUT"
echo "== QEMU virtio-gpu DRM VM test =="
"$ROOT/scripts/drm-vm-test.sh" "$PKG" "$OUT/vm.log"
echo "direct scanout (virtio-gpu XRGB8888 dmabuf), CPU fallback, explicit sync: PASS"
echo "hotplug: not implemented (no udev/netlink hotplug monitor; single connector/CRTC only)"
echo "VT switch: not implemented (DRM master loss/VT switch is not re-acquired)"
echo "multi-output / libinput / libseat: not implemented; hardware cursor plane: CPU + direct scanout (software fallback if unavailable)"
