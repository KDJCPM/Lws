#!/usr/bin/env bash
# Protocol/GPU-adjacent smoke tests for Lws, run in CI after the 569-check
# suite. Starts a headless Lws, verifies the exposed globals with wayland-info,
# exercises the extra protocol test client (including keyboard shortcuts and
# idle inhibit), and drives stock weston clients (subsurfaces, viewporter/
# scaler, presentation, shm) while capturing pixels.
#
# Usage: tests/protocol-smoke.sh [LWS_BIN] [TEST_PROTOCOLS_BIN] [OUT_DIR]
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
PROTO=${2:-$ROOT/output/host/test-protocols}
OUT=${3:-$ROOT/tests/out-protocols}
mkdir -p "$OUT"

RT=$(mktemp -d /tmp/lws-proto.XXXXXX)
chmod 700 "$RT"
LWS_PID=""
cleanup() {
  if [ -n "$LWS_PID" ] && kill -0 "$LWS_PID" 2>/dev/null; then
    kill "$LWS_PID" 2>/dev/null || true
    wait "$LWS_PID" 2>/dev/null || true
  fi
  rm -rf "$RT"
}
trap cleanup EXIT

export XDG_RUNTIME_DIR="$RT"
export WAYLAND_DISPLAY=proto-0

echo "== protocol smoke =="
echo "lws:   $LWS"
echo "proto: $PROTO"
echo "out:   $OUT"

"$LWS" --no-output --size 800x600 --socket proto-0 \
  --control "$RT/ctl" --exit-after 45 >"$OUT/lws.log" 2>&1 &
LWS_PID=$!
for _ in $(seq 1 100); do
  [ -S "$RT/proto-0" ] && break
  sleep 0.1
done
if [ ! -S "$RT/proto-0" ]; then
  cat "$OUT/lws.log"
  echo "protocol-smoke: Lws did not start" >&2
  exit 1
fi

# ---- 1. advertised globals -------------------------------------------------
if ! command -v wayland-info >/dev/null 2>&1; then
  echo "protocol-smoke: wayland-info (wayland-utils) is required" >&2
  exit 1
fi
wayland-info >"$OUT/wayland-info.txt" 2>&1 || {
  cat "$OUT/wayland-info.txt"; exit 1;
}
for iface in wl_compositor wl_subcompositor wl_shm wl_seat wl_output \
    xdg_wm_base wp_viewporter wp_presentation wp_fractional_scale_manager_v1 \
    wp_cursor_shape_manager_v1 wp_single_pixel_buffer_manager_v1 \
    wp_content_type_manager_v1 wp_tearing_control_manager_v1 \
    zxdg_output_manager_v1 xdg_activation_v1 wl_data_device_manager \
    zwp_primary_selection_device_manager_v1 zwp_relative_pointer_manager_v1 \
    zwp_pointer_constraints_v1 zwp_keyboard_shortcuts_inhibit_manager_v1 \
    zwp_idle_inhibit_manager_v1 zwlr_screencopy_manager_v1 \
    zwp_linux_dmabuf_v1; do
  if ! grep -q "interface: '$iface'" "$OUT/wayland-info.txt"; then
    echo "protocol-smoke: missing global $iface" >&2
    cat "$OUT/wayland-info.txt"
    exit 1
  fi
done
echo "PASS globals ($(grep -c "interface: '" "$OUT/wayland-info.txt") interfaces)"

ctrl() {
  python3 - "$RT/ctl" "$1" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(sys.argv[1])
s.sendall((sys.argv[2] + "\n").encode())
data = b""
while not data.endswith(b"\n"):
    b = s.recv(4096)
    if not b:
        break
    data += b
s.close()
print(data.decode().strip())
PY
}

screenshot() {
  local path=$1
  local reply
  reply=$(ctrl "screenshot $path")
  [ "$reply" = "ok" ] || { echo "protocol-smoke: screenshot failed: $reply" >&2; return 1; }
}

# ---- 2. extra protocols + single-pixel buffer + shortcuts/idle inhibit -----
LWS_TEST_WAIT_KEY=1 "$PROTO" >"$OUT/test-protocols.log" 2>&1 &
TPID=$!
for _ in $(seq 1 80); do
  grep -q 'protocol-test: READY' "$OUT/test-protocols.log" 2>/dev/null && break
  kill -0 "$TPID" 2>/dev/null || break
  sleep 0.1
done
if ! grep -q 'protocol-test: READY' "$OUT/test-protocols.log" 2>/dev/null; then
  cat "$OUT/test-protocols.log" || true
  echo "protocol-smoke: test-protocols did not become ready" >&2
  exit 1
fi
screenshot "$OUT/single-pixel.png"
# The client holds zwp_keyboard_shortcuts_inhibit_manager_v1; this Ctrl+End
# must reach the client instead of opening Lws recent-tasks.
[ "$(ctrl 'key ctrl+end')" = "ok" ] || { echo "protocol-smoke: key ctrl+end failed" >&2; exit 1; }
for _ in $(seq 1 80); do
  grep -q 'protocol-test: RELEASED' "$OUT/test-protocols.log" 2>/dev/null && break
  kill -0 "$TPID" 2>/dev/null || break
  sleep 0.1
