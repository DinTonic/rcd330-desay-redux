#!/bin/bash
# Rebuilds the candidate image from a user-supplied SW0317 firmware. It never touches a radio or SD card.
. "$(dirname "$0")/scripts/common.sh"
[ -f "$FIRMWARE" ] || { echo "Put the SW0317 .bin and .bin.md5 in firmware/ or set FIRMWARE=/path/to.bin" >&2; exit 2; }
docker build -q -t rcd330-wcp-tools -f "$ROOT/docker/tools.Dockerfile" "$ROOT/docker" >/dev/null
docker build -q --platform linux/amd64 -t rcd330-wcp-kernel -f "$ROOT/docker/kernel.Dockerfile" "$ROOT/docker" >/dev/null
in_tools bash /p/scripts/fetch_sources.sh
in_tools python3 -I /p/scripts/extract_firmware.py "/fw/$(basename "$FIRMWARE")" /w/fw
in_tools python3 -I /p/tools/recover_symvers.py /w/fw/kernel.decompressed /w/fw/rootfs /w/fw/module-import-crcs.json /w/fw/radio.symvers
in_kernel bash /p/scripts/build_kernel.sh
in_kernel bash /p/scripts/build_test_helpers.sh
in_tools python3 -I /p/tools/check-imports.py /w/fw/radio.symvers /w/kernel/wcp /w/kernel/drv
in_tools bash /p/scripts/build_userspace.sh
build_radio_bin   # only with WCP_RADIO_BIN=1 (docs/radio-mcu.md)
in_tools python3 -I /p/scripts/package.py "/fw/$(basename "$FIRMWARE")" /w/fw/svp.bin /w/stage /out
in_tools python3 -I /p/tests/test_package.py "/fw/$(basename "$FIRMWARE")" /out
# wcp-init and the wrapper with stubbed hardware: plug-in, standby, restarts, settings order (about 2 minutes).
in_tools sh /p/tests/test_wcp_init_replug.sh /p
# The ipodservice wrapper: when the stock service runs plain, and when with libwcp-cpnav.so (a few seconds).
in_tools sh /p/tests/test_ipodservice.sh /p
