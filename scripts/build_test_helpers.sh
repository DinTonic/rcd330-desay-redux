#!/bin/bash
# Runs in the kernel image. Builds helpers used only by the emulator test.
set -euo pipefail
mkdir -p /w/stage/test
/w/kernel/toolchain/bin/arm-linux-gnueabihf-gcc -shared -fPIC -O2 -Wall -Wextra -o /w/stage/test/fake-mfi.so /p/tests/fake_mfi.c
# Emulator only (emulator/radio-test.sh): stands in for the tuner and RDS. Never part of the payload.
T=/w/kernel/toolchain/bin/arm-linux-gnueabihf-; F=$(mktemp -d)
bash /p/scripts/build_radio_libs.sh "$T" "$F" fake-tuner && mv "$F/libwcp-fake-tuner.so" /w/stage/test/ && rm -rf "$F"