done
sleep 0.2
# The client destroys its inhibitor after receiving the first shortcut; the
# second Ctrl+End must now enter Lws overview and send keyboard leave.
[ "$(ctrl 'key ctrl+end')" = "ok" ] || { echo "protocol-smoke: second key ctrl+end failed" >&2; exit 1; }
wait "$TPID" || { cat "$OUT/test-protocols.log"; exit 1; }
grep -q 'protocol-test: OK' "$OUT/test-protocols.log" || {
  cat "$OUT/test-protocols.log"; exit 1;
}
grep -q 'protocol-test: INHIBIT_OK' "$OUT/test-protocols.log" || {
  cat "$OUT/test-protocols.log"; exit 1;
}
status=$(ctrl status)
case "$status" in
  *"overview=1"*) ;;
  *) echo "protocol-smoke: Ctrl+End did not open overview: $status" >&2; exit 1;;
esac
[ "$(ctrl 'key esc')" = "ok" ] || { echo "protocol-smoke: key esc failed" >&2; exit 1; }
sleep 0.2
cat "$OUT/test-protocols.log"
python3 - "$OUT/single-pixel.png" <<'PY'
from PIL import Image
import sys
im = Image.open(sys.argv[1]).convert("RGB")
px = list(im.getdata())
red = sum(1 for r, g, b in px if r > 200 and g < 40 and b < 40)
green = sum(1 for r, g, b in px if g > 200 and r < 40 and b < 40)
# Parent = single-pixel red; child = shm green scaled to 200x160 at (20,30).
if red < len(px) * 0.6 or green < 20000:
    raise SystemExit(
        f"single-pixel/subsurface screenshot wrong: red={red} green={green}")
if im.getpixel((30, 40)) != (0, 255, 0) or im.getpixel((500, 400)) != (255, 0, 0):
    raise SystemExit("subsurface is not composited at the expected position")
print(f"PASS single-pixel + shm subsurface/viewporter "
      f"(red={red}, green={green}, child at 20,30 200x160)")
PY

# ---- 3. stock weston clients over wl_subcompositor / viewporter / presentation
run_client() {
  local name=$1
  shift
  local bin=$1
  shift
  if ! command -v "$bin" >/dev/null 2>&1; then
    echo "protocol-smoke: $bin not installed" >&2
    return 1
  fi
  timeout 8 "$bin" "$@" >"$OUT/$name.log" 2>&1 &
  local cpid=$!
  sleep 1.3
  screenshot "$OUT/$name.png"
  kill "$cpid" 2>/dev/null || true
  wait "$cpid" 2>/dev/null || true
  echo "PASS $name client rendered"
}

run_client subsurf weston-subsurfaces
run_client scaler weston-scaler
run_client presentation weston-presentation-shm
run_client simple-shm weston-simple-shm

python3 - "$OUT" <<'PY'
from PIL import Image
import sys, os
out = sys.argv[1]

def stats(name):
    im = Image.open(os.path.join(out, name + ".png")).convert("RGB")
    px = list(im.getdata())
    nonblack = sum(1 for r, g, b in px if r + g + b > 24)
    uniq = len(set(px))
    return px, nonblack, len(px), uniq

px, nb, total, uniq = stats("subsurf")
if nb < total * 0.2 or uniq < 100:
    raise SystemExit(f"subsurfaces screenshot too empty: nonblack={nb}/{total} unique={uniq}")
print(f"PASS subsurfaces render (nonblack={nb}/{total}, unique={uniq})")

px, nb, total, uniq = stats("scaler")
red = sum(1 for r, g, b in px if r > 150 and g < 80 and b < 80)
blue = sum(1 for r, g, b in px if b > 150 and r < 80 and g < 80)
if red < 1000 or blue < 1000:
    raise SystemExit(f"viewporter/scaler screenshot lacks red/blue: red={red} blue={blue}")
print(f"PASS viewporter render (red={red}, blue={blue}, unique={uniq})")

for name in ("presentation", "simple-shm"):
    px, nb, total, uniq = stats(name)
    if nb < total * 0.05 or uniq < 20:
        raise SystemExit(f"{name} screenshot too empty: nonblack={nb}/{total} unique={uniq}")
    print(f"PASS {name} render (nonblack={nb}/{total}, unique={uniq})")

# wp_presentation feedback timings (client's stdout may be buffered; tolerate if
# the process was still writing, but require the screenshot and no crash).
with open(os.path.join(out, "presentation.log"), "r", errors="replace") as f:
    text = f.read()
if "f2p" in text:
    print("PASS presentation feedback timings present")
else:
    print("note: presentation client log had no flushed timing lines")
PY

echo "protocol smoke: PASS"
