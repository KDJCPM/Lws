#!/usr/bin/env bash
# Real-GPU regression for the nested dmabuf pass-through: runs vkmark through
# Lws and checks that it selects a hardware Vulkan device (e.g. Adreno/turnip),
# not llvmpipe, and that GPU content reaches the parent compositor.
#
# Environment (from the supplied wayland/GPU launcher):
#   LWS_GPU_RUNTIME_DIR   runtime dir containing wayland-0 / lws-0 (default $HOME/Wayland)
#   LWS_WAYLAND_WRAPPER   optional launcher script (e.g. ../wayland) that sets up
#                         the Mesa/KGSL environment and execs "$@"
#   LD_PRELOAD / LD_LIBRARY_PATH / VK_ICD_FILENAMES etc. are inherited by vkmark
#   (for the container test: tva DRM shim + Mesa 27 turnip + wayland 1.26 +
#   libdisplay-info 0.3, see docs/VERIFICATION.md).
#
# If $LWS_GPU_RUNTIME_DIR/wayland-0 already exists, an existing parent
# compositor is used; otherwise weston --backend=headless --renderer=gl is
# started automatically for the test (its GL renderer only needs to import the
# dmabuf; the client renders on the device chosen by vkmark).
#
# Usage: scripts/gpu-vkmark-test.sh [LWS_BIN] [OUT_DIR]
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
OUT=${2:-/tmp/lws-vkmark-test}
RUNTIME=${LWS_GPU_RUNTIME_DIR:-${HOME:-/root}/Wayland}
WRAPPER=${LWS_WAYLAND_WRAPPER:-}
for bin in vkmark weston weston-screenshooter python3; do
  command -v "$bin" >/dev/null 2>&1 || {
    echo "gpu-vkmark-test: missing $bin" >&2; exit 2;
  }
done
if ! ls /dev/dri/renderD* >/dev/null 2>&1 && [ ! -e /dev/kgsl-3d0 ]; then
  echo "gpu-vkmark-test: no GPU node (SKIP)" >&2
  exit 77
fi
if [ -n "$WRAPPER" ] && [ ! -x "$WRAPPER" ] && [ ! -f "$WRAPPER" ]; then
  echo "gpu-vkmark-test: LWS_WAYLAND_WRAPPER=$WRAPPER not found" >&2
  exit 2
fi

rm -rf "$OUT"
mkdir -p "$OUT/shot"
mkdir -p "$RUNTIME"
chmod 700 "$RUNTIME" 2>/dev/null || true
WPID=""
LPID=""
VPID=""
cleanup() {
  for p in "$VPID" "$LPID" "$WPID"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null || true
  done
  wait 2>/dev/null || true
}
trap cleanup EXIT
export XDG_RUNTIME_DIR="$RUNTIME"

if [ ! -S "$RUNTIME/wayland-0" ]; then
  weston --backend=headless --renderer=gl --width=1080 --height=570 \
    --socket=wayland-0 --no-config --debug >"$OUT/weston.log" 2>&1 &
  WPID=$!
  for _ in $(seq 1 100); do [ -S "$RUNTIME/wayland-0" ] && break; sleep 0.1; done
  if [ ! -S "$RUNTIME/wayland-0" ]; then
    cat "$OUT/weston.log"
    echo "gpu-vkmark-test: parent weston GL did not start" >&2
    exit 1
  fi
fi
rm -f "$RUNTIME/lws-0" "$RUNTIME/lws-0.lock"
WAYLAND_DISPLAY=wayland-0 "$LWS" --backend=wayland --size 1080x570 \
  --socket lws-0 --control "$OUT/ctl" --exit-after 25 -v >"$OUT/lws.log" 2>&1 &
LPID=$!
for _ in $(seq 1 100); do [ -S "$RUNTIME/lws-0" ] && break; sleep 0.1; done
if [ ! -S "$RUNTIME/lws-0" ]; then
  cat "$OUT/lws.log"
  echo "gpu-vkmark-test: Lws nested backend did not start" >&2
  exit 1
fi
if ! grep -q 'GPU dmabuf pass-through ready' "$OUT/lws.log"; then
  cat "$OUT/lws.log"
  echo "gpu-vkmark-test: Lws did not enable GPU pass-through (parent lacks dmabuf?)" >&2
  exit 1
fi

if [ -n "$WRAPPER" ]; then
  (cd "$OUT" && env WAYLAND_DISPLAY=lws-0 timeout 22 "$WRAPPER" vkmark -b vertex \
      >"$OUT/vkmark.log" 2>&1) &
else
  (cd "$OUT" && env WAYLAND_DISPLAY=lws-0 timeout 22 vkmark -b vertex \
      >"$OUT/vkmark.log" 2>&1) &
fi
VPID=$!
sleep 3
(cd "$OUT/shot" && WAYLAND_DISPLAY=wayland-0 \
  timeout 8 weston-screenshooter >/dev/null 2>&1)
sleep 1
if kill -0 "$VPID" 2>/dev/null; then
  echo "PASS vkmark still running through dmabuf pass-through"
fi
wait "$VPID" || true
VPID=""
if grep -qE 'invalid object|ErrorOutOfDate|Failed with exception' "$OUT/vkmark.log"; then
  echo "gpu-vkmark-test: vkmark protocol/WSI error:" >&2
  grep -E 'invalid object|ErrorOutOfDate|Failed with exception|error' "$OUT/vkmark.log" >&2 || true
  exit 1
fi
if ! grep -qE 'Device Name:.*Adreno|Device Name:.*Turnip|Vendor ID: *0x5143' "$OUT/vkmark.log"; then
  echo "gpu-vkmark-test: vkmark did not pick a hardware device:" >&2
  grep -E 'Device Name|Vendor ID|Score|FPS|llvmpipe' "$OUT/vkmark.log" >&2 || true
  exit 1
fi
if grep -q 'llvmpipe' "$OUT/vkmark.log"; then
  echo "gpu-vkmark-test: vkmark fell back to llvmpipe" >&2
  exit 1
fi
grep -E 'Device Name|FPS|Score' "$OUT/vkmark.log" | tail -8

python3 - "$OUT" <<'PY'
import glob, sys
from PIL import Image
out = sys.argv[1]
files = sorted(glob.glob(f"{out}/shot/*.png"))
if not files:
    raise SystemExit("gpu-vkmark-test: no parent screenshot")
im = Image.open(files[0]).convert("RGB")
px = list(im.getdata())
nonblack = sum(1 for r, g, b in px if r + g + b > 24)
uniq = len(set(px))
if uniq < 300 or nonblack < len(px) * 0.05:
    raise SystemExit(f"gpu-vkmark-test: parent screenshot lacks GPU content: unique={uniq} nonblack={nonblack}/{len(px)}")
print(f"PASS parent screenshot: unique={uniq} nonblack={nonblack}/{len(px)}")
PY
echo "gpu vkmark test: PASS (Adreno/hardware vkmark through Lws; logs in $OUT)"
