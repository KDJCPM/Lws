#!/bin/sh
# wp_linux_drm_syncobj_v1 smoke test.
#
# Requires a DRM device with timeline syncobj support (e.g. QEMU virtio-gpu or
# a modern Linux GPU; the Adreno/msm render node used for the nested GPU tests
# lacks DRM_CAP_SYNCOBJ_TIMELINE so this test is SKIPPED there). Runs Lws in
# headless mode and drives the explicit-sync protocol with a software-imported
# dmabuf (memfd) plus protocol-error cases.
#
# Usage: tests/drm-syncobj-smoke.sh [LWS_BIN] [TEST_BIN] [DRM_DEVICE] [OUT_DIR]
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LWS=${1:-$ROOT/output/host/lws/bin/lws}
TEST=${2:-$ROOT/output/host/test-drm-syncobj}
DRM_DEVICE=${3:-/dev/dri/card0}
OUT=${4:-/tmp/lws-drm-syncobj}
RT="$OUT/rt"
LOG="$OUT/lws.log"

fail() {
  echo "drm syncobj smoke: FAIL: $*" >&2
  [ -f "$LOG" ] && { echo "--- lws log ---"; cat "$LOG"; echo "--- end ---"; }
  exit 1
}

[ -x "$LWS" ] || { echo "drm-syncobj-smoke: missing $LWS" >&2; exit 2; }
[ -x "$TEST" ] || { echo "drm-syncobj-smoke: missing $TEST" >&2; exit 2; }
LPID=""
APID=""
BPID=""
cleanup() {
  [ -n "${BPID:-}" ] && kill -TERM "$BPID" 2>/dev/null
  [ -n "${APID:-}" ] && kill -TERM "$APID" 2>/dev/null
  [ -n "${LPID:-}" ] && kill -TERM "$LPID" 2>/dev/null
  return 0
}
trap cleanup EXIT INT TERM
if [ ! -e "$DRM_DEVICE" ]; then
  echo "drm syncobj smoke: SKIP (no $DRM_DEVICE)"
  exit 77
fi
rm -rf "$OUT"
mkdir -p "$OUT" || exit 2
if ! "$TEST" probe --drm-device "$DRM_DEVICE" >"$OUT/probe.log" 2>&1; then
  echo "drm syncobj smoke: SKIP ($DRM_DEVICE lacks timeline syncobj: $(cat "$OUT/probe.log"))"
  exit 77
fi
mkdir -p "$RT" && chmod 700 "$RT" || fail "cannot create runtime dir"

echo "== drm syncobj smoke =="
cat "$OUT/probe.log"
XDG_RUNTIME_DIR="$RT" "$LWS" --no-output --size 800x600 --socket wayland-0 \
  --control "$OUT/ctl" --screenshot "$OUT/shot.png" --exit-after 45 -v \
  >"$LOG" 2>&1 &
LPID=$!
i=0
while [ $i -lt 100 ]; do
  [ -S "$RT/wayland-0" ] && break
  kill -0 "$LPID" 2>/dev/null || fail "Lws exited before creating its socket"
  sleep 0.1
  i=$((i + 1))
done
[ -S "$RT/wayland-0" ] || fail "Lws did not create its Wayland socket"
grep -q 'syncobj: wp_linux_drm_syncobj_v1 enabled' "$LOG" ||
  fail "Lws did not advertise wp_linux_drm_syncobj_v1"

run() {
  mode=$1
  shift
  echo "-- $mode"
  XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY=wayland-0 \
    "$TEST" --drm-device "$DRM_DEVICE" "$@" "$mode" \
    >"$OUT/$mode.log" 2>&1 || {
      cat "$OUT/$mode.log"; fail "$mode failed";
    }
  cat "$OUT/$mode.log"
}

run basic --expect-wait
run repeat-import
run destroy-timeline
run invalid-timeline
run surface-exists
run no-buffer
run no-acquire
run no-release
run conflicting
run unsupported
run no-surface

