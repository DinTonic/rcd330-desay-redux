#!/bin/bash
# Runs in the kernel image. Builds vp-player (src/video-player) with mbedTLS built in, for the radio's glibc 2.15.
# usage: build_vp_player.sh CROSS_PREFIX MBEDTLS_TARBALL CACHE_DIR OUT_FILE
# Used by build_kernel.sh (the image), quick-build.sh and build_video_player.sh (SSH tests). The mbedTLS library is
# kept in CACHE_DIR and rebuilt only when its configuration or patch changes.
set -euo pipefail
T=$1; TARBALL=$2; CACHE=$3; OUT=$4
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
mkdir -p "$B/m" "$CACHE" "$(dirname "$OUT")"
tar -xjf "$TARBALL" -C "$B/m" --strip-components=1
M=$B/m
CFG=/p/src/video-player/mbedtls_user_config.h
cat $CFG >> $M/include/mbedtls/mbedtls_config.h   # the build tree is temporary; the library and vp-player share it
# mbedTLS 3.6 fixes SHA-256 for external TLS 1.3 PSKs (ssl_tls13_psk_get_identity/_get_psk); the iPhone's proxy needs
# SHA-384 (docs/carplay-video.md), so the hash becomes a variable vp-player sets (vp_external_psk_hash).
C13=$M/library/ssl_tls13_client.c
[ "$(grep -c "\*hash_alg = PSA_ALG_SHA_256;" $C13)" = 2 ] || { echo "mbedTLS patch: unexpected ssl_tls13_client.c"; exit 1; }
sed -i "s/\*hash_alg = PSA_ALG_SHA_256;/*hash_alg = vp_external_psk_hash;/" $C13
sed -i "0,/^#include \"common.h\"/s//#include \"common.h\"\n#include \"psa\/crypto.h\"\npsa_algorithm_t vp_external_psk_hash = PSA_ALG_SHA_256;/" $C13
grep -q "^psa_algorithm_t vp_external_psk_hash" $C13 || { echo "mbedTLS patch: not applied"; exit 1; }
sum=$( (sha256sum "$TARBALL" | cut -d" " -f1; cat $CFG; echo "patch: external psk hash v1") | md5sum | cut -d" " -f1)
[ "$(cat $CACHE/config.md5 2>/dev/null)" = "$sum" ] || rm -f $CACHE/libmbedtls.a
if [ ! -s $CACHE/libmbedtls.a ]; then
    # The library only; no programs or tests. -std=gnu99 for the Linaro 4.7 compiler.
    make -C $M/library -j"$(nproc)" CC=${T}gcc AR=${T}ar \
        CFLAGS="-O2 -std=gnu99 -fPIC -I$M/include -D_GNU_SOURCE" static >$CACHE/build.log 2>&1 ||
        { tail -40 $CACHE/build.log; exit 1; }
    cp $M/library/libmbedtls.a $M/library/libmbedx509.a $M/library/libmbedcrypto.a $CACHE/
    echo $sum > $CACHE/config.md5
fi
# VP_SPEED_LOCK=0 in the environment (passed into the image by common.sh and build_video_player.sh) leaves out the
# speed lock: no video while the car moves (vp_player.c, "speed lock"). On by default; the radio has no switch for it.
case ${VP_SPEED_LOCK:-1} in 0|1) ;; *) echo "VP_SPEED_LOCK must be 0 or 1"; exit 1 ;; esac
echo "vp-player: speed lock ${VP_SPEED_LOCK:-1}"
# A local build may add its own commands from /p/private/src/vp_extra.c (git-ignored; not part of this repository).
EXTRA=()
[ -f /p/private/src/vp_extra.c ] && { EXTRA=(-DVP_EXTRA='"/p/private/src/vp_extra.c"'); echo "vp-player: private extras on"; }
${T}gcc -O2 -std=gnu99 -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE -DVP_SPEED_LOCK=${VP_SPEED_LOCK:-1} ${EXTRA[@]+"${EXTRA[@]}"} -I$M/include -o "$OUT" \
    /p/src/video-player/vp_player.c $CACHE/libmbedtls.a $CACHE/libmbedx509.a $CACHE/libmbedcrypto.a -ldl -lpthread -lrt -lm
${T}strip "$OUT"
# The radio has glibc 2.15 (rootfs/lib/libc-2.15.so); anything newer would not load.
n=$(${T}objdump -T "$OUT" | grep -cE "GLIBC_2\.(1[6-9]|[2-9][0-9])" || true)
[ "$n" = 0 ] || { echo "vp-player needs symbols newer than glibc 2.15:"; ${T}objdump -T "$OUT" | grep -E "GLIBC_2\.(1[6-9]|[2-9][0-9])"; exit 1; }
