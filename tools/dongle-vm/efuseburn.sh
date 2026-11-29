#!/bin/sh
# eFuse change for the W69 dongle (run.sh --efuse-burn factory|restore [--dry-run]); see rtw-efuse-burn.c.
# Needs the 8821cu driver from build.sh --wifi and the dongle in Wi-Fi mode (0bda:c820), as efusedump.sh.
KO=/opt/wcp/modules/8821cu.ko
dir=$(sed -n 's/.*wcpburn=\([a-z]*\).*/\1/p' /proc/cmdline)
case $dir in factory|restore) ;; *) echo "efuseburn: no direction"; exit 1 ;; esac
burn=; grep -q ' wcpburnok=1' /proc/cmdline && burn=--burn
[ -f "$KO" ] || { echo "efuseburn: no 8821cu.ko in this image; rebuild with tools/dongle-vm/build.sh --wifi"; exit 1; }

i=0
until lsusb | grep -q '0bda:c820'; do
    i=$((i + 1)); [ $i -ge 10 ] && { echo "efuseburn: no 0bda:c820 (eject the CD first)"; lsusb; exit 1; }
    sleep 1
done
modprobe cfg80211
insmod "$KO" || { echo "efuseburn: insmod 8821cu failed"; dmesg | tail -20; exit 1; }
ifc= i=0
while [ -z "$ifc" ] && [ $i -lt 20 ]; do
    for n in /sys/class/net/*; do
        [ "$(basename "$(readlink "$n/device/driver" 2>/dev/null)" 2>/dev/null)" = rtl8821cu ] && ifc=${n##*/}
    done
    [ -n "$ifc" ] || { sleep 1; i=$((i + 1)); }
done
[ -n "$ifc" ] || { echo "efuseburn: no Wi-Fi interface from 8821cu"; dmesg | tail -30; exit 1; }
ip link set "$ifc" up 2>/dev/null

echo "=== EFUSE-BURN BEGIN $(date -u +%Y-%m-%dT%H:%M:%SZ)"
rtw-efuse-burn "$ifc" "$dir" $burn
echo "--- raw eFuse after (realraw)"
rtw-efuse-get "$ifc" realraw
dmesg | grep -iE 'efuse|wlfk2map|wlwfake|halmac.*err' | tail -20
echo "=== EFUSE-BURN END"
