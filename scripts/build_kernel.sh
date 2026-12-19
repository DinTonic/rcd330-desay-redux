#!/bin/bash
# Runs in the kernel image. Rebuilds the radio-compatible kernel tree, then the Wi-Fi/Bluetooth modules.
set -euo pipefail
export ARCH=arm
K=/w/kernel
mkdir -p $K
if [ ! -x $K/toolchain/bin/arm-linux-gnueabihf-gcc ]; then
    mkdir -p $K/toolchain; tar -xjf /w/dl/linaro.tar.bz2 -C $K/toolchain --strip-components=1
fi
export CROSS_COMPILE=$K/toolchain/bin/arm-linux-gnueabihf-
if [ ! -f $K/src/.wcp-patched ]; then
    rm -rf $K/src; mkdir -p $K/src
    tar -xzf /w/dl/linux.tar.gz -C $K/src --strip-components=1
    (cd $K/src && patch -s -p1 < /p/kernel/patches/0001-desay-radio-abi-and-wireless.patch)
    touch $K/src/.wcp-patched
fi
cd $K/src
JOBS=${JOBS:-$(nproc)}
if [ ! -f $K/base/Module.symvers ]; then
    mkdir -p $K/base; cp /p/kernel/configs/radio-abi.config $K/base/.config
    make O=$K/base olddefconfig >/dev/null
    make O=$K/base LOCALVERSION= -k -j"$JOBS" vmlinux modules > $K/base.log 2>&1 || true
    [ -f $K/base/Module.symvers ] || { tail -30 $K/base.log; exit 1; }
fi
if [ ! -f $K/wcp/.wcp-configured ]; then
    rm -rf $K/wcp; cp -a $K/base $K/wcp
    C="scripts/config --file $K/wcp/.config"
    $C -m CFG80211 -d CFG80211_WEXT -d NL80211_TESTMODE -d CFG80211_DEVELOPER_WARNINGS \
       -d CFG80211_CERTIFICATION_ONUS -e CFG80211_DEFAULT_PS -d CFG80211_INTERNAL_REGDB -d MAC80211 \
       -m BT_HCIBTUSB -m BT_RFCOMM -e BT_RFCOMM_TTY
    make O=$K/wcp olddefconfig >/dev/null
    touch $K/wcp/.wcp-configured
fi
make O=$K/wcp LOCALVERSION= -k -j"$JOBS" modules > $K/wcp.log 2>&1 || true
for m in net/wireless/cfg80211 drivers/bluetooth/btusb net/bluetooth/rfcomm/rfcomm; do
    [ -f $K/wcp/$m.ko ] || { tail -30 $K/wcp.log; exit 1; }
done
rm -rf $K/drv; mkdir -p $K/drv; tar -xzf /w/dl/rtl8821cu.tar.gz -C $K/drv --strip-components=1
make -C $K/src O=$K/wcp M=$K/drv LOCALVERSION= -j"$JOBS" modules CONFIG_RTL8821CU=m CONFIG_PLATFORM_I386_PC=n \
    CONFIG_MP_INCLUDED=n CONFIG_EFUSE_CONFIG_FILE=n CONFIG_POWER_SAVING=n CONFIG_WOWLAN=n CONFIG_GPIO_WAKEUP=n \
    CONFIG_AP_MODE=y KCFLAGS='-DCONFIG_LITTLE_ENDIAN -DCONFIG_IOCTL_CFG80211 -DRTW_USE_CFG80211_STA_EVENT -Wno-error -Wno-builtin-macro-redefined -D__DATE__=\"reproducible\" -D__TIME__=\"build\" -DEFUSE_MAP_PATH=\"/tmp/rtw-efuse.map\" -DWIFIMAC_PATH=\"/tmp/rtw-mac\"' > $K/driver.log 2>&1 || { tail -30 $K/driver.log; exit 1; }
mkdir -p /w/stage/modules
cp $K/wcp/net/wireless/cfg80211.ko $K/wcp/drivers/bluetooth/btusb.ko $K/wcp/net/bluetooth/rfcomm/rfcomm.ko $K/drv/8821cu.ko /w/stage/modules/
${CROSS_COMPILE}strip --strip-debug /w/stage/modules/*.ko
${CROSS_COMPILE}gcc -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -o /w/stage/libwcp-carplay.so /p/src/libwcp-carplay/wcp_carplay.c -ldl -lpthread -lrt
${CROSS_COMPILE}strip --strip-unneeded /w/stage/libwcp-carplay.so
${CROSS_COMPILE}gcc -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -o /w/stage/libwcp-appconnect.so /p/src/libwcp-appconnect/wcp_appconnect.c -ldl -lpthread -lrt
${CROSS_COMPILE}strip --strip-unneeded /w/stage/libwcp-appconnect.so
bash /p/scripts/build_radio_libs.sh "$CROSS_COMPILE" /w/stage
# Wired CarPlay's route guidance and now playing in ipodservice (docs/how-it-works.md, "The car's cluster").
bash /p/scripts/build_cpnav.sh "$CROSS_COMPILE" /w/stage
# The video player (docs/carplay-video.md).
bash /p/scripts/build_vp_player.sh "$CROSS_COMPILE" /w/dl/mbedtls.tar.bz2 /w/mbedtls /w/stage/bin/vp-player
# AirPlay screen mirroring (docs/mirroring.md).
bash /p/scripts/build_mirror.sh "$CROSS_COMPILE" /w/dl /w/mirror /w/stage/bin/wcp-mirror
echo kernel stage complete
