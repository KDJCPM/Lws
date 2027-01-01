#!/usr/bin/env bash
# P1-2 partial: nested GPU pass-through z-order fallback.
# Headless Lws A (software dmabuf parent) -> nested Lws B -> client with shm
# top-level (red), dmabuf child (green) and shm child above it (blue). B must
# detect that CPU content is above a linear GPU dmabuf and fall back to software
# composition, so A's screenshot shows blue above green. Without the fallback
# the parent GPU subsurface would paint green over the blue child.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
TEST=${2:-$ROOT/output/host/test-zorder}
OUT=${3:-$ROOT/tests/out-zorder}
mkdir -p "$OUT"
[ -x "$LWS" ] && [ -x "$TEST" ] || { echo "zorder-smoke: missing binaries" >&2; exit 2; }
RT=$(mktemp -d "${TMPDIR:-/tmp}/lws-zorder.XXXXXX")
APID=""; BPID=""; CPID=""
cleanup() {
  [ -n "${CPID:-}" ] && kill -TERM "$CPID" 2>/dev/null || true
  [ -n "${BPID:-}" ] && kill -TERM "$BPID" 2>/dev/null || true
  [ -n "${APID:-}" ] && kill -TERM "$APID" 2>/dev/null || true
  rm -rf "$RT"
}
trap cleanup EXIT
echo "== dmabuf z-order fallback smoke =="
XDG_RUNTIME_DIR="$RT" "$LWS" --no-output --size 800x600 --socket lws-a \
  --control "$RT/ctl-a" --exit-after 25 -v >"$OUT/lws-a.log" 2>&1 &
APID=$!
for _ in $(seq 1 100); do [ -S "$RT/lws-a" ] && break; sleep 0.1; done
[ -S "$RT/lws-a" ] || { cat "$OUT/lws-a.log"; exit 1; }
XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY=lws-a "$LWS" --backend=wayland \
  --size 800x600 --socket lws-b --control "$RT/ctl-b" --exit-after 20 -v \
  >"$OUT/lws-b.log" 2>&1 &
BPID=$!
for _ in $(seq 1 100); do [ -S "$RT/lws-b" ] && break; sleep 0.1; done
[ -S "$RT/lws-b" ] || { cat "$OUT/lws-b.log"; exit 1; }
grep -q 'GPU dmabuf pass-through ready' "$OUT/lws-b.log" || {
  cat "$OUT/lws-b.log"; echo "zorder-smoke: B has no GPU pass-through" >&2; exit 1; }
XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY=lws-b "$TEST" >"$OUT/client.log" 2>&1 &
CPID=$!
for _ in $(seq 1 100); do
  grep -q 'zorder-test: READY' "$OUT/client.log" 2>/dev/null && break
  kill -0 "$CPID" 2>/dev/null || break
  sleep 0.1
done
sleep 0.8
python3 - "$RT/ctl-a" "$OUT/zorder.png" <<'PY'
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
wait "$CPID" || { cat "$OUT/client.log"; exit 1; }
CPID=""
grep -q 'falling back to software composition for z-order' "$OUT/lws-b.log" || {
  cat "$OUT/lws-b.log"; echo "zorder-smoke: B did not take the z-order fallback" >&2; exit 1; }
python3 - "$OUT/zorder.png" <<'PY'
from PIL import Image
import sys
im = Image.open(sys.argv[1]).convert("RGB")
pts = {"red": ((50, 50), lambda r, g, b: r > 200 and g < 60 and b < 60),
       "green": ((250, 180), lambda r, g, b: g > 200 and r < 60 and b < 60),
       "blue-overlap": ((400, 280), lambda r, g, b: b > 200 and r < 60 and g < 60),
       "green-lower": ((560, 400), lambda r, g, b: g > 200 and r < 60 and b < 60)}
for name, (xy, pred) in pts.items():
    px = im.getpixel(xy)
    if not pred(*px):
        raise SystemExit(f"zorder screenshot wrong at {xy}: expected {name}, got {px}")
print(f"PASS z-order nested fallback ({im.size[0]}x{im.size[1]}, blue child above dmabuf)")
PY
kill -TERM "$BPID" 2>/dev/null || true; wait "$BPID" 2>/dev/null || true; BPID=""
kill -TERM "$APID" 2>/dev/null || true; wait "$APID" 2>/dev/null || true; APID=""
if grep -q 'error in client communication' "$OUT/lws-a.log" "$OUT/lws-b.log"; then
  cat "$OUT/lws-a.log" "$OUT/lws-b.log"; echo "zorder-smoke: protocol error" >&2; exit 1
fi
echo "z-order smoke: PASS"
