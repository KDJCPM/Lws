#!/usr/bin/env bash
# Build a minimal Android 10 (API 29) ARM64 bionic sysroot so the static-free
# Lws package can be executed under qemu-aarch64 for tests:
#   system/bin/linker64
#   system/lib64/{libc.so,libm.so,libdl.so}
# These are the only Android system libraries the headless Lws binary needs at
# load time; libandroid/libgui/libutils/libbinder_ndk are dlopen()ed only for
# the real SurfaceFlinger output, which qemu cannot provide.
#
# Source: Google's Android 10 default ARM64 emulator system image
# (arm64-v8a-29_r08.zip, SHA-1 fa0d67d7430fcc84b2fe2508ea81e92ac644e264).
# The image has a super partition; this script parses the LP metadata to pull
# out the system ext4 partition and uses debugfs to extract the four files.
set -euo pipefail

OUT=${1:-build/android10-sysroot}
CACHE=${LWS_SYSROOT_CACHE:-build/downloads}
ZIP="$CACHE/arm64-v8a-29_r08.zip"
URL="https://dl.google.com/android/repository/sys-img/android/arm64-v8a-29_r08.zip"
SHA1="fa0d67d7430fcc84b2fe2508ea81e92ac644e264"
MARKER="$OUT/.ready"

if [ -f "$MARKER" ] && [ -x "$OUT/system/bin/linker64" ] &&
   [ -f "$OUT/system/lib64/libc.so" ]; then
  echo "sysroot already present: $OUT"
  exit 0
fi

for tool in curl unzip debugfs python3 sha1sum; do
  command -v "$tool" >/dev/null || { echo "missing tool: $tool" >&2; exit 1; }
done

mkdir -p "$CACHE" "$OUT/system/bin" "$OUT/system/lib64"
if [ ! -f "$ZIP" ]; then
  echo "downloading Android 10 ARM64 system image (~475 MB)..."
  curl -fL --retry 5 --retry-all-errors -o "$ZIP.part" "$URL"
  mv "$ZIP.part" "$ZIP"
fi
echo "$SHA1  $ZIP" | sha1sum -c - >/dev/null

WORK=$(mktemp -d "${TMPDIR:-/tmp}/lws-sysroot.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
echo "extracting system.img (this needs ~4.2 GB temporarily)..."
unzip -o -q "$ZIP" 'arm64-v8a/system.img' -d "$WORK"
IMG="$WORK/arm64-v8a/system.img"

echo "locating the system partition in the super image..."
python3 - "$IMG" "$WORK/system.ext4" <<'PY'
import struct, sys
src_path, out_path = sys.argv[1], sys.argv[2]
f = open(src_path, 'rb')
f.seek(512)
gpt = f.read(92)
if gpt[:8] != b'EFI PART':
    raise SystemExit('not a GPT image')
part_lba = struct.unpack_from('<Q', gpt, 72)[0]
part_count = struct.unpack_from('<I', gpt, 80)[0]
part_size = struct.unpack_from('<I', gpt, 84)[0]
f.seek(part_lba * 512)
super_off = None
for _ in range(part_count):
    ent = f.read(part_size)
    if ent[:16] == b'\0' * 16:
        continue
    first = struct.unpack_from('<Q', ent, 32)[0]
    last = struct.unpack_from('<Q', ent, 40)[0]
    name = ent[56:128].decode('utf-16le').rstrip('\0')
    if name == 'super':
        super_off = first * 512
        super_len = (last - first + 1) * 512
        break
if super_off is None:
    raise SystemExit('super partition not found')
f.seek(super_off + 12288)  # primary LP metadata is at 0x3000 in the super partition
hdr = f.read(128)
magic, major, minor, hsize = struct.unpack_from('<IHHI', hdr, 0)
if magic != 0x414c5030:
    raise SystemExit('bad LP metadata magic')
tables_size = struct.unpack_from('<I', hdr, 44)[0]
p_desc = struct.unpack_from('<III', hdr, 80)
e_desc = struct.unpack_from('<III', hdr, 92)
f.seek(super_off + 12288 + hsize)
tables = f.read(tables_size)
parts = []
for i in range(p_desc[1]):
    raw = tables[p_desc[0] + i * p_desc[2]: p_desc[0] + (i + 1) * p_desc[2]]
    name = raw[:36].rstrip(b'\0').decode()
    attrs, first_ext, num_ext, group = struct.unpack_from('<IIII', raw, 36)
    parts.append((name, first_ext, num_ext))
exts = []
for i in range(e_desc[1]):
    raw = tables[e_desc[0] + i * e_desc[2]: e_desc[0] + (i + 1) * e_desc[2]]
    exts.append(struct.unpack_from('<QIQI', raw, 0))
system = next((p for p in parts if p[0] == 'system'), None)
if not system:
    raise SystemExit('system partition not found')
_, first_ext, num_ext = system
with open(out_path, 'wb') as out:
    for ext in exts[first_ext:first_ext + num_ext]:
        sectors, target_type, target_data, source = ext
        if target_type != 0:
            raise SystemExit('unexpected non-linear system extent')
        f.seek(super_off + target_data * 512)
        remaining = sectors * 512
        while remaining:
            chunk = f.read(min(1 << 20, remaining))
            if not chunk:
                raise SystemExit('short read')
            out.write(chunk)
            remaining -= len(chunk)
print('system.ext4 extracted')
PY

echo "extracting bionic linker and libc/libm/libdl..."
debugfs -R "dump -p /system/apex/com.android.runtime.debug/bin/linker64 $OUT/system/bin/linker64" "$WORK/system.ext4" >/dev/null 2>&1
for lib in libc.so libm.so libdl.so; do
  debugfs -R "dump -p /system/apex/com.android.runtime.debug/lib64/bionic/$lib $OUT/system/lib64/$lib" "$WORK/system.ext4" >/dev/null 2>&1
done
chmod 755 "$OUT/system/bin/linker64"
chmod 644 "$OUT/system/lib64"/*.so
touch "$MARKER"
echo "Android 10 sysroot ready: $OUT"
ls -lh "$OUT/system/bin/linker64" "$OUT/system/lib64"
