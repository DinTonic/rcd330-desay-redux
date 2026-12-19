#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs the radio MCU tests (tests/radio-bin, docs/radio-mcu.md). Needs python3 with unicorn and capstone, and clang for
# the --rebuild and RDS checks: the rcd330-mcu image has them (docker/mcu.Dockerfile; scripts/test_mcu.sh runs this
# script in it).
# usage: tests/radio-bin/run.sh [--quick]
#   The stock SW0317 radio.bin: $RADIO_BIN; or $FIRMWARE, the stock SW0317 update (its radio.bin is taken out of it,
#   and test_radio_bin.py checks the container too); else firmware/extracted/radio.bin (scripts/unpack_firmware.sh).
#   $RADIO_BIN_MQB: the MQB SW0394 radio.bin, optional.
#   --quick: the static checks only (about a minute). Without it the emulator suites run too, side by side (about
#   10 minutes on a laptop).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
quick=
case ${1:-} in --quick) quick=--quick ;; "") ;; *) sed -n 3,11p "$0"; exit 2 ;; esac
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if [ -z "${RADIO_BIN:-}" ] && [ -n "${FIRMWARE:-}" ]; then
    RADIO_BIN=$tmp/radio.bin
    python3 -I "$root/tools/radio-bin/radio_bin.py" check-update "$FIRMWARE" --platform pq --out "$RADIO_BIN" >/dev/null ||
        { echo "the radio.bin in $FIRMWARE does not pass radio_bin.py check-update" >&2; exit 1; }
fi
RADIO_BIN=${RADIO_BIN:-$root/firmware/extracted/radio.bin}
export RADIO_BIN
[ -f "$RADIO_BIN" ] || { echo "no stock SW0317 radio.bin: set RADIO_BIN or FIRMWARE, or run scripts/unpack_firmware.sh" >&2; exit 2; }

failed=
result() {  # name, exit status, log
    tail -n 1 "$3" | grep -q "passed, 0 failed" && [ "$2" = 0 ] && echo "PASS  $1: $(tail -n 1 "$3")" && return
    echo "FAIL  $1: $(tail -n 1 "$3")"
    failed="$failed $1"
}
# The quick ones, one after the other.
for t in test_radio_bin test_ext_build test_update_sink; do
    rc=0
    python3 -I "$here/$t.py" > "$tmp/$t.log" 2>&1 || rc=$?
    cat "$tmp/$t.log"
    result "$t" "$rc" "$tmp/$t.log"
done
if [ -n "$quick" ]; then
    slow="test_safe_boot test_patch_lint"
else
    slow="test_safe_boot test_patch_lint test_audiosd test_bridge"
fi
# The emulator suites side by side: each one is a single busy process.
pids=
for t in $slow; do
    python3 -I "$here/$t.py" $quick > "$tmp/$t.log" 2>&1 &
    pids="$pids $!"
done
for t in $slow; do
    pid=${pids# }; pid=${pid%% *}; pids=${pids# }; pids=${pids#"$pid"}
    rc=0
    wait "$pid" || rc=$?
    cat "$tmp/$t.log"
    result "$t" "$rc" "$tmp/$t.log"
done
echo
if [ -n "$failed" ]; then
    echo "RESULT FAIL:$failed"
    exit 1
fi
echo "RESULT PASS${quick:+ (quick)}"
