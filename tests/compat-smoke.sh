#!/usr/bin/env bash
# Desktop compatibility smoke test for Lws: real clipboard and primary-selection
# round trips (wl-clipboard), a terminal (foot), screenshots (grim), pointer
# constraints/relative pointer (weston-constraints) and drag-and-drop
# (weston-dnd). Runs headless; no root, GPU or parent compositor needed.
#
# Usage: tests/compat-smoke.sh [LWS_BIN] [OUT_DIR]
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
OUT=${2:-$ROOT/tests/out-compat}
mkdir -p "$OUT"

for tool in wayland-info wl-copy wl-paste foot grim weston-constraints \
    weston-dnd weston-simple-shm; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "compat-smoke: $tool is required" >&2
    exit 1
  fi
done

RT=$(mktemp -d /tmp/lws-compat.XXXXXX)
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
export WAYLAND_DISPLAY=compat-0

echo "== desktop compatibility smoke =="
echo "lws: $LWS"
echo "out: $OUT"

"$LWS" --no-output --size 800x600 --socket compat-0 \
  --control "$RT/ctl" --exit-after 70 >"$OUT/lws.log" 2>&1 &
LWS_PID=$!
for _ in $(seq 1 100); do
  [ -S "$RT/compat-0" ] && break
  sleep 0.1
done
if [ ! -S "$RT/compat-0" ]; then
  cat "$OUT/lws.log"
  echo "compat-smoke: Lws did not start" >&2
  exit 1
fi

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
expect_ok() {
  local reply
  reply=$(ctrl "$1")
  [ "$reply" = "ok" ] || {
    echo "compat-smoke: '$1' failed: $reply" >&2
    exit 1
  }
}

# ---- 1. wl_data_device_manager clipboard + primary selection ----------------
wl-copy 'lws-clipboard-文字' >"$OUT/wl-copy.log" 2>&1
[ "$(wl-paste -n)" = 'lws-clipboard-文字' ] || {
  echo "compat-smoke: clipboard round trip failed" >&2; exit 1; }
wl-copy --primary 'lws-primary-文字' >"$OUT/wl-copy-primary.log" 2>&1
[ "$(wl-paste --primary -n)" = 'lws-primary-文字' ] || {
  echo "compat-smoke: primary-selection round trip failed" >&2; exit 1; }
echo "PASS wl_data_device_manager clipboard and primary selection round trip"

# ---- 2. foot against wl_data_device_manager (no clipboard warning) ----------
foot sh -c 'echo -n foot-clipboard | wl-copy; sleep 0.4; wl-paste -n > "$XDG_RUNTIME_DIR/foot-paste.txt"; sleep 0.3' \
  >"$OUT/foot.log" 2>&1
[ "$(cat "$RT/foot-paste.txt" 2>/dev/null)" = 'foot-clipboard' ] || {
  cat "$OUT/foot.log" || true
  echo "compat-smoke: foot could not paste through Lws clipboard" >&2; exit 1; }
if grep -qi 'no clipboard available' "$OUT/foot.log"; then
  cat "$OUT/foot.log"; echo "compat-smoke: foot still reports no clipboard" >&2; exit 1; fi
echo "PASS foot connects, copies and pastes through the Lws clipboard"

# ---- 3. grim / wlr-screencopy -------------------------------------------------
timeout 12 weston-simple-shm >"$OUT/simple-shm.log" 2>&1 &
SIMPLE_PID=$!
sleep 1.2
grim "$OUT/grim.png" >"$OUT/grim.log" 2>&1
kill "$SIMPLE_PID" 2>/dev/null || true
wait "$SIMPLE_PID" 2>/dev/null || true
python3 - "$OUT/grim.png" <<'PY'
from PIL import Image
import sys
im = Image.open(sys.argv[1]).convert("RGB")
px = list(im.getdata())
uniq = len(set(px))
nonblack = sum(1 for r, g, b in px if r + g + b > 24)
if im.size != (800, 600) or uniq < 100 or nonblack < len(px) * 0.2:
    raise SystemExit(f"grim screenshot wrong: size={im.size} unique={uniq} nonblack={nonblack}")
