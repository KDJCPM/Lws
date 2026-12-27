#!/usr/bin/env bash
# Validate zwp_linux_dmabuf_v1 v4 + zwp_linux_dmabuf_feedback_v1 (default and
# per-surface feedback, format table, tranches, main device, valid modifiers).
#
# 1. Always: headless Lws exposes the software linear-RGB dmabuf fallback; the
#    test validates the complete event stream.
# 2. Optional: nested Lws inside a dmabuf-capable parent (weston GL); validates
#    the hardware pass-through feedback (skipped cleanly when unavailable).
#
# Usage: tests/dmabuf-feedback-smoke.sh [LWS_BIN] [TEST_BIN] [OUT_DIR] [SW_TEST_BIN]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
TEST=${2:-$ROOT/output/host/test-dmabuf-feedback}
OUT=${3:-$ROOT/tests/out-dmabuf-feedback}
SWTEST=${4:-$ROOT/output/host/test-dmabuf-sw}
mkdir -p "$OUT"
if [ ! -x "$LWS" ] || [ ! -x "$TEST" ] || [ ! -x "$SWTEST" ]; then
  echo "dmabuf-feedback-smoke: missing $LWS, $TEST or $SWTEST" >&2; exit 2
fi

RT=$(mktemp -d /tmp/lws-dmfb.XXXXXX)
chmod 700 "$RT"
WPID=""; LPID=""; BPID=""
cleanup() {
  for p in "$BPID" "$LPID" "$WPID"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null || true
  done
  wait 2>/dev/null || true
  rm -rf "$RT"
}
trap cleanup EXIT
export XDG_RUNTIME_DIR="$RT"
echo "== dmabuf v4 feedback smoke =="

check_output() {
  local log=$1
  grep -q 'dmabuf-feedback-test: OK' "$log" || return 1
  if [ -n "$(ls /dev/dri/renderD* 2>/dev/null)" ] && grep -qE 'main=0x0[ )]' "$log"; then
    echo "dmabuf-feedback-smoke: main device is zero despite a render node" >&2
    return 1
  fi
  return 0
}

# ---- 1. headless software dmabuf -------------------------------------------
"$LWS" --no-output --size 800x600 --socket lws-headless \
  --control "$RT/ctl-headless" --exit-after 15 >"$OUT/headless-lws.log" 2>&1 &
LPID=$!
for _ in $(seq 1 100); do [ -S "$RT/lws-headless" ] && break; sleep 0.1; done
if [ ! -S "$RT/lws-headless" ]; then
  cat "$OUT/headless-lws.log"
  echo "dmabuf-feedback-smoke: headless Lws did not start" >&2
  exit 1
fi
grep -q 'software import' "$OUT/headless-lws.log" || {
  cat "$OUT/headless-lws.log"
  echo "dmabuf-feedback-smoke: headless Lws did not expose software dmabuf" >&2
  exit 1
}
WAYLAND_DISPLAY=lws-headless timeout 10 "$TEST" >"$OUT/headless-feedback.log" 2>&1 || {
  cat "$OUT/headless-feedback.log"; exit 1;
}
cat "$OUT/headless-feedback.log"
check_output "$OUT/headless-feedback.log" || exit 1
# Exercise the actual software import: a LINEAR ARGB8888 dmabuf-like buffer
# with four colour quadrants, attached to an xdg_toplevel, must appear in Lws's
# CPU canvas and be released to the client.
WAYLAND_DISPLAY=lws-headless timeout 8 "$SWTEST" >"$OUT/sw.log" 2>&1 &
SWPID=$!
for _ in $(seq 1 60); do
  grep -q 'dmabuf-software-test: READY' "$OUT/sw.log" 2>/dev/null && break
  kill -0 "$SWPID" 2>/dev/null || break
  sleep 0.1
done
sleep 0.7
python3 - "$RT/ctl-headless" "$OUT/sw.png" <<'PY'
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
wait "$SWPID" || { cat "$OUT/sw.log"; exit 1; }
grep -q 'dmabuf-software-test: OK released=1' "$OUT/sw.log" || {
  cat "$OUT/sw.log"; echo "dmabuf-feedback-smoke: software buffer was not released" >&2; exit 1;
}
python3 - "$OUT/sw.png" <<'PY'
from PIL import Image
import sys
im = Image.open(sys.argv[1]).convert("RGB")
pts = {"red": ((200, 150), lambda r, g, b: r > 200 and g < 60 and b < 60),
       "green": ((600, 150), lambda r, g, b: g > 200 and r < 60 and b < 60),
       "blue": ((200, 450), lambda r, g, b: b > 200 and r < 60 and g < 60),
       "white": ((600, 450), lambda r, g, b: r > 200 and g > 200 and b > 200)}
for name, (xy, pred) in pts.items():
    px = im.getpixel(xy)
    if not pred(*px):
        raise SystemExit(f"software dmabuf screenshot wrong at {xy}: expected {name}, got {px}")
