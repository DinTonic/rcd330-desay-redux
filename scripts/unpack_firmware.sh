#!/bin/bash
# Unpacks the whole stock SW0317 update into firmware/extracted: os/, kernel.decompressed, rootfs/, minifs/, svp/,
# app-pkg/ and apps/ (scripts/unpack_firmware.py), for reverse engineering (Ghidra, REA) and for the QEMU emulator
# (vw-rcd330-desay-b-version-qemu links its firmware/extracted here). The build itself does not need it.
# usage: scripts/unpack_firmware.sh [--force]   (--force: unpack again over an existing firmware/extracted)
#   FIRMWARE=/path/to.bin  as for ./build.sh; checked against config/pins.env
#   OUT=/path/to/dir       somewhere else than firmware/extracted
. "$(dirname "$0")/common.sh"
force=
for a in "$@"; do case $a in --force) force=1 ;; *) sed -n 2,7p "$0"; exit 2 ;; esac; done
OUT=${OUT:-$ROOT/firmware/extracted}
[ -f "$FIRMWARE" ] || { echo "Put the SW0317 .bin in firmware/ or set FIRMWARE=/path/to.bin" >&2; exit 2; }
have=$(shasum -a 256 "$FIRMWARE" | cut -d' ' -f1)
[ "$have" = "$FIRMWARE_SHA256" ] || { echo "$FIRMWARE is not the SW0317 image this project uses (SHA-256 $have)" >&2; exit 2; }
docker image inspect rcd330-wcp-tools >/dev/null 2>&1 || { echo "run ./build.sh once first (tools image)" >&2; exit 2; }
if [ -L "$OUT" ]; then
    echo "$OUT is a symlink to $(readlink "$OUT"); it is replaced, its target left alone"
elif [ -e "$OUT" ] && [ -z "$force" ]; then
    echo "$OUT already exists; use --force to unpack it again" >&2; exit 2
fi
parent=$(dirname "$OUT"); name=$(basename "$OUT"); new=.$name.new
mkdir -p "$parent"; rm -rf "${parent:?}/$new"

# Unpacked in the container first: its file system tells upper from lower case, a Mac folder does not.
docker run --rm -v "$ROOT/scripts":/s:ro -v "$FIRMWARE":/fw.bin:ro -v "$parent":/o rcd330-wcp-tools bash -c '
set -euo pipefail
python3 -I /s/unpack_firmware.py /fw.bin /tmp/x
# Device nodes, pipes and sockets cannot be made in a Mac folder (the emulator makes its own /dev).
special=$(find /tmp/x \( -type c -o -type b -o -type p -o -type s \) | wc -l)
find /tmp/x \( -type c -o -type b -o -type p -o -type s \) -delete
for d in rootfs minifs svp apps; do
    [ -d /tmp/x/$d ] || continue
    c=$(cd /tmp/x/$d && find . | tr "[:upper:]" "[:lower:]" | sort | uniq -d | wc -l)
    echo "$d: $(find /tmp/x/$d | wc -l) entries$( [ "$c" -gt 0 ] && echo "; $c names differ only in case from another (a Mac disk keeps one of each pair)")"
done
[ "$special" -gt 0 ] && echo "$special device nodes, pipes or sockets left out"
mkdir /o/'"$new"'
(cd /tmp/x && tar -cf - .) | tar -xf - --no-same-owner -C /o/'"$new"'
'
for f in os/uImage os/dra7-mib2-g.dtb kernel.decompressed rootfs/usr/lib/libwayland-client.so.0.3.0 svp/bin/carplayservice; do
    [ -s "$parent/$new/$f" ] || { echo "unpacking failed: no $f; $OUT left as it was" >&2; exit 1; }
done
if [ -L "$OUT" ]; then rm "$OUT"; else rm -rf "${parent:?}/$name"; fi
mv "$parent/$new" "$OUT"
echo "unpacked to $OUT ($(du -sh "$OUT" | cut -f1))"
