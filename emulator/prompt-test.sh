#!/bin/bash
# The CarPlay preload's prompt hooks (src/libwcp-carplay/prompt_hooks.c) against the radio's own PulseAudio 5.0 and
# libpulse-simple, in the Docker emulator (emulator/start.sh first): the firmware's pulseaudio with a null sink that
# plays in real time; the stand-in for libcarplayserver's prompt thread (tests/c/hooks/feeder.c: 5 ms written,
# usleep(4800), 0.4 ms of work a round) built with the radio's compiler and linked to the radio's libpulse-simple;
# the hooks as a preload (tests/c/hooks/testlib.c). Checks that PulseAudio takes the larger buffer, that its
# pa_simple_write paces the thread, and that its underflows reach the hook's counts through the real pa_simple.
# The emulator is left as it was.
set -uo pipefail
. "$(dirname "$0")/../scripts/common.sh"
C=${EMU_CONTAINER:-rcd330-emu}; B=/home/ubuntu/mib2emu; S=$B/sysroot; T=/tmp/prompt-test
FW=$ROOT/firmware/extracted/rootfs
x() { docker exec -i "$C" bash -c "$1"; }
x true 2>/dev/null || { echo "start the emulator first: emulator/start.sh"; exit 2; }
[ -x "$FW/usr/bin/pulseaudio" ] || { echo "no unpacked firmware in $FW"; exit 2; }
OUT=$(mktemp -d "$ROOT/out/prompt-test.XXXXXX")
cleanup() { x "pkill -f '[p]rompt-test/pulseaudio'; pkill -f '[.]/pulseaudio -n'; rm -rf $S$T"; rm -rf "$OUT"; }
trap cleanup EXIT
docker run --rm --platform linux/amd64 -v "$ROOT":/p:ro -v "$OUT":/o -v "$WORK_VOLUME":/w rcd330-wcp-kernel bash -c '
    set -e; T=/w/kernel/toolchain/bin/arm-linux-gnueabihf-
    ${T}gcc -std=gnu99 -O2 -Wall -Wextra -Werror -shared -fPIC -I/p/src/libwcp-carplay -o /o/testlib.so \
        /p/tests/c/hooks/testlib.c -ldl -lpthread -lrt
    ${T}gcc -std=gnu99 -O2 -Wall -Wextra -Werror -o /o/feeder /p/tests/c/hooks/feeder.c \
        /p/firmware/extracted/rootfs/usr/lib/libpulse-simple.so.0.1.0 -Wl,--allow-shlib-undefined -Wl,-rpath-link,/p/firmware/extracted/rootfs/usr/lib -lpthread -lrt' || exit 1
mkdir -p "$OUT/modules"
cp "$FW/usr/bin/pulseaudio" "$ROOT/emulator/prompt-guest.sh" "$OUT/"
cp "$FW"/usr/lib/pulse-5.0/modules/*.so "$OUT/modules/"
x "rm -rf $S$T && mkdir -p $S$T"
COPYFILE_DISABLE=1 tar -C "$OUT" -cf - . | x "tar -C $S$T --no-same-owner -xf - 2>/dev/null"
g() { x "$B/scripts/chroot.sh bash $T/prompt-guest.sh $*"; }

checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
g start
for _ in $(seq 20); do x "test -S $S$T/pa.sock" && break; sleep 1; done
check "the radio's PulseAudio runs with a null sink" 'x "test -S $S$T/pa.sock"' || { x "tail -20 $S$T/pa.log"; exit 1; }

echo "== stock (counted: WCP_PROMPT_BUFFER_MS=0)"
g run LD_PRELOAD=$T/testlib.so TEST_WIRELESS=1 WCP_PROMPT_BUFFER_MS=0 > "$OUT/stock.txt" 2>&1; cat "$OUT/stock.txt"
check "the real pa_simple's stream takes the underflow callback" '! grep -q "running dry not counted" "$OUT/stock.txt" && grep -q "stock 20 ms buffer" "$OUT/stock.txt"'
check "the stock prompt thread runs dry under load" 'grep -Eq "ran dry [1-9][0-9]* times" "$OUT/stock.txt"'

echo "== wireless, WCP_PROMPT_BUFFER_MS unset (100 ms)"
g run LD_PRELOAD=$T/testlib.so TEST_WIRELESS=1 > "$OUT/fix.txt" 2>&1; cat "$OUT/fix.txt"
check "PulseAudio takes the 100 ms buffer" 'grep -q "(wireless, 100 ms buffer, 48000 Hz 1 ch) ended after" "$OUT/fix.txt" && ! grep -q "refused" "$OUT/fix.txt"'
# Fed every 2 ms, the thread would write its 2 s in about 1 s if nothing held it: PulseAudio's full buffer does. Real
# PulseAudio frees room a minreq at a time, so fewer writes wait than with the stand-in server (tests/c/run-hooks.sh).
check "pa_simple_write paces the thread: 400 rounds take real time" 'grep -Eq "^feeder: 400 rounds in (1\.[89]|2\.)" "$OUT/fix.txt" && grep -Eq " [1-9][0-9]?% of writes waited" "$OUT/fix.txt"'
check "about real time" 'grep -Eq "of audio written \((9[5-9]|10[0-9])%\)" "$OUT/fix.txt"'
check "never runs dry once playing (the drain that ends it not counted)" 'grep -q "ran dry 0 times" "$OUT/fix.txt"'

echo "== wired, WCP_PROMPT_BUFFER_MS unset (the same fix)"
g run LD_PRELOAD=$T/testlib.so TEST_WIRELESS=0 > "$OUT/wired.txt" 2>&1; cat "$OUT/wired.txt"
check "wired: 100 ms, never runs dry" 'grep -q "(wired, 100 ms buffer, 48000 Hz 1 ch) ended after .*ran dry 0 times" "$OUT/wired.txt"'
x "grep -i -E 'underrun|underflow|error' $S$T/pa.log | tail -5" | cut -c1-160
echo "prompt-test: $checks checks, $fails failed"
[ "$fails" = 0 ]
