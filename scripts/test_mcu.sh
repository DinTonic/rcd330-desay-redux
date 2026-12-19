#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs the radio MCU tests (tests/radio-bin/run.sh) in the rcd330-mcu image, with the radio.bin of your SW0317 update.
# usage: scripts/test_mcu.sh [--quick]     (FIRMWARE as for ./build.sh; --quick: about a minute, else about 10)
. "$(dirname "$0")/common.sh"
[ -f "$FIRMWARE" ] || { echo "Put the SW0317 .bin and .bin.md5 in firmware/ or set FIRMWARE=/path/to.bin" >&2; exit 2; }
docker build -q -t rcd330-mcu -f "$ROOT/docker/mcu.Dockerfile" "$ROOT/docker" >/dev/null
in_mcu env FIRMWARE="/fw/$(basename "$FIRMWARE")" sh /p/tests/radio-bin/run.sh "$@"