print(f"PASS headless software dmabuf import ({im.size[0]}x{im.size[1]}, quadrants correct)")
PY
# Lws as a parent container: nested Lws B runs inside headless A. B binds A's
# v4 feedback (4 linear formats), forwards the client's dmabuf to A, and A
# software-imports it into the CPU canvas. This exercises parent + feedback
# forwarding without any GPU.
WAYLAND_DISPLAY=lws-headless "$LWS" --backend=wayland --size 800x600 \
  --socket lws-b --control "$RT/ctl-b" --exit-after 18 -v \
  >"$OUT/nested-lws-b.log" 2>&1 &
BPID=$!
for _ in $(seq 1 100); do [ -S "$RT/lws-b" ] && break; sleep 0.1; done
if [ ! -S "$RT/lws-b" ]; then cat "$OUT/nested-lws-b.log"; echo "dmabuf-feedback-smoke: nested Lws B did not start" >&2; exit 1; fi
grep -q 'GPU dmabuf pass-through ready (v4 feedback' "$OUT/nested-lws-b.log" || {
  cat "$OUT/nested-lws-b.log"
  echo "dmabuf-feedback-smoke: nested Lws B did not accept A as dmabuf parent" >&2
  exit 1
}
WAYLAND_DISPLAY=lws-b timeout 8 "$SWTEST" >"$OUT/nested-sw.log" 2>&1 &
SWPID=$!
for _ in $(seq 1 60); do
  grep -q 'dmabuf-software-test: READY' "$OUT/nested-sw.log" 2>/dev/null && break
  kill -0 "$SWPID" 2>/dev/null || break
  sleep 0.1
done
sleep 0.8
python3 - "$RT/ctl-headless" "$OUT/nested-sw.png" <<'PY'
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
wait "$SWPID" || { cat "$OUT/nested-sw.log"; exit 1; }
python3 - "$OUT/nested-sw.png" <<'PY'
from PIL import Image
import sys
im = Image.open(sys.argv[1]).convert("RGB")
pts = {"red": ((200, 150), lambda r, g, b: r > 200 and g < 60 and b < 60),
       "green": ((600, 150), lambda r, g, b: g > 200 and r < 60 and b < 60),
       "blue": ((200, 450), lambda r, g, b: b > 200 and r < 60 and g < 60),
       "white": ((600, 450), lambda r, g, b: r > 200 and g > 200 and b > 200)}
for name, (xy, pred) in pts.items():
    px = im.getpixel(xy)
    if not pred(*px):
        raise SystemExit(f"nested software dmabuf screenshot wrong at {xy}: expected {name}, got {px}")
print(f"PASS nested Lws parent + software dmabuf import ({im.size[0]}x{im.size[1]}, quadrants correct)")
PY
kill "$BPID" 2>/dev/null || true
wait "$BPID" 2>/dev/null || true
BPID=""
if grep -iE 'error in client communication|invalid object|double free' "$OUT/nested-lws-b.log" "$OUT/headless-lws.log"; then
  echo "dmabuf-feedback-smoke: nested chain reported an error" >&2; exit 1
fi
kill "$LPID" 2>/dev/null || true
wait "$LPID" 2>/dev/null || true
LPID=""
echo "PASS headless software dmabuf feedback"

# ---- 2. nested hardware feedback (optional) --------------------------------
if command -v weston >/dev/null 2>&1; then
  weston --backend=headless --renderer=gl --width=640 --height=360 \
    --socket=wayland-0 --no-config --debug >"$OUT/weston.log" 2>&1 &
  WPID=$!
  for _ in $(seq 1 100); do [ -S "$RT/wayland-0" ] && break; sleep 0.1; done
  if [ -S "$RT/wayland-0" ]; then
    WAYLAND_DISPLAY=wayland-0 "$LWS" --backend=wayland --size 640x360 \
      --socket lws-dm --control "$RT/ctl" --exit-after 20 -v \
      >"$OUT/lws.log" 2>&1 &
    LPID=$!
    for _ in $(seq 1 100); do [ -S "$RT/lws-dm" ] && break; sleep 0.1; done
    if [ -S "$RT/lws-dm" ] && grep -q 'GPU dmabuf pass-through ready' "$OUT/lws.log"; then
      WAYLAND_DISPLAY=lws-dm timeout 10 "$TEST" >"$OUT/feedback.log" 2>&1 || {
        cat "$OUT/feedback.log"; exit 1;
      }
      cat "$OUT/feedback.log"
      check_output "$OUT/feedback.log" || exit 1
      echo "PASS nested hardware dmabuf feedback"
    else
      echo "SKIP nested hardware feedback (parent weston has no dmabuf path)"
    fi
    kill "$LPID" 2>/dev/null || true
    wait "$LPID" 2>/dev/null || true
    LPID=""
  else
    echo "SKIP nested hardware feedback (weston GL did not start)"
  fi
  kill "$WPID" 2>/dev/null || true
  wait "$WPID" 2>/dev/null || true
  WPID=""
fi
echo "dmabuf feedback smoke: PASS"