print(f"PASS grim/wlr-screencopy ({im.size[0]}x{im.size[1]}, unique={uniq})")
PY

# ---- 4. pointer constraints + relative pointer (weston-constraints) ---------
WAYLAND_DEBUG=1 timeout 14 weston-constraints >"$OUT/constraints.log" 2>&1 &
CONS_PID=$!
sleep 1.2
expect_ok 'move 100 100'; sleep 0.15
expect_ok 'click 100 100'; sleep 0.25
expect_ok 'move 180 140'; sleep 0.15
expect_ok 'click 180 140'; sleep 0.25
expect_ok 'move 300 200'; sleep 0.3
kill "$CONS_PID" 2>/dev/null || true
wait "$CONS_PID" 2>/dev/null || true
grep -qE 'zwp_confined_pointer_v1[@#][0-9]*\.confined\(\)' "$OUT/constraints.log" || {
  echo "compat-smoke: no wl_pointer confined event" >&2; exit 1; }
grep -qE 'zwp_locked_pointer_v1[@#][0-9]*\.locked\(\)' "$OUT/constraints.log" || {
  echo "compat-smoke: no wl_pointer locked event" >&2; exit 1; }
grep -qE 'zwp_relative_pointer_v1[@#][0-9]*\.relative_motion' "$OUT/constraints.log" || {
  echo "compat-smoke: no relative_motion event" >&2; exit 1; }
echo "PASS pointer constraints (confine/lock) and relative pointer motion"

# ---- 5. drag-and-drop (weston-dnd) ------------------------------------------
expect_ok 'screenshot '"$OUT/dnd-before.png" >/dev/null 2>&1 || true
WAYLAND_DEBUG=1 timeout 16 weston-dnd >"$OUT/dnd.log" 2>&1 &
DND_PID=$!
sleep 1.3
expect_ok 'screenshot '"$OUT/dnd-before.png"
expect_ok 'move 134 236'; sleep 0.15
expect_ok 'pointerdown 134 236'; sleep 0.25
for xy in '200 260' '300 300' '400 340' '460 380'; do
  expect_ok "move $xy"; sleep 0.15
done
expect_ok 'pointerup 460 380'; sleep 0.7
expect_ok 'screenshot '"$OUT/dnd-after.png"
kill "$DND_PID" 2>/dev/null || true
wait "$DND_PID" 2>/dev/null || true
for event in 'wl_data_device[@#][0-9]*\.start_drag' \
    'wl_data_device[@#][0-9]*\.drop\(\)' \
    'wl_data_source[@#][0-9]*\.dnd_drop_performed\(\)' \
    'wl_data_source[@#][0-9]*\.dnd_finished\(\)' \
    'wl_data_source[@#][0-9]*\.send\(' \
    'wl_data_offer[@#][0-9]*\.finish\(\)'; do
  grep -qE "$event" "$OUT/dnd.log" || {
    echo "compat-smoke: missing DnD event $event" >&2; exit 1; }
done
python3 - "$OUT/dnd-before.png" "$OUT/dnd-after.png" <<'PY'
from PIL import Image
import sys

def nonblack(path, box):
    im = Image.open(path).convert("RGB")
    crop = im.crop(box)
    return sum(1 for r, g, b in crop.getdata() if r + g + b > 24)

# weston-dnd starts with an empty drop area right of the item grid; after the
# drag the dropped flower must be painted there.
box = (400, 300, 520, 430)
before, after = nonblack(sys.argv[1], box), nonblack(sys.argv[2], box)
if before > 50:
    raise SystemExit(f"weston-dnd drop area was not empty before drag: {before}")
if after < 500:
    raise SystemExit(f"weston-dnd drop did not paint the item: before={before} after={after}")
print(f"PASS drag-and-drop (drop area pixels {before} -> {after})")
PY

# ---- 6. no client/protocol errors during the whole run ----------------------
if grep -qiE 'error in client communication|invalid object' "$OUT/lws.log"; then
  cat "$OUT/lws.log"
  echo "compat-smoke: Lws reported a client protocol error" >&2
  exit 1
fi
echo "PASS no client protocol errors"
echo "compat smoke: PASS"
