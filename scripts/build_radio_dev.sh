#!/bin/bash
# Builds only libwcp-radio.so and the emulator's libwcp-fake-tuner.so into out/radio-dev, with the radio's Linaro
# compiler and the flags of build_kernel.sh, for emulator/radio-test.sh. Needs the kernel image and work volume of
# an earlier ./build.sh. Seconds instead of a quick-build; the image itself comes from build.sh or quick-build.sh.
. "$(dirname "$0")/common.sh"
mkdir -p "$ROOT/out/radio-dev"
docker run --rm --platform linux/amd64 -v "$ROOT":/p:ro -v "$ROOT/out/radio-dev":/o -v "$WORK_VOLUME":/w rcd330-wcp-kernel \
    bash /p/scripts/build_radio_libs.sh /w/kernel/toolchain/bin/arm-linux-gnueabihf- /o fake-tuner
echo "out/radio-dev: libwcp-radio.so libwcp-fake-tuner.so"
