#!/bin/bash
# Runs in the tools image. Downloads every third-party input and verifies its pinned SHA-256.
set -euo pipefail
. /p/config/pins.env
. /p/config/hashes.env 2>/dev/null || true
mkdir -p /w/dl
get() { # file url hash-variable
    local f=/w/dl/$1 want=${!3:-}
    [ -s "$f" ] || curl -fsSL --retry 3 -o "$f.tmp" "$2" && { [ -s "$f" ] || mv "$f.tmp" "$f"; }
    local have; have=$(sha256sum "$f" | cut -d' ' -f1)
    if [ -z "$want" ]; then echo "$3=$have"; elif [ "$want" != "$have" ]; then echo "hash mismatch: $1 ($have)" >&2; exit 1; fi
}
get linux.tar.gz "$TI_KERNEL_URL/archive/$TI_KERNEL_COMMIT.tar.gz" LINUX_SHA256
get linaro.tar.bz2 "$LINARO_URL" LINARO_SHA256
get rtl8821cu.tar.gz "$RTL8821CU_URL/archive/$RTL8821CU_COMMIT.tar.gz" RTL8821CU_SHA256
get carplayd.tar.gz "$CARPLAYD_URL/archive/$CARPLAYD_COMMIT.tar.gz" CARPLAYD_SHA256
get hostapd.tar.gz "$HOSTAPD_URL" HOSTAPD_SHA256
get dropbear.tar.bz2 "$DROPBEAR_URL" DROPBEAR_SHA256
get mbedtls.tar.bz2 "$MBEDTLS_URL" MBEDTLS_SHA256
get uxplay.tar.gz "$UXPLAY_URL/archive/$UXPLAY_COMMIT.tar.gz" UXPLAY_SHA256
get openssl.tar.gz "$OPENSSL_URL" OPENSSL_SHA256
get libplist.tar.bz2 "$LIBPLIST_URL" LIBPLIST_SHA256
get ffmpeg.tar.xz "$FFMPEG_URL" FFMPEG_SHA256
FW=https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/rtl_bt
get rtl8821c_fw.bin "$FW/rtl8821c_fw.bin?h=$LINUX_FIRMWARE_TAG" RTL_BT_FW_SHA256
get rtl8821c_config.bin "$FW/rtl8821c_config.bin?h=$LINUX_FIRMWARE_TAG" RTL_BT_CONFIG_SHA256
get emulator.tar.gz "$EMULATOR_URL/archive/$EMULATOR_COMMIT.tar.gz" EMULATOR_SHA256
