#!/bin/sh
# Does register 0xFE54 bit 4 decide that the dongle starts as a virtual CD? (run.sh --regtest reset|clear)
# Start each run with the dongle freshly plugged in, as a CD (0bda:1a2b):
#   sudo tools/dongle-vm/run.sh --usb 0bda:1a2b --regtest reset   # control: USB reset, nothing changed
#   (unplug, plug in again)
#   sudo tools/dongle-vm/run.sh --usb 0bda:1a2b --regtest clear   # clear 0xFE54 bit 4, then USB reset
# Then check on the Mac which ID it came back as: ioreg -p IOUSB -w0 | grep -i -e disk -e nic
# Only register 0xFE54 can be written (rtw-reg-test). Unplugging restores it. The eFuse is never touched.
mode=$(sed -n 's/.*wcpregtest=\([a-z]*\).*/\1/p' /proc/cmdline)
case $mode in reset) act=reset ;; clear) act=clear-reset ;; *) echo "regtest: no mode"; exit 1 ;; esac
d=
for x in /sys/bus/usb/devices/*; do
    [ "$(cat "$x/idVendor" 2>/dev/null)" = 0bda ] && [ "$(cat "$x/idProduct")" = 1a2b ] && d=$x
done
[ -n "$d" ] || { echo "regtest: no 0bda:1a2b (the dongle must be freshly plugged in, in CD mode). USB devices:"; lsusb; exit 1; }

echo "=== REG-TEST ($mode) BEGIN $(date -u +%Y-%m-%dT%H:%M:%SZ)"
rtw-reg-test "$d" "$act"
sleep 5
echo "--- USB devices in the VM 5 s later (QEMU drops the dongle if it came back with a new ID):"
lsusb | grep -v 1d6b
for x in /sys/bus/usb/devices/*; do
    [ "$(cat "$x/idVendor" 2>/dev/null)" = 0bda ] || continue
    echo "$(cat "$x/idVendor"):$(cat "$x/idProduct") $(cat "$x/product" 2>/dev/null)"
    [ "$(cat "$x/idProduct")" = 1a2b ] && rtw-reg-test "$x" show
done
dmesg | grep -E 'usb 1-1|USB disconnect' | tail -8
echo "=== REG-TEST END"
