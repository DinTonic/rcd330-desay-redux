#!/bin/bash
# The CarPlay preload's prompt hooks (src/libwcp-carplay/prompt_hooks.c) as a real preload, against a stand-in
# PulseAudio that plays in real time (tests/c/hooks/fake_pulse.c) and a stand-in for libcarplayserver's prompt thread
# (tests/c/hooks/feeder.c: 5 ms written, usleep(4800), with 0.4 ms of work a round as a loaded core adds).
# Linux only (LD_PRELOAD). From a Mac:
#   docker run --rm --platform linux/arm64 -v "$PWD":/w debian:bookworm bash -c \
#       'apt-get -qq update && apt-get -qq install -y gcc >/dev/null && bash /w/tests/c/run-hooks.sh'
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
H=$ROOT/tests/c/hooks
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
CC=${CC:-cc}
F=(-std=gnu99 -Wall -Wextra -Werror -O1)
$CC "${F[@]}" -fPIC -shared -Wl,-soname,libpulse-simple.so.0 -o "$OUT/libpulse-simple.so.0" "$H/fake_pulse.c" -lpthread || exit 1
$CC "${F[@]}" -o "$OUT/feeder" "$H/feeder.c" "$OUT/libpulse-simple.so.0" -Wl,-rpath,"$OUT" -lpthread || exit 1
$CC "${F[@]}" -fPIC -shared -I"$ROOT/src/libwcp-carplay" -o "$OUT/testlib.so" "$H/testlib.c" -ldl -lpthread || exit 1

checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
dry() { sed -n 's/^feeder: .*ran dry \([0-9]*\) times$/\1/p' "$1"; }

echo "== stock (no hooks)"
"$OUT/feeder" 400 400 > "$OUT/stock.txt"; cat "$OUT/stock.txt"
check "the stock prompt thread runs dry under load" '[ "$(dry "$OUT/stock.txt")" -ge 2 ]'

echo "== wireless, WCP_PROMPT_BUFFER_MS unset (100 ms)"
LD_PRELOAD=$OUT/testlib.so TEST_WIRELESS=1 "$OUT/feeder" 400 400 > "$OUT/fix.txt"; cat "$OUT/fix.txt"
check "never runs dry (only at the drain that ends it)" '[ "$(dry "$OUT/fix.txt")" = 1 ]'
check "the server got a 100 ms buffer" 'grep -q "server buffer 100 ms" "$OUT/fix.txt"'
check "logged with its counts (the drain's own end not counted)" 'grep -q "prompt audio sv-as-carplay-prompt (wireless, 100 ms buffer, 48000 Hz 1 ch) ended after .*ran dry 0 times, 0 writes failed" "$OUT/fix.txt"'
check "about real time, writes waiting for room" 'grep -Eq "of audio written \((9[5-9]|10[0-9])%\), ([5-9][0-9])% of writes waited" "$OUT/fix.txt"'
check "another thread's usleep(4800) unchanged" 'grep -Eq "shortest usleep\(4800\) (4\.[89]|[5-9]\.)" "$OUT/fix.txt"'
check "the radio's pause logged, and passed on" 'grep -q "the radio pauses CarPlay audio type 6 (prompts and alerts), 1" "$OUT/fix.txt" && grep -q "pauses reached the library 1" "$OUT/fix.txt"'

echo "== wireless, WCP_PROMPT_BUFFER_MS=0 (stock, counted)"
LD_PRELOAD=$OUT/testlib.so TEST_WIRELESS=1 WCP_PROMPT_BUFFER_MS=0 "$OUT/feeder" 400 400 > "$OUT/zero.txt"; cat "$OUT/zero.txt"
n=$(dry "$OUT/zero.txt")
check "runs dry as stock" '[ "$n" -ge 1 ] && grep -q "server buffer 20 ms" "$OUT/zero.txt"'
check "the hook counted the same, less the drain's end" 'grep -q "(wireless, stock 20 ms buffer, 48000 Hz 1 ch) ended after .*ran dry $((n - 1)) times" "$OUT/zero.txt"'
check "slower than real time" 'grep -Eq "of audio written \(([0-9]|[1-8][0-9]|9[0-7])%\)" "$OUT/zero.txt"'

echo "== wired (the same fix)"
LD_PRELOAD=$OUT/testlib.so TEST_WIRELESS=0 "$OUT/feeder" 400 400 > "$OUT/wired.txt"; cat "$OUT/wired.txt"
check "wired gets the 100 ms buffer too, and never runs dry" 'grep -q "server buffer 100 ms" "$OUT/wired.txt" && grep -q "(wired, 100 ms buffer, 48000 Hz 1 ch) ended after .*ran dry 0 times" "$OUT/wired.txt"'

echo "== an idle core (no work a round)"
"$OUT/feeder" 400 0 > "$OUT/idle.txt"; cat "$OUT/idle.txt"
LD_PRELOAD=$OUT/testlib.so TEST_WIRELESS=1 "$OUT/feeder" 400 0 > "$OUT/idlefix.txt"; cat "$OUT/idlefix.txt"
check "with the hooks, never dry on an idle core either" '[ "$(dry "$OUT/idlefix.txt")" = 1 ] && grep -q "ran dry 0 times" "$OUT/idlefix.txt"'

echo "run-hooks: $checks checks, $fails failed"
[ "$fails" = 0 ]
