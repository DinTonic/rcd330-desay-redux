#!/bin/bash
# Runs in the kernel image. Builds wcp-mirror (src/mirror, docs/mirroring.md): UxPlay's AirPlay receiver library with
# a static OpenSSL 1.1.1 (libcrypto only; the radio's is 1.0.1p, UxPlay needs 1.1.1) and libplist, and FFmpeg's AAC
# decoder (libavcodec with that one decoder, LGPL) for the iPhone's sound (AAC-ELD), for glibc 2.15.
# usage: build_mirror.sh CROSS_PREFIX DOWNLOADS_DIR CACHE_DIR OUT_FILE
# Used by build_kernel.sh (the image), quick-build.sh and build_video_player.sh (SSH tests). OpenSSL and libplist are
# kept in CACHE_DIR and rebuilt only when their downloads change; so is FFmpeg (CACHE_DIR/ff).
set -euo pipefail
T=$1; DL=$2; CACHE=$3; OUT=$4
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
mkdir -p "$CACHE" "$(dirname "$OUT")"
sum=$( (sha256sum "$DL/openssl.tar.gz" "$DL/libplist.tar.bz2" | cut -d" " -f1; echo "deps v1") | md5sum | cut -d" " -f1)
[ "$(cat "$CACHE/deps.md5" 2>/dev/null)" = "$sum" ] || rm -f "$CACHE/libcrypto.a" "$CACHE/libplist-2.0.a"
if [ ! -s "$CACHE/libcrypto.a" ] || [ ! -s "$CACHE/libplist-2.0.a" ]; then
    rm -rf "$CACHE/include"; mkdir -p "$CACHE/include"
    (   cd "$B"; tar -xzf "$DL/openssl.tar.gz"; cd openssl-*
        # Only libcrypto, as UxPlay uses it: no TLS, engines or modules loaded at run time.
        ./Configure linux-armv4 no-shared no-tests no-engine no-dso no-async no-ssl no-tls no-dtls no-comp -fPIC -O2 \
            --cross-compile-prefix="$T" > "$CACHE/openssl.log" 2>&1
        { make -j"$(nproc)" build_generated && make -j"$(nproc)" libcrypto.a; } >> "$CACHE/openssl.log" 2>&1 ||
            { tail -40 "$CACHE/openssl.log"; exit 1; }
        cp libcrypto.a "$CACHE/"; cp -r include/openssl "$CACHE/include/" )
    (   cd "$B"; tar -xjf "$DL/libplist.tar.bz2"; cd libplist-*
        ./configure --host=arm-linux-gnueabihf CC="${T}gcc" AR="${T}ar" RANLIB="${T}ranlib" CFLAGS="-O2 -std=gnu99 -fPIC" \
            --without-cython --enable-static --disable-shared --without-tools > "$CACHE/plist.log" 2>&1 ||
            { tail -40 "$CACHE/plist.log"; exit 1; }
        { make -j"$(nproc)" -C libcnary && make -j"$(nproc)" -C src; } >> "$CACHE/plist.log" 2>&1 ||
            { tail -40 "$CACHE/plist.log"; exit 1; }
        cp src/.libs/libplist-2.0.a "$CACHE/"; cp -r include/plist "$CACHE/include/" )
    echo "$sum" > "$CACHE/deps.md5"
fi
fsum=$( (sha256sum "$DL/ffmpeg.tar.xz" | cut -d" " -f1; echo "ffmpeg v2 aac alac") | md5sum | cut -d" " -f1)
if [ "$(cat "$CACHE/ff.md5" 2>/dev/null)" != "$fsum" ] || [ ! -s "$CACHE/ff/lib/libavcodec.a" ]; then
    rm -rf "$CACHE/ff"
    (   cd "$B"; tar -xJf "$DL/ffmpeg.tar.xz"; cd ffmpeg-*
        # The AAC decoder (it does AAC-ELD, the mirroring sound) and ALAC (sound sent to it as an AirPlay speaker), and what
        # they need, nothing else: no formats, devices or filters.
        ./configure --prefix="$CACHE/ff" --enable-cross-compile --cross-prefix="$T" --arch=arm --cpu=cortex-a15 \
            --target-os=linux --enable-pic --disable-everything --disable-autodetect --disable-programs --disable-doc \
            --disable-avdevice --disable-avformat --disable-swscale --disable-postproc --disable-avfilter \
            --disable-swresample --disable-network --enable-decoder=aac --enable-decoder=alac --enable-static --disable-shared \
            > "$CACHE/ffmpeg.log" 2>&1 || { tail -40 ffbuild/config.log; exit 1; }
        { make -j"$(nproc)" && make install; } >> "$CACHE/ffmpeg.log" 2>&1 || { tail -40 "$CACHE/ffmpeg.log"; exit 1; } )
    echo "$fsum" > "$CACHE/ff.md5"
fi
tar -xzf "$DL/uxplay.tar.gz" -C "$B"
L=$(echo "$B"/UxPlay-*/lib)
# dns_sd.c opens the radio's libdns_sd.so with dlopen (HAVE_LIBDL) and declares what it uses itself; it still includes
# <dns_sd.h> and uses one constant from it.
mkdir -p "$B/stub"; echo "#define kDNSServiceErr_NoError 0" > "$B/stub/dns_sd.h"
mkdir -p "$B/o"
for f in "$L"/*.c "$L"/playfair/*.c "$L"/fairplay_v2/*.c "$L"/llhttp/*.c "$L"/dns_sd/dns_sd.c /p/src/mirror/wcp_mirror.c; do
    o="$B/o/$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
    # As UxPlay's own Linux build (lib/CMakeLists.txt), with libplist >= 2.3 and OpenSSL 1.1.1's API.
    "${T}gcc" -c -O2 -std=gnu99 -fPIC -Wall -Wno-unused-function -D_GNU_SOURCE -DHAVE_LIBDL -DNOHOLD -DPLIST_210 -DPLIST_230 \
        -DOPENSSL_API_COMPAT=0x10101000L -D_LINUX -DTARGET_POSIX -D_FILE_OFFSET_BITS=64 \
        -I"$B/stub" -I"$L" -I"$L/playfair" -I"$L/fairplay_v2" -I"$L/llhttp" -I"$CACHE/include" -I"$CACHE/ff/include" \
        -o "$o" "$f" 2> "$B/cc.log" ||
        { cat "$B/cc.log"; exit 1; }
    case $f in /p/*) [ -s "$B/cc.log" ] && cat "$B/cc.log" ;; esac   # our own warnings only
done
"${T}gcc" -o "$OUT" "$B"/o/*.o "$CACHE/libplist-2.0.a" "$CACHE/libcrypto.a" "$CACHE/ff/lib/libavcodec.a" \
    "$CACHE/ff/lib/libavutil.a" -ldl -lpthread -lrt -lm
"${T}strip" "$OUT"
# The radio has glibc 2.15 (rootfs/lib/libc-2.15.so); anything newer would not load.
n=$("${T}objdump" -T "$OUT" | grep -cE "GLIBC_2\.(1[6-9]|[2-9][0-9])" || true)
[ "$n" = 0 ] || { echo "wcp-mirror needs symbols newer than glibc 2.15:"; "${T}objdump" -T "$OUT" | grep -E "GLIBC_2\.(1[6-9]|[2-9][0-9])"; exit 1; }
echo "wcp-mirror: $(stat -c %s "$OUT") bytes"
