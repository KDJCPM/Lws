#!/usr/bin/env bash
# Linear YUV software-import + feedback consistency smoke test.
# Runs headless Lws, checks feedback advertises 12 linear formats (4 RGB + 8
# YUV) and that every advertised format can be created with the right plane
# count, then attaches NV12 and YUYV fullscreen buffers and verifies the
# BT.601 colour quadrants in Lws screenshots. A tiled-modifier create_immed
# must raise a protocol error without killing Lws.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
TEST=${2:-$ROOT/output/host/test-dmabuf-yuv}
OUT=${3:-$ROOT/tests/out-dmabuf-yuv}
mkdir -p "$OUT"
[ -x "$LWS" ] && [ -x "$TEST" ] || { echo "dmabuf-yuv-smoke: missing binaries" >&2; exit 2; }
RT=$(mktemp -d "${TMPDIR:-/tmp}/lws-yuv.XXXXXX")
cleanup() { [ -n "${LPID:-}" ] && kill -TERM "$LPID" 2>/dev/null || true; rm -rf "$RT"; }
trap cleanup EXIT
LPID=""
echo "== dmabuf YUV software import smoke =="
XDG_RUNTIME_DIR="$RT" "$LWS" --no-output --size 800x600 --socket wayland-0 \
  --control "$RT/ctl" --exit-after 25 -v >"$OUT/lws.log" 2>&1 &
LPID=$!
for _ in $(seq 1 100); do [ -S "$RT/wayland-0" ] && break; sleep 0.1; done
[ -S "$RT/wayland-0" ] || { cat "$OUT/lws.log"; exit 1; }
grep -q 'software import: linear RGB + YUV' "$OUT/lws.log" || {
  cat "$OUT/lws.log"; echo "dmabuf-yuv-smoke: YUV software feedback not logged" >&2; exit 1; }

run_shot() {
  local mode=$1 shot=$2
  XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY=wayland-0 "$TEST" --format "$mode" \
    >"$OUT/$mode.log" 2>&1 &
  local pid=$!
  for _ in $(seq 1 100); do
    grep -q 'dmabuf-yuv-test: READY' "$OUT/$mode.log" 2>/dev/null && break
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.1
  done
  sleep 0.6
  python3 - "$RT/ctl" "$shot" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(sys.argv[1])
s.sendall(f"screenshot {sys.argv[2]}\n".encode()); d = b""
while not d.endswith(b"\n"):
    b = s.recv(4096)
    if not b: break
    d += b
s.close()
if d.decode().strip() != "ok":
    raise SystemExit(f"screenshot failed: {d!r}")
PY
  wait "$pid"
  grep -q 'dmabuf-yuv-test: OK' "$OUT/$mode.log" || { cat "$OUT/$mode.log"; exit 1; }
  grep -q 'feedback=12' "$OUT/$mode.log" || { cat "$OUT/$mode.log"; exit 1; }
  python3 - "$shot" "$mode" <<'PY'
from PIL import Image
import sys
im = Image.open(sys.argv[1]).convert("RGB")
pts = {"red": ((200, 150), lambda r, g, b: r > 200 and g < 60 and b < 60),
       "green": ((600, 150), lambda r, g, b: g > 200 and r < 60 and b < 80),
       "blue": ((200, 450), lambda r, g, b: b > 200 and r < 60 and g < 60),
       "white": ((600, 450), lambda r, g, b: r > 200 and g > 200 and b > 200)}
for name, (xy, pred) in pts.items():
    px = im.getpixel(xy)
    if not pred(*px):
        raise SystemExit(f"{sys.argv[2]} screenshot wrong at {xy}: expected {name}, got {px}")
print(f"PASS {sys.argv[2]} software import ({im.size[0]}x{im.size[1]}, BT.601 quadrants correct)")
PY
  cat "$OUT/$mode.log"
}

run_shot nv12 "$OUT/nv12.png"
run_shot yuyv "$OUT/yuyv.png"

# Unsupported tiled modifier: create_immed must fail with a protocol error and
# Lws must survive for the rest of the run.
XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY=wayland-0 "$TEST" --unsupported \
  >"$OUT/unsupported.log" 2>&1 || true
cat "$OUT/unsupported.log"
grep -q 'unsupported-format protocol error OK' "$OUT/unsupported.log" || {
  echo "dmabuf-yuv-smoke: unsupported format path failed" >&2; exit 1; }
kill -0 "$LPID" 2>/dev/null || { echo "dmabuf-yuv-smoke: Lws died after protocol error" >&2; exit 1; }
kill -TERM "$LPID" 2>/dev/null || true
wait "$LPID" 2>/dev/null || true
LPID=""
echo "dmabuf YUV smoke: PASS (NV12 + YUYV quadrants, 12-format feedback consistency, unsupported-modifier error)"
