#!/usr/bin/env bash
# Verify a release tar.gz: layout, ELF, RUNPATH $ORIGIN/../lib, dependency chain.
# Usage: scripts/verify-package.sh <tar.gz> <android|linux>
set -euo pipefail
TAR=${1:?usage: verify-package.sh <tar.gz> <android|linux>}
PLATFORM=${2:?usage: verify-package.sh <tar.gz> <android|linux>}
case "$PLATFORM" in android|linux) ;; *) echo "bad platform $PLATFORM" >&2; exit 2;; esac

echo "== $TAR ($PLATFORM) =="
tar -tzf "$TAR" | tee /tmp/lws-tar-list.txt
grep -q '^lws/bin/lws$' /tmp/lws-tar-list.txt
grep -q '^lws/lib/liblws.so$' /tmp/lws-tar-list.txt
grep -q '^lws/lib/libwayland-server.so$' /tmp/lws-tar-list.txt
grep -q '^lws/lib/libwayland-client.so$' /tmp/lws-tar-list.txt
if grep -qEi '\.(jar|dex|apk|class)$' /tmp/lws-tar-list.txt; then
  echo "unexpected Java/Android artifact in package" >&2; exit 1
fi
if grep -q 'libgui\|libandroid\.so\|libutils\.so\|libbinder' /tmp/lws-tar-list.txt; then
  echo "Android display libraries must not be bundled" >&2; exit 1
fi

rm -rf /tmp/lws-verify && mkdir -p /tmp/lws-verify
tar -xzf "$TAR" -C /tmp/lws-verify
PKG=/tmp/lws-verify/lws
test -x "$PKG/bin/lws"
test -f "$PKG/lib/liblws.so"
test -f "$PKG/lib/libwayland-server.so"
test -f "$PKG/lib/libwayland-client.so"
ls -lh "$PKG/bin" "$PKG/lib"

file "$PKG/bin/lws" | tee /tmp/lws-file.txt
grep -q 'ELF 64-bit LSB.*ARM aarch64' /tmp/lws-file.txt
grep -q 'dynamically linked' /tmp/lws-file.txt
if [ "$PLATFORM" = android ]; then
  grep -q 'interpreter /system/bin/linker64' /tmp/lws-file.txt
  grep -q 'for Android 29' /tmp/lws-file.txt
else
  grep -q 'interpreter /lib/ld-linux-aarch64.so.1' /tmp/lws-file.txt
fi

echo "=== bin/lws dynamic section ==="
readelf -d "$PKG/bin/lws" | tee /tmp/lws-bin-dyn.txt
grep -q 'RUNPATH.*\$ORIGIN/\.\./lib' /tmp/lws-bin-dyn.txt
for n in liblws.so libwayland-server.so libwayland-client.so libffi.so libdrm.so; do
  grep -q "NEEDED.*\[$n" /tmp/lws-bin-dyn.txt || {
    echo "missing NEEDED for $n" >&2; exit 1; }
done
grep -q 'NEEDED.*\[libdrm\.so' /tmp/lws-bin-dyn.txt
grep -q 'NEEDED.*\[libffi\.so' /tmp/lws-bin-dyn.txt

echo "=== liblws / libwayland / libdrm runpaths ==="
readelf -d "$PKG/lib/liblws.so" | grep -E 'NEEDED|SONAME|RUNPATH'
readelf -d "$PKG/lib/libwayland-server.so" | grep -E 'NEEDED|SONAME|RUNPATH'
readelf -d "$PKG/lib/libwayland-client.so" | grep -E 'NEEDED|SONAME|RUNPATH'
readelf -d "$PKG/lib/liblws.so" | grep -q 'RUNPATH.*\$ORIGIN'
readelf -d "$PKG/lib/libwayland-server.so" | grep -q 'RUNPATH.*\$ORIGIN'
readelf -d "$PKG/lib/libwayland-client.so" | grep -q 'RUNPATH.*\$ORIGIN'
for f in "$PKG"/lib/libdrm.so*; do
  [ -f "$f" ] && { echo "== $f"; readelf -d "$f" | grep -E 'SONAME|NEEDED'; break; }
done
for f in "$PKG"/lib/libffi.so*; do
  [ -f "$f" ] && { echo "== $f"; readelf -d "$f" | grep -E 'SONAME|NEEDED'; break; }
done

# Every non-system NEEDED must resolve to a file in lib/.
for n in $(readelf -d "$PKG/bin/lws" | sed -n 's/.*NEEDED.*\[\(.*\)\].*/\1/p'); do
  case "$PLATFORM:$n" in
    android:libc.so|android:libm.so|android:libdl.so) ;;
    linux:libc.so.6|linux:libm.so.6|linux:libdl.so.2|linux:libpthread.so.0|linux:libgcc_s.so.1|linux:ld-linux-aarch64.so.1) ;;
    *) test -e "$PKG/lib/$n" || { echo "missing bundled dependency: $n" >&2; exit 1; } ;;
  esac
done
echo "package OK: $TAR"
