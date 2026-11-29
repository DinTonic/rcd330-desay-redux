#!/bin/sh
# Non-interactive checks in the dongle VM (run.sh --auto). Reads only; the one exception is wcpeject=VID:PID on
# the kernel command line, which sends the same SCSI eject the radio would send to that device.
# A USB disk appears a few seconds after usb-storage binds; wait up to 10 s for it.
if ls /sys/bus/usb/drivers/usb-storage 2>/dev/null | grep -q ':'; then
    i=0; while [ $i -lt 10 ] && ! ls /sys/block | grep -q '^sd'; do sleep 1; i=$((i + 1)); done
fi
echo "== USB devices (port, id, name, driver of interface 0)"
for d in /sys/bus/usb/devices/*; do
    [ -r "$d/idVendor" ] || continue
    drv=$(basename "$(readlink "$d/${d##*/}:1.0/driver" 2>/dev/null)" 2>/dev/null)
    echo "${d##*/} $(cat "$d/idVendor"):$(cat "$d/idProduct") speed=$(cat "$d/speed") $(cat "$d/product" 2>/dev/null) [${drv:-none}]"
done

echo "== Bluetooth adapters"
ls /sys/class/bluetooth 2>/dev/null && hciconfig -a 2>/dev/null
echo "== Wi-Fi interfaces"
iw dev 2>/dev/null
echo "== USB storage"
ls /sys/block | grep '^sd' || echo none

target=$(sed -n 's/.*wcpeject=\([0-9a-f]*:[0-9a-f]*\).*/\1/p' /proc/cmdline)
if [ -n "$target" ]; then
    echo "== wcp-eject on $target"
    for d in /sys/bus/usb/devices/*; do
        [ -r "$d/idVendor" ] || continue
        [ "$(cat "$d/idVendor"):$(cat "$d/idProduct")" = "$target" ] || continue
        if wcp-eject "$d"; then echo "wcp-eject: ok"; else echo "wcp-eject: failed ($?)"; fi
        sleep 3
        echo "after: $(cat "$d/idVendor" 2>/dev/null):$(cat "$d/idProduct" 2>/dev/null) storage: $(ls /sys/block | grep '^sd' | tr '\n' ' ')"
    done
fi
echo "== kernel messages about USB"
dmesg | grep -iE 'usb|xhci|sd[a-z]|bluetooth|rtw|8821' | tail -40
echo "== selftest done"
