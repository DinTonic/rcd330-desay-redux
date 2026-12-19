#!/bin/bash
# Native tests, built for this machine: the App-Connect preload's Phones screen model (src/libwcp-appconnect/ps_model.c)
# against wcpd's ui-state samples (src/wcp/fixtures/ui-state) and its texts' layout with long translations, and the
# CarPlay preload's realtime audio (rt_audio.c),
# load line (sysload.c), card settings (card_conf.c) and video stream state (screen_stream.c).
# No Docker, no emulator: neither has Kanzi or AirPlay in it.
# usage: tests/c/run.sh   (CC chooses the compiler, cc by default)
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
CC=${CC:-cc}
# A Mac's Command Line Tools can carry a newer SDK than their linker reads ("unknown architecture" in libSystem.tbd):
# then the newest SDK a trivial program links with.
echo 'int main(void) { return 0; }' > "$OUT/t.c"
if [ "$(uname)" = Darwin ] && [ -z "${SDKROOT:-}" ] && ! $CC -o "$OUT/t" "$OUT/t.c" 2>/dev/null; then
    for sdk in $(ls -d /Library/Developer/CommandLineTools/SDKs/MacOSX*.*.sdk 2>/dev/null | sort -rV); do
        if SDKROOT=$sdk $CC -o "$OUT/t" "$OUT/t.c" 2>/dev/null; then export SDKROOT=$sdk; echo "(SDK $sdk)"; break; fi
    done
fi
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -I"$ROOT/src/libwcp-appconnect" \
    -o "$OUT/test_ps_model" "$ROOT/tests/c/test_ps_model.c" "$ROOT/src/libwcp-appconnect/ps_model.c"
"$OUT/test_ps_model" "$ROOT/src/wcp/fixtures/ui-state"
# The screen's texts: translations by key, and long ones wrapped, made smaller and cut to their boxes.
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -I"$ROOT/src/libwcp-appconnect" \
    -o "$OUT/test_ps_text" "$ROOT/tests/c/test_ps_text.c" "$ROOT/src/libwcp-appconnect/ps_model.c"
"$OUT/test_ps_text"
# The CarPlay preload's realtime audio buffer and counts (src/libwcp-carplay/rt_audio.c), against a stand-in context.
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -I"$ROOT/src/libwcp-carplay" \
    -o "$OUT/test_rt_audio" "$ROOT/tests/c/test_rt_audio.c" "$ROOT/src/libwcp-carplay/rt_audio.c" -lpthread
"$OUT/test_rt_audio"
# The CarPlay preload's prompt stream: its buffer, the feeder's sleep and its counts (prompt_audio.c); its hooks run
# against a stand-in PulseAudio in tests/c/run-hooks.sh (Linux).
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -I"$ROOT/src/libwcp-carplay" \
    -o "$OUT/test_prompt_audio" "$ROOT/tests/c/test_prompt_audio.c" "$ROOT/src/libwcp-carplay/prompt_audio.c" -lpthread
"$OUT/test_prompt_audio"
# The CarPlay preload's load line (sysload.c, against a made-up /proc), its settings from a card (card_conf.c), and the
# video stream's state from its counts (screen_stream.c; its ARM trampolines run in tests/c/run-arm.sh).
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -I"$ROOT/src/libwcp-carplay" \
    -o "$OUT/test_sysload" "$ROOT/tests/c/test_sysload.c" "$ROOT/src/libwcp-carplay/sysload.c"
"$OUT/test_sysload"
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -I"$ROOT/src/libwcp-carplay" \
    -o "$OUT/test_card_conf" "$ROOT/tests/c/test_card_conf.c" "$ROOT/src/libwcp-carplay/card_conf.c"
"$OUT/test_card_conf"
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -o "$OUT/test_screen_stream" "$ROOT/tests/c/test_screen_stream.c" \
    $( [ "$(uname)" = Darwin ] || echo -ldl )
"$OUT/test_screen_stream"
# The radio app's RDS text line: the file it reads, what it shows, and its switch (src/libwcp-radio/rds_line.h).
$CC -std=gnu99 -Wall -Wextra -Werror -O1 -g -I"$ROOT/src/libwcp-radio" \
    -o "$OUT/test_rds_line" "$ROOT/tests/c/test_rds_line.c"
"$OUT/test_rds_line"
