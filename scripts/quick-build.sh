#!/bin/bash
# Rebuilds only our own code (src/) and repackages the candidate image, reusing the kernel tree, toolchain,
# downloads and unpacked firmware that a full ./build.sh left in the work volume. Use ./build.sh after changing
# kernel/, config/pins.env or the firmware, or if the work volume was removed.
# usage: FIRMWARE=/path/to.bin scripts/quick-build.sh   (FIRMWARE as for ./build.sh)
. "$(dirname "$0")/common.sh"
[ -f "$FIRMWARE" ] || { echo "Put the SW0317 .bin and .bin.md5 in firmware/ or set FIRMWARE=/path/to.bin" >&2; exit 2; }
FW=/fw/$(basename "$FIRMWARE")
docker image inspect rcd330-wcp-tools rcd330-wcp-kernel >/dev/null 2>&1 &&
in_tools test -f /w/fw/svp.bin -a -f /w/dl/carplayd.tar.gz -a -d /w/stage/modules &&
in_kernel test -x /w/kernel/toolchain/bin/arm-linux-gnueabihf-gcc ||
    { echo "No cached full build in volume $WORK_VOLUME: run ./build.sh first" >&2; exit 2; }
# The preload libraries: built with the radio's Linaro compiler, as in build_kernel.sh.
in_kernel bash -c 'set -euo pipefail; T=/w/kernel/toolchain/bin/arm-linux-gnueabihf-
for l in carplay appconnect; do
    ${T}gcc -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -o /w/stage/libwcp-$l.so \
        /p/src/libwcp-$l/wcp_${l}.c -ldl -lpthread -lrt
    ${T}strip --strip-unneeded /w/stage/libwcp-$l.so
done
bash /p/scripts/build_radio_libs.sh "$T" /w/stage
bash /p/scripts/build_cpnav.sh "$T" /w/stage
echo "libraries rebuilt"'
in_tools bash /p/scripts/fetch_sources.sh   # only what is missing (mbedTLS, after an older full build)
in_kernel bash /p/scripts/build_vp_player.sh /w/kernel/toolchain/bin/arm-linux-gnueabihf- /w/dl/mbedtls.tar.bz2 /w/mbedtls /w/stage/bin/vp-player
in_kernel bash /p/scripts/build_mirror.sh /w/kernel/toolchain/bin/arm-linux-gnueabihf- /w/dl /w/mirror /w/stage/bin/wcp-mirror
in_kernel bash /p/scripts/build_test_helpers.sh
in_tools bash /p/scripts/build_userspace.sh
build_radio_bin   # only with WCP_RADIO_BIN=1 (docs/radio-mcu.md)
in_tools python3 -I /p/scripts/package.py "$FW" /w/fw/svp.bin /w/stage /out
in_tools python3 -I /p/tests/test_package.py "$FW" /out
# wcp-init and the wrapper with stubbed hardware, as in ./build.sh.
in_tools sh /p/tests/test_wcp_init_replug.sh /p
# The ipodservice wrapper: when the stock service runs plain, and when with libwcp-cpnav.so (a few seconds).
in_tools sh /p/tests/test_ipodservice.sh /p
