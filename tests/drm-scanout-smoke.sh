#!/bin/sh
# DRM direct-scanout + CPU-fallback smoke test.
#
# Runs Lws on a real DRM/KMS node. A fullscreen dmabuf allocated from the
# virtio-gpu render node must be imported into KMS and scanned out directly
# (`direct scanout:`); a memfd "dmabuf" that KMS cannot import must fall back
# to software import + CPU composition (`direct scanout unavailable`).
# Intended for the QEMU virtio-gpu VM; on a host without a free card0 it SKIPs.
#
# Usage: tests/drm-scanout-smoke.sh [LWS_BIN] [DIRECT_TEST] [DRM_DEVICE] [MODE] [OUT_DIR]
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
TEST=${2:-$ROOT/output/host/test-dmabuf-direct}
DRM_DEVICE=${3:-/dev/dri/card0}
MODE=${4:-1024x768}
OUT=${5:-/tmp/lws-drm-scanout}
RT="$OUT/rt"
LOG="$OUT/lws.log"
W=${MODE%x*}
H=${MODE#*x}
APID=""

cleanup() { [ -n "${APID:-}" ] && kill -TERM "$APID" 2>/dev/null; return 0; }
trap cleanup EXIT INT TERM

fail() {
  echo "drm scanout smoke: FAIL: $*" >&2
  [ -f "$LOG" ] && { echo "--- lws log ---"; cat "$LOG"; echo "--- end ---"; }
  exit 1
}

[ -x "$LWS" ] || { echo "drm-scanout-smoke: missing $LWS" >&2; exit 2; }
[ -x "$TEST" ] || { echo "drm-scanout-smoke: missing $TEST" >&2; exit 2; }
if [ ! -e "$DRM_DEVICE" ]; then
  echo "drm scanout smoke: SKIP (no $DRM_DEVICE)"
  exit 77
fi
if [ ! -e /dev/dri/renderD128 ]; then
  echo "drm scanout smoke: SKIP (no virtio-gpu render node for a real dmabuf)"
  exit 77
fi
rm -rf "$OUT"
mkdir -p "$OUT" "$RT" && chmod 700 "$RT" || exit 2

echo "== drm scanout smoke =="
XDG_RUNTIME_DIR="$RT" "$LWS" --drm-device "$DRM_DEVICE" --drm-mode "$MODE" \
  --socket wayland-0 --control "$OUT/ctl" --screenshot "$OUT/shot.png" \
  --record "$OUT/rec" --record-fps 1 --exit-after 30 -v >"$LOG" 2>&1 &
APID=$!
i=0
while [ $i -lt 100 ]; do
  [ -S "$RT/wayland-0" ] && break
  kill -0 "$APID" 2>/dev/null || fail "Lws exited before creating its socket"
  sleep 0.1
  i=$((i + 1))
done
[ -S "$RT/wayland-0" ] || fail "Lws did not create its Wayland socket"
grep -q 'initial modeset on' "$LOG" || fail "DRM initial modeset missing"

echo "-- direct scanout (virtio-gpu dmabuf)"
XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY=wayland-0 \
  "$TEST" --virtio-gpu --screencopy --control "$OUT/ctl" --width "$W" --height "$H" >"$OUT/direct.log" 2>&1 &
CPID=$!
i=0
while [ $i -lt 100 ]; do
  grep -q 'dmabuf-direct-test: READY' "$OUT/direct.log" 2>/dev/null && break
  kill -0 "$CPID" 2>/dev/null || break
  sleep 0.1
  i=$((i + 1))
done
cat "$OUT/direct.log"
wait "$CPID" || fail "direct-scanout client failed"
grep -q 'direct scanout:' "$LOG" || fail "Lws did not use direct scanout for the virtio-gpu dmabuf"
grep -q 'hardware cursor plane:' "$LOG" || fail "DRM hardware cursor plane was not initialised"
grep -q 'hardware cursor shown at' "$LOG" || fail "hardware cursor was not shown during direct scanout"
grep -q 'SCREENCOPY OK mode=virtio-gpu' "$OUT/direct.log" ||
  fail "screencopy did not capture the direct-scanout content"
if grep -q 'direct scanout unavailable' "$LOG"; then
  fail "direct scanout unexpectedly fell back"
fi

echo "-- CPU fallback (memfd dmabuf, KMS cannot import)"
XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY=wayland-0 \
  "$TEST" --memfd --screencopy --control "$OUT/ctl" --width "$W" --height "$H" >"$OUT/fallback.log" 2>&1 &
CPID=$!
i=0
while [ $i -lt 100 ]; do
  grep -q 'dmabuf-direct-test: READY' "$OUT/fallback.log" 2>/dev/null && break
  kill -0 "$CPID" 2>/dev/null || break
  sleep 0.1
  i=$((i + 1))
done
cat "$OUT/fallback.log"
wait "$CPID" || fail "fallback client failed"
grep -q 'direct scanout unavailable: cannot import dmabuf' "$LOG" ||
  fail "Lws did not attempt and fall back from direct scanout for the memfd dmabuf"
grep -q 'dmabuf-direct-test: OK mode=memfd released=1' "$OUT/fallback.log" ||
  fail "CPU fallback did not release the client buffer after software import"
grep -q 'SCREENCOPY OK mode=memfd' "$OUT/fallback.log" ||
  fail "screencopy did not capture the CPU-fallback content"
grep -q 'hardware cursor shown at 767,575' "$LOG" ||
  fail "hardware cursor did not track the pointer in CPU composition mode"

kill -0 "$APID" 2>/dev/null || fail "Lws exited during scanout tests"
# The first 1 fps record frame is captured while the direct-scanout client is
# on screen: it must include the direct content (same capture_prepare hook as
# screenshots/screencopy). A blank/CPU-only frame would compress to a few KB.
[ -s "$OUT/rec/frame-000000.png" ] || fail "record frame-000000.png missing"
REC_BYTES=$(wc -c < "$OUT/rec/frame-000000.png")
[ "$REC_BYTES" -gt 10000 ] ||
  fail "record frame-000000.png is only $REC_BYTES bytes (direct content not merged)"
kill -TERM "$APID" 2>/dev/null || true
wait "$APID" 2>/dev/null || true
APID=""
[ -s "$OUT/shot.png" ] || fail "exit screenshot missing"
if grep -q 'error in client communication' "$LOG"; then
  fail "client protocol error in Lws log"
fi
echo "drm scanout smoke: PASS (direct KMS scanout + hardware cursor + screencopy/record merge + CPU fallback; screenshot $(wc -c < "$OUT/shot.png") bytes, record0 $REC_BYTES bytes)"
exit 0
