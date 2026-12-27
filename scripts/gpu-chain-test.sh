#!/usr/bin/env bash
# Real-GPU nested-chain test: weston (GPU-capable parent) -> Lws A -> Lws B ->
# GPU client (vkmark), proving Lws can itself act as the parent container for
# another nested compositor while forwarding dmabufs and v4 feedback down the
# chain. Also checks that Lws A's recent-tasks overview hides the GPU surface
# and that Enter restores it while the GPU client keeps running.
#
# Environment: same as scripts/gpu-vkmark-test.sh.
#   LWS_GPU_RUNTIME_DIR   runtime dir for wayland-0/lws-a/lws-b
#   LWS_WAYLAND_WRAPPER   optional launcher (e.g. the supplied `wayland` script)
#   LWS_CHAIN_CLIENT      GPU client command (default: vkmark -b vertex)
#   LD_PRELOAD / LD_LIBRARY_PATH / VK_ICD_FILENAMES etc. inherited
#
# Usage: scripts/gpu-chain-test.sh [LWS_BIN] [OUT_DIR]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
OUT=${2:-/tmp/lws-chain-test}
RUNTIME=${LWS_GPU_RUNTIME_DIR:-${HOME:-/root}/Wayland}
WRAPPER=${LWS_WAYLAND_WRAPPER:-}
CLIENT=${LWS_CHAIN_CLIENT:-vkmark -b vertex}
for bin in weston weston-screenshooter python3; do
  command -v "$bin" >/dev/null 2>&1 || {
    echo "gpu-chain-test: missing $bin" >&2; exit 2;
  }
done
if ! ls /dev/dri/renderD* >/dev/null 2>&1 && [ ! -e /dev/kgsl-3d0 ]; then
  echo "gpu-chain-test: no GPU node (SKIP)" >&2
  exit 77
fi
rm -rf "$OUT"
mkdir -p "$OUT/shot-visible" "$OUT/shot-overview" "$OUT/shot-restored"
mkdir -p "$RUNTIME"
chmod 700 "$RUNTIME" 2>/dev/null || true
export XDG_RUNTIME_DIR="$RUNTIME"
WPID=""; APID=""; BPID=""; VPID=""
cleanup() {
  for p in "$VPID" "$BPID" "$APID" "$WPID"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null || true
  done
  wait 2>/dev/null || true
}
trap cleanup EXIT

if [ ! -S "$RUNTIME/wayland-0" ]; then
  weston --backend=headless --renderer=gl --width=1080 --height=570 \
    --socket=wayland-0 --no-config --debug >"$OUT/weston.log" 2>&1 &
  WPID=$!
  for _ in $(seq 1 100); do [ -S "$RUNTIME/wayland-0" ] && break; sleep 0.1; done
  if [ ! -S "$RUNTIME/wayland-0" ]; then
    cat "$OUT/weston.log"
    echo "gpu-chain-test: parent weston GL did not start" >&2
    exit 1
  fi
fi
rm -f "$RUNTIME/lws-a" "$RUNTIME/lws-a.lock" "$RUNTIME/lws-b" "$RUNTIME/lws-b.lock"
WAYLAND_DISPLAY=wayland-0 "$LWS" --backend=wayland --size 1080x570 \
  --socket lws-a --control "$OUT/ctl-a" --exit-after 35 -v >"$OUT/lws-a.log" 2>&1 &
APID=$!
for _ in $(seq 1 100); do [ -S "$RUNTIME/lws-a" ] && break; sleep 0.1; done
if [ ! -S "$RUNTIME/lws-a" ]; then cat "$OUT/lws-a.log"; echo "gpu-chain-test: Lws A did not start" >&2; exit 1; fi
grep -q 'GPU dmabuf pass-through ready' "$OUT/lws-a.log" || {
  cat "$OUT/lws-a.log"; echo "gpu-chain-test: Lws A has no GPU pass-through" >&2; exit 1; }

WAYLAND_DISPLAY=lws-a "$LWS" --backend=wayland --size 1080x570 \
  --socket lws-b --control "$OUT/ctl-b" --exit-after 30 -v >"$OUT/lws-b.log" 2>&1 &
BPID=$!
for _ in $(seq 1 100); do [ -S "$RUNTIME/lws-b" ] && break; sleep 0.1; done
if [ ! -S "$RUNTIME/lws-b" ]; then cat "$OUT/lws-b.log"; echo "gpu-chain-test: Lws B did not start" >&2; exit 1; fi
grep -q 'GPU dmabuf pass-through ready (v4 feedback' "$OUT/lws-b.log" || {
  cat "$OUT/lws-b.log"; echo "gpu-chain-test: Lws B did not receive v4 feedback from Lws A" >&2; exit 1; }
grep -q 'parent dmabuf feedback' "$OUT/lws-b.log" || {
  cat "$OUT/lws-b.log"; echo "gpu-chain-test: Lws B did not receive parent feedback events" >&2; exit 1; }

