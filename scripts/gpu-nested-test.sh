#!/usr/bin/env bash
# Reproducible GPU/dmabuf pass-through test for the nested Wayland backend.
#
# Starts a parent weston with the GL renderer (so it exposes
# zwp_linux_dmabuf_v1 + wl_subcompositor + wp_viewporter), runs Lws nested
# inside it, then runs weston-simple-dmabuf-egl as an Lws client. The parent
# compositor is screenshotted while the GPU client is visible and again in the
# Lws overview; the client must use dmabuf (no "All buffers busy") and the
# parent screenshot must show the client's rendered content.
#
# Requirements: weston (with GL renderer), weston-simple-dmabuf-egl,
# weston-screenshooter, python3-pil, an accessible DRM render node (e.g.
# /dev/dri/renderD128), and a built Lws (host or Linux ARM64 package).
#
# Usage: scripts/gpu-nested-test.sh [LWS_BIN] [OUT_DIR]
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
OUT=${2:-/tmp/lws-gpu-test}
for bin in weston weston-simple-dmabuf-egl weston-screenshooter python3; do
  command -v "$bin" >/dev/null 2>&1 || {
    echo "gpu-nested-test: missing $bin" >&2; exit 2;
  }
done
if ! ls /dev/dri/renderD* >/dev/null 2>&1; then
  echo "gpu-nested-test: no /dev/dri/renderD* node (SKIP)" >&2
  exit 77
fi
rm -rf "$OUT"
mkdir -p "$OUT/shot-visible" "$OUT/shot-overview"
RT=$(mktemp -d /tmp/lws-gpu.XXXXXX)
chmod 700 "$RT"
WPID=""
LPID=""
CPID=""
cleanup() {
  for p in "$CPID" "$LPID" "$WPID"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null || true
  done
  wait 2>/dev/null || true
  rm -rf "$RT"
}
trap cleanup EXIT

export XDG_RUNTIME_DIR="$RT"
weston --backend=headless --renderer=gl --width=800 --height=600 \
  --socket=weston-gpu --no-config --debug >"$OUT/weston.log" 2>&1 &
WPID=$!
for _ in $(seq 1 100); do [ -S "$RT/weston-gpu" ] && break; sleep 0.1; done
if [ ! -S "$RT/weston-gpu" ]; then
  cat "$OUT/weston.log"
  echo "gpu-nested-test: parent weston GL did not start" >&2
  exit 1
fi

WAYLAND_DISPLAY=weston-gpu "$LWS" --backend=wayland --size 800x600 \
  --socket lws-0 --control "$RT/ctl" --exit-after 20 -v >"$OUT/lws.log" 2>&1 &
LPID=$!
for _ in $(seq 1 100); do [ -S "$RT/lws-0" ] && break; sleep 0.1; done
if [ ! -S "$RT/lws-0" ]; then
  cat "$OUT/lws.log"
  echo "gpu-nested-test: Lws nested backend did not start" >&2
  exit 1
fi
if ! grep -q 'GPU dmabuf pass-through ready' "$OUT/lws.log"; then
  cat "$OUT/lws.log"
  echo "gpu-nested-test: Lws did not enable GPU pass-through" >&2
  exit 1
fi

WAYLAND_DISPLAY=lws-0 timeout 12 weston-simple-dmabuf-egl \
  >"$OUT/client.log" 2>&1 &
CPID=$!
sleep 2.5
(cd "$OUT/shot-visible" && WAYLAND_DISPLAY=weston-gpu \
  timeout 8 weston-screenshooter >/dev/null 2>&1)
if kill -0 "$CPID" 2>/dev/null; then
  echo "PASS GPU client still alive while displaying via dmabuf"
else
  echo "gpu-nested-test: GPU client exited early" >&2
  cat "$OUT/client.log"
  exit 1
fi
if grep -q 'All buffers busy' "$OUT/client.log"; then
  echo "gpu-nested-test: buffer release/frame pacing failed" >&2
  exit 1
fi

# Enter the Lws overview: the GPU subsurface must be hidden and the CPU overview
# shown through the parent.
python3 - "$RT/ctl" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(sys.argv[1])
s.sendall(b"key ctrl+end\n")
print("overview:", s.recv(256).decode().strip())
s.close()
PY
sleep 1.2
(cd "$OUT/shot-overview" && WAYLAND_DISPLAY=weston-gpu \
  timeout 8 weston-screenshooter >/dev/null 2>&1)

python3 - "$OUT" <<'PY'
import glob, sys
from PIL import Image
out = sys.argv[1]

def load(sub):
    files = sorted(glob.glob(f"{out}/{sub}/*.png"))
    if not files:
        raise SystemExit(f"no screenshot in {sub}")
    return Image.open(files[0]).convert("RGB")

vis = load("shot-visible")
ov = load("shot-overview")
vp = list(vis.getdata())
op = list(ov.getdata())
vis_uniq = len(set(vp))
ov_uniq = len(set(op))
vis_nonblack = sum(1 for r, g, b in vp if r + g + b > 24)
# The dmabuf-egl client renders a large multicolour gradient; the parent's
# desktop background + panel alone is much simpler.
if vis_uniq < 1000 or vis_nonblack < len(vp) * 0.1:
    raise SystemExit(
        f"visible screenshot does not show GPU content: unique={vis_uniq} "
        f"nonblack={vis_nonblack}/{len(vp)}")
if ov_uniq < 100 or ov_uniq == vis_uniq:
    raise SystemExit(
        f"overview screenshot unexpected: unique={ov_uniq} (visible={vis_uniq})")
print(f"PASS parent screenshots: visible unique={vis_uniq} "
      f"nonblack={vis_nonblack}/{len(vp)}; overview unique={ov_uniq}")
PY

echo "gpu nested test: PASS (parent screenshots in $OUT)"
