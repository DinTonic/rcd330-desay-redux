#!/bin/sh
# Read-only eFuse dump of an RTL8821CU dongle (run.sh --efuse). Needs the 8821cu driver from build.sh --wifi
# and the dongle already in Wi-Fi mode (0bda:c820): QEMU on macOS cannot follow the switch from the virtual
# CD, so eject it first (run.sh --usb 0bda:1a2b --auto --eject), then start this with --usb 0bda:c820.
#
# This only reads (rtw-efuse-get can send nothing but efuse_get). It never runs efuse_set: eFuse bits are one-time programmable and a write cannot be undone.
# The output between the BEGIN and END lines is the backup to keep (run.sh ... | tee efuse.txt).
KO=/opt/wcp/modules/8821cu.ko
[ -f "$KO" ] || { echo "efusedump: no 8821cu.ko in this image; rebuild with tools/dongle-vm/build.sh --wifi"; exit 1; }

i=0
until lsusb | grep -q '0bda:c820'; do
    i=$((i + 1))
    if [ $i -ge 10 ]; then
        echo "efusedump: no 0bda:c820 device. USB devices:"; lsusb
        lsusb | grep -q '0bda:1a2b' && echo "efusedump: the dongle is still a virtual CD; eject it first (see the top of this script)"
        exit 1
    fi
    sleep 1
done

modprobe cfg80211
insmod "$KO" || { echo "efusedump: insmod 8821cu failed"; dmesg | tail -20; exit 1; }
ifc=
i=0
while [ -z "$ifc" ] && [ $i -lt 20 ]; do
    for n in /sys/class/net/*; do
        [ "$(basename "$(readlink "$n/device/driver" 2>/dev/null)" 2>/dev/null)" = rtl8821cu ] && ifc=${n##*/}
    done
    [ -n "$ifc" ] || { sleep 1; i=$((i + 1)); }
done
[ -n "$ifc" ] || { echo "efusedump: no Wi-Fi interface from 8821cu"; dmesg | tail -30; exit 1; }
ip link set "$ifc" up 2>/dev/null   # some reads need the chip powered

# efuse_get returns at most 512 bytes per call and keeps its place; repeat while it says "...more".
paged() {
    n=0
    while [ $n -lt 8 ]; do
        out=$(rtw-efuse-get "$ifc" "$1" 2>&1)
        echo "$out"
        echo "$out" | grep -q 'more (left' || break
        n=$((n + 1))
    done
}

echo "=== EFUSE-DUMP BEGIN $(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "--- usb"; lsusb | grep 0bda
for f in manufacturer product serial; do
    d=$(grep -l c820 /sys/bus/usb/devices/*/idProduct 2>/dev/null | head -1); d=${d%/*}
    [ -r "$d/$f" ] && echo "$f: $(cat "$d/$f")"
done
echo "--- interface $ifc"
for c in status vidpid mac ableraw btableraw; do echo "[$c]"; rtw-efuse-get "$ifc" "$c" 2>&1; done
echo "--- logical Wi-Fi map (driver's /proc view)"
cat /proc/net/rtl*/"$ifc"/efuse_map 2>&1
echo "--- logical Wi-Fi map from the chip (realmap)"
paged realmap
echo "--- physical Wi-Fi eFuse, raw entries (realraw)"
paged realraw
echo "--- physical Bluetooth eFuse, raw entries (btrealraw)"
paged btrealraw
# Registers, read only. 0x000-0x0FF: system block (0x070 bit 1 = BIT_RES_USB_MASS_STORAGE_DESC; 0x0F8 =
# eFuse ID and autoload-done flags). 0xFE00-0xFEFF: the USB block, where the eFuse's USB settings would load.
rr=$(ls /proc/net/rtl*/"$ifc"/read_reg 2>/dev/null | head -1)
dumpregs() {    # dumpregs <first> <count>, both decimal
    a=$1
    while [ $a -lt $(($1 + $2)) ]; do
        line=$(printf "0x%04X " $a)
        for o in 0 4 8 12; do
            echo "$(printf %x $((a + o))) 4" > "$rr"
            line="$line $(printf %08x 0x$(cat "$rr" | sed -n 's/.*=0x\([0-9a-fA-F]*\).*/\1/p' | tail -1))"
        done
        echo "$line"; a=$((a + 16))
    done
}
if [ -n "$rr" ]; then
    echo "--- system registers 0x0000-0x00FF (read only)"; dumpregs 0 256
    echo "--- USB registers 0xFE00-0xFEFF (read only)"; dumpregs 65024 256
else
    echo "--- registers: no read_reg in /proc (driver built without CONFIG_PROC_DEBUG?)"
fi
echo "--- driver messages"
dmesg | grep -iE 'rtl8821|8821cu|efuse|eeprom|autoload' | tail -40
echo "=== EFUSE-DUMP END"
