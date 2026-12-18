#!/bin/bash
# ARM tests: the CarPlay preload's video stream trampolines (src/libwcp-carplay/screen_stream.c), a few ARM instructions
# each, built with the image's own toolchain (the work volume a full ./build.sh left) as ARM and as Thumb code, static,
# and run under QEMU in an armv7 container. Every argument, the caller's registers and the return value must pass
# through unchanged. Needs Docker.
# usage: tests/c/run-arm.sh
set -euo pipefail
. "$(dirname "$0")/../../scripts/common.sh"
OUT=$(mktemp -d "$ROOT/out/arm-test.XXXXXX")
trap 'rm -rf "$OUT"' EXIT
docker run --rm --platform linux/amd64 -v "$ROOT":/p:ro -v "$OUT":/o -v "$WORK_VOLUME":/w rcd330-wcp-kernel bash -c '
    set -euo pipefail; T=/w/kernel/toolchain/bin/arm-linux-gnueabihf-
    for m in arm thumb; do
        ${T}gcc -std=gnu99 -O2 -Wall -Wextra -Werror -m$m -static -o /o/test_screen_stream.$m /p/tests/c/test_screen_stream.c -ldl 2>&1 |
            grep -v "statically linked applications requires at runtime" || true
        test -x /o/test_screen_stream.$m
    done'
for m in arm thumb; do
    docker run --rm --platform linux/arm/v7 -v "$OUT":/o:ro debian:bookworm /o/test_screen_stream.$m
done
