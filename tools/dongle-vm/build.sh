#!/bin/bash
# Builds out/dongle-vm/: a small ARMv7 Linux that boots in QEMU on the Mac, for testing a USB device passed
# through from the Mac. Debian's armmp kernel (Alpine's ARMv7 kernel lacks the PCI host driver that QEMU's USB
# controller needs) with an Alpine userland. No radio firmware is used or included.
#
# usage: tools/dongle-vm/build.sh [--wifi]
#   --wifi  also build the RTL8821CU Wi-Fi driver (morrownr, pinned in config/pins.env) for the VM's kernel,
#           with Realtek's factory test mode on, for run.sh --efuse. Compiles under ARM emulation: slow.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/out/dongle-vm
wifi=
case ${1:-} in --wifi) wifi=1 ;; '') ;; *) echo "unknown option $1"; exit 2 ;; esac
. "$ROOT/config/pins.env"
mkdir -p "$OUT"
# The kernel is whatever Debian ships today, so a driver from an earlier build may not match it.
rm -rf "$OUT/kernel" "$OUT/8821cu.ko"
docker run --rm --platform linux/arm/v7 -v "$OUT":/out -e WIFI="$wifi" \
    -e DRV_URL="$MORROWNR_8821CU_URL" -e DRV_COMMIT="$MORROWNR_8821CU_COMMIT" debian:bookworm-slim sh -c '
    set -e; apt-get update -qq >/dev/null; cd /tmp
    pkg=$(apt-cache depends linux-image-armmp | sed -n "s/.*Depends: \(linux-image-[0-9][^ ]*\)/\1/p" | head -1)
    apt-get download -qq "$pkg" >/dev/null
    dpkg-deb -x ./*.deb /out/kernel
    echo "Debian kernel: $pkg $(dpkg-deb -f ./*.deb Version)"
    [ -n "$WIFI" ] || exit 0
    kver=${pkg#linux-image-}
    echo "Building the 8821cu driver for $kver (several minutes)"
    DEBIAN_FRONTEND=noninteractive apt-get install -qq -y --no-install-recommends \
        gcc make bc git ca-certificates libc6-dev "linux-headers-$kver" >/dev/null
    git init -q drv && cd drv
    git fetch -q --depth 1 "$DRV_URL" "$DRV_COMMIT" && git checkout -q FETCH_HEAD
    # Factory test mode adds the efuse_get and efuse_set private commands (sent with SIOCDEVPRIVATE, as
    # Realtek'"'"'s rtwpriv does; see rtw-efuse-get.c). Nothing is written to the dongle unless efuse_set is sent.
    # PROC_DEBUG adds /proc/net/rtl8821cu/<if>/efuse_map, the map as the driver sees it.
    sed -i -e "s/^CONFIG_MP_INCLUDED = n/CONFIG_MP_INCLUDED = y/" -e "s/^CONFIG_PROC_DEBUG = n/CONFIG_PROC_DEBUG = y/" Makefile
    grep -q "^CONFIG_MP_INCLUDED = y" Makefile && grep -q "^CONFIG_PROC_DEBUG = y" Makefile
    # Debian backported the 6.8 removal of usb_driver.drvwrap into 6.1, so the driver'"'"'s version check is
    # wrong there. Choose the field from the headers themselves.
    if ! grep -q drvwrap /usr/src/linux-headers-${kver%-armmp}-common/include/linux/usb.h; then
        sed -i "s/\.usbdrv\.drvwrap\.driver\.shutdown/.usbdrv.driver.shutdown/" os_dep/linux/usb_intf.c
    fi
    make -s -j"$(nproc)" ARCH=arm KVER="$kver" KSRC="/usr/src/linux-headers-$kver" >/tmp/drv.log 2>&1 \
        || { tail -40 /tmp/drv.log; exit 1; }
    cp 8821cu.ko /out/8821cu.ko
    echo "8821cu.ko built from $DRV_COMMIT"'
# Our static ARM tools from the last ./build.sh, if there is one (only bin/ and the dongle firmware are copied).
PAYLOAD=$ROOT/out/payload/wcp
[ -d "$PAYLOAD" ] || PAYLOAD=$OUT/.no-payload
mkdir -p "$PAYLOAD"
docker run --rm --platform linux/arm/v7 \
    -v "$ROOT/tools/dongle-vm":/vm:ro -v "$ROOT/src":/src:ro -v "$PAYLOAD":/payload:ro -v "$OUT":/out \
    alpine:3.20 sh /vm/mkimage.sh
rm -rf "$OUT/kernel"
echo "Built $OUT. Start it with tools/dongle-vm/run.sh"
