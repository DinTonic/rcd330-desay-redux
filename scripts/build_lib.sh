#!/bin/bash
# Rebuilds one preload library straight into out/payload/wcp, for the emulator scripts (emulator/appconnect-test.sh,
# emulator/info-test.sh): seconds instead of a full scripts/quick-build.sh. Not an image: run quick-build.sh before
# flashing. Needs the toolchain a full ./build.sh left in the work volume.
# usage: scripts/build_lib.sh appconnect|carplay|cpnav|info|radio [res]   (res: also redraw the pop-up art in res/)
. "$(dirname "$0")/common.sh"
L=${1:-}
case $L in appconnect|carplay|cpnav|info|radio) ;; *) sed -n 2,5p "$0"; exit 2 ;; esac
mkdir -p "$ROOT/out/payload/wcp/res"
docker run --rm --platform linux/amd64 -v "$ROOT":/p:ro -v "$ROOT/out/payload/wcp":/o -v "$WORK_VOLUME":/w rcd330-wcp-kernel \
    bash -c 'set -euo pipefail; T=/w/kernel/toolchain/bin/arm-linux-gnueabihf-; L='"$L"'
    F="-shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter"
    case $L in
    appconnect|carplay) ${T}gcc $F -o /o/libwcp-$L.so /p/src/libwcp-$L/wcp_$L.c -ldl -lpthread -lrt ;;
    radio|info) # loaded in place of libGeneralCtrls-kanzi.so, so linked against a stub with that soname (build_radio_libs.sh)
        S=$(mktemp -d); echo "void wcp_stub(void) {}" > $S/s.c
        ${T}gcc -shared -fPIC -Wl,-soname,libGeneralCtrls-kanzi.so -o $S/libGeneralCtrls-kanzi.so $S/s.c
        X=""; [ $L = radio ] && X="-ldl -lpthread -lrt"
        ${T}gcc $F -o /o/libwcp-$L.so /p/src/libwcp-$L/wcp_$L.c -L$S -Wl,--no-as-needed -l:libGeneralCtrls-kanzi.so -Wl,--as-needed $X ;;
    cpnav) bash /p/scripts/build_cpnav.sh $T /o ;; # the ipodservice preload (its own flags and export check)
    esac
    ${T}strip --strip-unneeded /o/libwcp-$L.so'
[ "${2:-}" = res ] && python3 -I "$ROOT/tools/popup_art.py" "$ROOT/out/payload/wcp/res" &&
    python3 -I "$ROOT/tools/phones_art.py" "$ROOT/out/payload/wcp/res"
echo "out/payload/wcp/libwcp-$L.so"
