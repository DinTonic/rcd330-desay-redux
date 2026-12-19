#!/bin/bash
# Runs in the kernel image. usage: build_cpnav.sh CROSS_PREFIX OUT_DIR
# libwcp-cpnav.so (src/libwcp-cpnav): wired CarPlay's route guidance and now playing for the car's cluster, preloaded
# into the stock ipodservice by the /svp/bin/ipodservice wrapper (src/boot/ipodservice). Built with the radio's Linaro
# compiler, as the other preload libraries; it exports only its four hooks on libiAP2's PLT calls.
set -euo pipefail
T=$1; O=$2
${T}gcc -std=gnu99 -shared -fPIC -O2 -Wall -Wextra -fvisibility=hidden -Wl,-soname,libwcp-cpnav.so \
    -o "$O/libwcp-cpnav.so" /p/src/libwcp-cpnav/wcp_cpnav.c -ldl -lpthread
${T}strip --strip-unneeded "$O/libwcp-cpnav.so"
want=$(printf '%s\n' Accessory_CancelIdentificationMessage iAP2_OptionCpy link_Close link_PutPacketInSequence)
have=$(${T}nm -D --defined-only "$O/libwcp-cpnav.so" | awk '$2 == "T" && $3 != "_init" && $3 != "_fini" {print $3}' | sort)
[ "$have" = "$want" ] || { echo "libwcp-cpnav.so exports $(echo $have), not $(echo $want)" >&2; exit 1; }
