#!/bin/bash
# Builds vp-player (src/video-player), the preload (with the video receiver) and wcp-mirror (src/mirror,
# docs/mirroring.md) into out/video-player/, for SSH tests
# before an image is flashed (docs/carplay-video.md). The image builds the same two in
# scripts/build_kernel.sh. Needs the toolchain a full ./build.sh left in the work volume; mbedTLS comes from
# scripts/fetch_sources.sh (pinned in config/pins.env, SHA-256 in config/hashes.env).
set -euo pipefail
. "$(dirname "$0")/common.sh"
O="$ROOT/out/video-player"
mkdir -p "$O"
in_tools bash /p/scripts/fetch_sources.sh
docker run --rm --platform linux/amd64 -e VP_SPEED_LOCK -v "$ROOT":/p:ro -v "$O":/o -v "$WORK_VOLUME":/w rcd330-wcp-kernel bash -c '
    set -euo pipefail
    T=/w/kernel/toolchain/bin/arm-linux-gnueabihf-
    bash /p/scripts/build_vp_player.sh $T /w/dl/mbedtls.tar.bz2 /w/mbedtls /o/vp-player
    bash /p/scripts/build_mirror.sh $T /w/dl /w/mirror /o/wcp-mirror
    ${T}gcc -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -o /o/libwcp-carplay.so \
        /p/src/libwcp-carplay/wcp_carplay.c -ldl -lpthread -lrt
    ${T}strip --strip-unneeded /o/libwcp-carplay.so
    n=$(${T}objdump -T /o/libwcp-carplay.so | grep -cE "GLIBC_2\.(1[6-9]|[2-9][0-9])" || true)
    [ "$n" = 0 ] || { echo "libwcp-carplay.so needs symbols newer than glibc 2.15"; exit 1; }
'
rm -rf "$O/dl" "$O/mbedtls"   # from before the download was pinned with the others
ls -la "$O/vp-player" "$O/libwcp-carplay.so" "$O/wcp-mirror"
