#!/usr/bin/env bash
# Lws integration tests.
#
#   tests/run-tests.sh host <path-to-lws>     e.g. output/host/lws/bin/lws
#   tests/run-tests.sh qemu <path-to-lws>     e.g. extracted/lws/bin/lws (ARM64 package)
#
# `qemu` runs the ARM64 package binary under qemu-aarch64-static with an
# Android 10 bionic sysroot (LWS_ANDROID_SYSROOT, see
# scripts/fetch-android10-sysroot.sh); the Wayland test client is always the
# host build (make test-client -> output/host/test-window). The suite starts
# Lws headless, drives it over the control socket, checks screenshots and
# writes everything to tests/out/.
#
# Environment overrides:
#   LWS_TEST_CLIENT   path to test-window (default output/host/test-window)
#   QEMU              qemu-aarch64-static wrapper for qemu mode
#   LWS_QEMU_SYSROOT  qemu -L sysroot (LWS_ANDROID_SYSROOT is also accepted)
#   LWS_TEST_BACKEND  headless (default) or nested
#   LWS_TEST_PARENT_DISPLAY  parent Wayland socket for nested tests
#   LWS_TEST_OUT      output dir for screenshots/logs (default tests/out)
#   PYTHON            python3 interpreter
#
# Nothing is compiled here; run `make test-client` (or `make host`) first.

set -u

usage() {
  echo "usage: $0 host|qemu <path-to-lws>" >&2
  echo "  host  run a native host build, e.g. tests/run-tests.sh host output/host/lws" >&2
  echo "  qemu  run the ARM64 package under qemu-aarch64-static, e.g." >&2
  echo "        LWS_ANDROID_SYSROOT=build/android10-sysroot tests/run-tests.sh qemu extracted/lws/bin/lws" >&2
  exit 2
}

[ "$#" -eq 2 ] || usage
MODE=$1
BIN_ARG=$2
case "$MODE" in
  host|qemu) ;;
  *) usage ;;
esac

# Resolve the caller's path before changing directory.
case "$BIN_ARG" in
  /*) LWS_BIN=$BIN_ARG ;;
  *) LWS_BIN=$(pwd)/$BIN_ARG ;;
esac
if [ ! -f "$LWS_BIN" ]; then
  echo "error: lws binary not found: $BIN_ARG" >&2
  exit 2
fi
if [ ! -x "$LWS_BIN" ]; then
  echo "error: lws binary is not executable: $BIN_ARG" >&2
  exit 2
fi

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd) || exit 2
cd "$ROOT" || exit 2

CLIENT=${LWS_TEST_CLIENT:-$ROOT/output/host/test-window}
if [ ! -x "$CLIENT" ]; then
  echo "error: test client not found or not executable: $CLIENT" >&2
  echo "       build it first with: make test-client" >&2
  exit 2
fi

PYTHON=${PYTHON:-python3}
if ! command -v "$PYTHON" >/dev/null 2>&1; then
  echo "error: python3 not found" >&2
  exit 2
fi
if ! "$PYTHON" -c 'import PIL' >/dev/null 2>&1; then
  echo "error: Python Pillow is required for screenshot checks" >&2
  echo "       Debian/Ubuntu: apt-get install -y python3-pil" >&2
  exit 2
fi

QEMU_BIN=""
if [ "$MODE" = qemu ]; then
  QEMU_BIN=${QEMU:-qemu-aarch64-static}
  if ! command -v "$QEMU_BIN" >/dev/null 2>&1; then
    if [ -x "$QEMU_BIN" ]; then
      :
    else
      echo "error: qemu wrapper '$QEMU_BIN' not found; install qemu-user-static" >&2
      exit 2
    fi
  fi
  if ! "$QEMU_BIN" --version >/dev/null 2>&1; then
    echo "error: '$QEMU_BIN' does not run" >&2
    exit 2
  fi
fi

OUT=${LWS_TEST_OUT:-$ROOT/tests/out}
rm -rf -- "$OUT"
mkdir -p "$OUT" || exit 2

RUNTIME=$(mktemp -d "${TMPDIR:-/tmp}/lws-tests.XXXXXX") || exit 2
chmod 700 "$RUNTIME" || { rm -rf -- "$RUNTIME"; exit 2; }
cleanup() {
  rm -rf -- "$RUNTIME"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

echo "== Lws tests ($MODE) =="
echo "lws:      $LWS_BIN"
echo "client:   $CLIENT"
if [ "$MODE" = qemu ]; then
  echo "qemu:     $QEMU_BIN"
fi
if [ "${LWS_TEST_BACKEND:-headless}" != headless ]; then
  echo "backend:  $LWS_TEST_BACKEND (parent: ${LWS_TEST_PARENT_DISPLAY:-$WAYLAND_DISPLAY})"
fi
echo "out:      $OUT"
echo "runtime:  $RUNTIME"
echo

"$PYTHON" "$ROOT/tests/suite.py" \
  --mode "$MODE" \
  --lws "$LWS_BIN" \
  --client "$CLIENT" \
  --qemu "${QEMU_BIN:-qemu-aarch64-static}" \
  --root "$ROOT" \
  --out "$OUT" \
  --runtime-dir "$RUNTIME"
status=$?

echo
if [ "$status" -eq 0 ]; then
  echo "run-tests.sh: PASS"
else
  echo "run-tests.sh: FAIL (exit $status)"
  echo "artifacts: $OUT"
fi
exit "$status"
