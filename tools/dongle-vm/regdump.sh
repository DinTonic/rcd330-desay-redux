#!/bin/sh
# Read-only register dump of a Realtek dongle without its Wi-Fi driver (run.sh --regs), in whichever mode it
# is in: virtual CD (0bda:1a2b) or Wi-Fi (0bda:c820). QEMU on macOS cannot follow the switch, so run it once
# per mode and compare the two dumps:
#   sudo tools/dongle-vm/run.sh --usb 0bda:1a2b --regs | tee out/dongle-vm/regs-cd.txt
#   sudo tools/dongle-vm/run.sh --usb 0bda:1a2b --auto --eject
#   sudo tools/dongle-vm/run.sh --usb 0bda:c820 --regs | tee out/dongle-vm/regs-wifi.txt
# rtw-reg-get can only send register reads. The Bluetooth driver is kept off (init) so it does not load
# firmware and change registers between the two runs.
i=0 d=
while [ -z "$d" ] && [ $i -lt 10 ]; do
    for x in /sys/bus/usb/devices/*; do
        [ "$(cat "$x/idVendor" 2>/dev/null)" = 0bda ] || continue
        case $(cat "$x/idProduct") in 1a2b|c820|c811|c821|b820) d=$x ;; esac
    done
    [ -n "$d" ] || { sleep 1; i=$((i + 1)); }
done
[ -n "$d" ] || { echo "regdump: no RTL8821CU dongle (0bda:1a2b or 0bda:c820). USB devices:"; lsusb; exit 1; }
id="0bda:$(cat "$d/idProduct")"

echo "=== REG-DUMP BEGIN $(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "--- usb: $id at ${d##*/} ($(cat "$d/product" 2>/dev/null))"
for x in "$d"/*:*; do
    [ -d "$x" ] && echo "interface ${x##*/}: class $(cat "$x/bInterfaceClass") driver $(basename "$(readlink "$x/driver" 2>/dev/null)" 2>/dev/null)"
done
echo "--- system registers 0x0000-0x00FF (0x070 bit 1 = BIT_RES_USB_MASS_STORAGE_DESC)"
rtw-reg-get "$d" 0 100
echo "--- registers 0x0100-0x01FF"
rtw-reg-get "$d" 100 100
echo "--- USB registers 0xFE00-0xFEFF"
rtw-reg-get "$d" FE00 100
echo "=== REG-DUMP END"