# The compositor must still be alive after all protocol-error clients.
kill -0 "$LPID" 2>/dev/null || fail "Lws exited after client protocol errors"
# TERM triggers the exit screenshot (headless canvas, software-imported dmabuf).
kill -TERM "$LPID" 2>/dev/null || true
wait "$LPID" 2>/dev/null || true
LPID=""
[ -s "$OUT/shot.png" ] || fail "exit screenshot was not written after sync commits"

# ---- Lws A (parent) -> Lws B (nested) -> syncobj client --------------------
# A exposes wp_linux_drm_syncobj_v1 (headless A still opens card0 for syncobj),
# dmabuf v4 (software) and wl_subcompositor. B binds A's syncobj manager and
# forwards the client's points to its parent GPU surface; A waits/signals them
# in its software-import path. This exercises parent forwarding without a GPU.
echo "== drm syncobj smoke: parent chain =="
RT2="$OUT/chain-rt"
rm -rf "$OUT/chain" "$RT2"
mkdir -p "$OUT/chain" "$RT2" && chmod 700 "$RT2" || fail "cannot create chain dirs"
XDG_RUNTIME_DIR="$RT2" "$LWS" --no-output --size 800x600 --socket wayland-0 \
  --control "$OUT/chain/ctl-a" --screenshot "$OUT/chain/shot-a.png" \
  --exit-after 40 -v >"$OUT/chain/lws-a.log" 2>&1 &
APID=$!
i=0
while [ $i -lt 100 ]; do
  [ -S "$RT2/wayland-0" ] && break
  kill -0 "$APID" 2>/dev/null || fail "parent Lws A exited early"
  sleep 0.1
  i=$((i + 1))
done
[ -S "$RT2/wayland-0" ] || fail "parent Lws A did not create its socket"
XDG_RUNTIME_DIR="$RT2" WAYLAND_DISPLAY=wayland-0 "$LWS" --backend=wayland \
  --size 800x600 --socket wayland-1 --control "$OUT/chain/ctl-b" \
  --exit-after 30 -v >"$OUT/chain/lws-b.log" 2>&1 &
BPID=$!
i=0
while [ $i -lt 100 ]; do
  [ -S "$RT2/wayland-1" ] && break
  kill -0 "$BPID" 2>/dev/null || {
    cat "$OUT/chain/lws-b.log"; fail "nested Lws B exited early";
  }
  sleep 0.1
  i=$((i + 1))
done
[ -S "$RT2/wayland-1" ] || fail "nested Lws B did not create its socket"
grep -q 'parent explicit sync available' "$OUT/chain/lws-b.log" || {
  cat "$OUT/chain/lws-b.log"
  fail "nested Lws B did not bind A's wp_linux_drm_syncobj_v1"
}
grep -q 'GPU dmabuf pass-through ready' "$OUT/chain/lws-b.log" || {
  cat "$OUT/chain/lws-b.log"
  fail "nested Lws B did not enable GPU dmabuf pass-through through A"
}
XDG_RUNTIME_DIR="$RT2" WAYLAND_DISPLAY=wayland-1 "$TEST" --drm-device "$DRM_DEVICE" basic >"$OUT/chain/basic.log" 2>&1 || { cat "$OUT/chain/basic.log"; fail "chain basic failed"; }
cat "$OUT/chain/basic.log"
kill -0 "$APID" 2>/dev/null || fail "parent Lws A exited during chain test"
kill -TERM "$BPID" 2>/dev/null || true
wait "$BPID" 2>/dev/null || true
BPID=""
kill -TERM "$APID" 2>/dev/null || true
wait "$APID" 2>/dev/null || true
APID=""
[ -s "$OUT/chain/shot-a.png" ] || fail "parent A exit screenshot missing"
if grep -q 'error in client communication' "$OUT/chain/lws-a.log" "$OUT/chain/lws-b.log"; then
  cat "$OUT/chain/lws-a.log" "$OUT/chain/lws-b.log"
  fail "parent chain reported a protocol error"
fi
echo "drm syncobj smoke: PASS (basic/repeat/destroy-timeline + 8 protocol errors; screenshot $(wc -c < "$OUT/shot.png") bytes)"
echo "drm syncobj smoke: PASS chain (A -> B -> client; parent forward; screenshot $(wc -c < "$OUT/chain/shot-a.png") bytes)"
exit 0
