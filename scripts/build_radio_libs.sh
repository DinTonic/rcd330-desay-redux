#!/bin/bash
# Runs in the kernel image. usage: build_radio_libs.sh CROSS_PREFIX OUT_DIR [fake-tuner]
# libwcp-radio.so is loaded by the radio program itself, not by LD_PRELOAD: wcp-init writes its path over the program's
# first needed library, libGeneralCtrls-kanzi.so (docs/radio-stations.md), so it must load that library in turn. It is linked
# against a stub that has only that soname. With "fake-tuner", libwcp-fake-tuner.so too (emulator only, never in the
# image): the emulator's radio has libtuner.so.1.0.0 replaced by it the same way, so it needs libtuner in turn.
set -euo pipefail
T=$1; O=$2; S=$(mktemp -d)
stub() { echo 'void wcp_stub(void) {}' > "$S/s.c"; ${T}gcc -shared -fPIC -Wl,-soname,"$1" -o "$S/$1" "$S/s.c"; }
stub libGeneralCtrls-kanzi.so
${T}gcc -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -o "$O/libwcp-radio.so" /p/src/libwcp-radio/wcp_radio.c \
    -L"$S" -Wl,--no-as-needed -l:libGeneralCtrls-kanzi.so -Wl,--as-needed -ldl -lpthread -lrt
${T}strip --strip-unneeded "$O/libwcp-radio.so"
# libwcp-info.so, the Settings app's System information row, is loaded the same way (in place of the same library).
${T}gcc -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -o "$O/libwcp-info.so" /p/src/libwcp-info/wcp_info.c \
    -L"$S" -Wl,--no-as-needed -l:libGeneralCtrls-kanzi.so -Wl,--as-needed
${T}strip --strip-unneeded "$O/libwcp-info.so"
if [ "${3:-}" = fake-tuner ]; then
    stub libtuner.so.1.0.0
    mkdir -p "$O"
    ${T}gcc -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -o "$O/libwcp-fake-tuner.so" /p/tests/fake-tuner/fake_tuner.c \
        -L"$S" -Wl,--no-as-needed -l:libtuner.so.1.0.0 -Wl,--as-needed -ldl -lpthread
fi
rm -rf "$S"