if [ -n "$WRAPPER" ]; then
  (cd "$OUT" && env WAYLAND_DISPLAY=lws-b timeout 24 "$WRAPPER" $CLIENT >"$OUT/client.log" 2>&1) &
else
  (cd "$OUT" && env WAYLAND_DISPLAY=lws-b timeout 24 $CLIENT >"$OUT/client.log" 2>&1) &
fi
VPID=$!
sleep 4
(cd "$OUT/shot-visible" && WAYLAND_DISPLAY=wayland-0 timeout 8 weston-screenshooter >/dev/null 2>&1)

ctl_a() {
  python3 - "$OUT/ctl-a" "$1" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(sys.argv[1])
s.sendall((sys.argv[2] + "\n").encode()); data = b""
while not data.endswith(b"\n"):
    b = s.recv(4096)
    if not b: break
    data += b
s.close(); print(data.decode().strip())
PY
}
[ "$(ctl_a 'key ctrl+end')" = "ok" ] || { echo "gpu-chain-test: ctrl+end failed" >&2; exit 1; }
sleep 0.9
case "$(ctl_a status)" in *overview=1*) ;; *) echo "gpu-chain-test: A overview did not open" >&2; exit 1;; esac
(cd "$OUT/shot-overview" && WAYLAND_DISPLAY=wayland-0 timeout 8 weston-screenshooter >/dev/null 2>&1)
[ "$(ctl_a 'key enter')" = "ok" ] || { echo "gpu-chain-test: enter failed" >&2; exit 1; }
sleep 0.9
case "$(ctl_a status)" in *overview=0*) ;; *) echo "gpu-chain-test: A overview did not close" >&2; exit 1;; esac
(cd "$OUT/shot-restored" && WAYLAND_DISPLAY=wayland-0 timeout 8 weston-screenshooter >/dev/null 2>&1)
if kill -0 "$VPID" 2>/dev/null; then
  echo "PASS GPU client still running after overview hide/restore"
else
  echo "gpu-chain-test: GPU client exited during overview" >&2
  cat "$OUT/client.log" || true
  exit 1
fi
wait "$VPID" || true
VPID=""
if grep -qE 'invalid object|ErrorOutOfDate|Failed with exception' "$OUT/client.log"; then
  echo "gpu-chain-test: client protocol/WSI error:" >&2
  grep -E 'invalid object|ErrorOutOfDate|Failed with exception|error' "$OUT/client.log" >&2 || true
  exit 1
fi
if ! grep -qE 'Device Name:.*Adreno|Device Name:.*Turnip|Vendor ID: *0x5143' "$OUT/client.log"; then
  echo "gpu-chain-test: client did not pick a hardware device" >&2
  grep -E 'Device Name|Vendor ID|Score|FPS|llvmpipe' "$OUT/client.log" >&2 || true
  exit 1
fi
grep -E 'Device Name|FPS|Score' "$OUT/client.log" | tail -6

python3 - "$OUT" <<'PY'
import glob, sys
from PIL import Image
out = sys.argv[1]
def stats(kind):
    files = sorted(glob.glob(f"{out}/shot-{kind}/*.png"))
    if not files:
        raise SystemExit(f"gpu-chain-test: no {kind} screenshot")
    im = Image.open(files[0]).convert("RGB")
    px = list(im.getdata())
    nonblack = sum(1 for r, g, b in px if r + g + b > 24)
    uniq = len(set(px))
    return im.size, px, nonblack, uniq
vs, vpx, vnb, vu = stats("visible")
os_, opx, onb, ou = stats("overview")
rs, rpx, rnb, ru = stats("restored")
if vu < 300 or vnb < len(vpx) * 0.05:
    raise SystemExit(f"gpu-chain-test: visible frame lacks GPU content: unique={vu} nonblack={vnb}/{len(vpx)}")
if ou < 200 or onb < len(opx) * 0.5:
    raise SystemExit(f"gpu-chain-test: overview screenshot wrong: unique={ou} nonblack={onb}/{len(opx)}")
if ru < 300 or rnb < len(rpx) * 0.05:
    raise SystemExit(f"gpu-chain-test: restored frame lacks GPU content: unique={ru} nonblack={rnb}/{len(rpx)}")
print(f"PASS chain screenshots: visible unique={vu} nonblack={vnb}/{len(vpx)}; "
      f"overview unique={ou}; restored unique={ru} nonblack={rnb}/{len(rpx)}")
PY
if grep -iE 'error in client communication|invalid object|double free' "$OUT/lws-a.log" "$OUT/lws-b.log"; then
  echo "gpu-chain-test: Lws reported an error" >&2
  exit 1
fi
echo "gpu chain test: PASS (weston -> Lws A -> Lws B -> GPU client)"
