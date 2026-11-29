#!/bin/sh
# Runs inside an ARMv7 Alpine container (tools/dongle-vm/build.sh). Writes /out/vmlinuz and /out/initramfs.gz.
set -eu
REPO=https://dl-cdn.alpinelinux.org/alpine/v3.20
R=/tmp/root
apk add -q build-base linux-headers cpio kmod

# The guest: busybox and the tools for looking at USB, Bluetooth and Wi-Fi. The kernel is Debian's (/out/kernel).
mkdir -p $R/etc/apk
cp -r /etc/apk/keys $R/etc/apk/
apk add -q --root $R --initdb --no-scripts --arch armv7 -X $REPO/main -X $REPO/community -U \
    alpine-baselayout busybox busybox-binsh musl kmod usbutils pciutils \
    bluez bluez-deprecated bluez-btmon dbus socat iw wireless-tools wireless-regdb linux-firmware-rtw88 linux-firmware-rtl_bt
chroot $R /bin/busybox --install -s # install scripts were skipped, so make busybox's command links here
KVER=$(ls /out/kernel/lib/modules)
cp /out/kernel/boot/vmlinuz-$KVER /out/vmlinuz
mkdir -p $R/lib/modules
cp -a /out/kernel/lib/modules/$KVER $R/lib/modules/

# Keep only the modules a USB dongle or stick can need; the rest would only slow booting.
cd $R/lib/modules/$KVER/kernel
for d in *; do case $d in drivers|net|crypto|lib|arch) ;; *) rm -rf "$d" ;; esac; done
for d in drivers/*; do
    case ${d#drivers/} in usb|bluetooth|net|scsi|pci|base|block|hid|input|misc|virtio|leds|gpu|video|dma-buf|i2c) ;; *) rm -rf "$d" ;; esac
done
for d in drivers/net/*; do case ${d#drivers/net/} in wireless|usb) ;; *) rm -rf "$d" ;; esac; done
cd /
depmod -b $R "$KVER"

# Our tools: wcp-eject is built here from source; the others come from the last ./build.sh if present.
mkdir -p $R/opt/wcp/bin $R/opt/wcp/firmware
gcc -static -Os -Wall -Wextra -s -o $R/opt/wcp/bin/wcp-eject /src/wcp-eject/wcp_eject.c
gcc -static -Os -Wall -Wextra -s -o $R/opt/wcp/bin/rtw-efuse-get /vm/rtw-efuse-get.c
gcc -static -Os -Wall -Wextra -s -o $R/opt/wcp/bin/rtw-reg-get /vm/rtw-reg-get.c
gcc -static -Os -Wall -Wextra -s -o $R/opt/wcp/bin/rtw-reg-test /vm/rtw-reg-test.c
gcc -static -Os -Wall -Wextra -s -o $R/opt/wcp/bin/rtw-efuse-burn /vm/rtw-efuse-burn.c
for f in rtk-btfw hostapd wcpd; do [ -x /payload/bin/$f ] && cp /payload/bin/$f $R/opt/wcp/bin/; done
for f in /payload/firmware/rtl8821c_*.bin; do [ -f "$f" ] && cp "$f" $R/opt/wcp/firmware/; done
# The Wi-Fi driver, if build.sh --wifi made one for this kernel (used by efusedump.sh).
[ -f /out/8821cu.ko ] && mkdir -p $R/opt/wcp/modules && cp /out/8821cu.ko $R/opt/wcp/modules/

cp /vm/init $R/init
cp /vm/selftest.sh /vm/pairtest.sh /vm/efusedump.sh /vm/regdump.sh /vm/regtest.sh /vm/efuseburn.sh $R/opt/wcp/
chmod 755 $R/init $R/opt/wcp/selftest.sh $R/opt/wcp/pairtest.sh $R/opt/wcp/efusedump.sh $R/opt/wcp/regdump.sh $R/opt/wcp/regtest.sh $R/opt/wcp/efuseburn.sh
echo dongle-vm > $R/etc/hostname
rm -rf $R/boot $R/var/cache/apk/* $R/lib/firmware/rtw89 2>/dev/null || true

(cd $R && find . | cpio -o -H newc --quiet | gzip -1) > /out/initramfs.gz
echo "kernel $KVER, initramfs $(du -h /out/initramfs.gz | cut -f1)"
