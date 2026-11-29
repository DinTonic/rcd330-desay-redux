#!/bin/bash
# Starts the dongle VM in this terminal (QEMU, ARMv7, no network).
# usage: tools/dongle-vm/run.sh [--usb VID:PID] [--auto] [--eject] [--efuse] [--regs] [--regtest reset|clear] [--efuse-burn factory|restore [--dry-run]]
#   --usb VID:PID  pass that Mac USB device to the VM (hex, e.g. 0bda:c820). Storage devices need sudo,
#                  because macOS has to let go of them first; the Mac unmounts them while the VM runs.
#   --auto         run the read-only checks, print them and power off instead of opening a shell
#   --eject        with --auto, also send the radio's SCSI eject (wcp-eject) to the --usb device
#   --efuse        read the RTL8821CU's eFuse (needs build.sh --wifi and the dongle in Wi-Fi mode, 0bda:c820)
#   --regs         read the RTL8821CU's registers without a driver, in CD or Wi-Fi mode (regdump.sh)
#   --regtest M    M = reset or clear: USB-reset the CD-mode dongle, with or without clearing register 0xFE54
#                  bit 4 first (regtest.sh; writes that one register only, never the eFuse)
#   --efuse-burn D D = factory or restore: PERMANENT eFuse change of 0x006/0x008/0x00C (efuseburn.sh,
#                  rtw-efuse-burn.c). Needs build.sh --wifi and the dongle in Wi-Fi mode (0bda:c820).
#   --dry-run      with --efuse-burn: stage and show the change, burn nothing
# Quit an interactive VM with 'poweroff -f', or Ctrl-A then X.
set -euo pipefail
OUT=$(cd "$(dirname "$0")/../.." && pwd)/out/dongle-vm
[ -f "$OUT/initramfs.gz" ] || { echo "run tools/dongle-vm/build.sh first"; exit 2; }
usb=() append="console=ttyAMA0 quiet loglevel=4 panic=1"
while [ $# -gt 0 ]; do
    case $1 in
    --usb) v=${2%%:*} p=${2##*:}; usb=(-device "usb-host,bus=xhci.0,vendorid=0x$v,productid=0x$p"); id=$2; shift ;;
    --auto) append="$append wcpvm=auto" ;;
    --pair) append="$append wcpvm=pair" ;;   # selftest, then the Bluetooth pairing test (pairtest.sh)
    --justworks) append="$append wcpagent=NoInputNoOutput" ;;   # with --pair: Just Works, as wcpd pairs
    --wcpd) append="$append wcpvm=pair wcpstack=wcpd" ;;   # pairing test with our wcpd instead of BlueZ (as on the radio)
    --efuse) append="$append wcpvm=efuse" ;;  # read-only eFuse dump of an RTL8821CU in Wi-Fi mode (efusedump.sh)
    --efuse-burn) case ${2:-} in factory|restore) ;; *) echo "--efuse-burn needs factory or restore"; exit 2 ;; esac
               append="$append wcpvm=efuseburn wcpburn=$2"; burn=$2; shift ;;
    --dry-run) dryrun=1 ;;
    --regs) append="$append wcpvm=regs" ;;
    --regtest) case ${2:-} in reset|clear) ;; *) echo "--regtest needs reset or clear"; exit 2 ;; esac
               append="$append wcpvm=regtest wcpregtest=$2"; shift ;;    # read-only register dump without a driver (regdump.sh)
    --eject) eject=1 ;;
    --vnc) vnc=1 ;;
    *) echo "unknown option $1"; exit 2 ;;
    esac
    shift
done
[ -n "${eject:-}" ] && [ -n "${id:-}" ] && append="$append wcpeject=$id"
if [ -n "${burn:-}" ] && [ -z "${dryrun:-}" ]; then
    echo "This PERMANENTLY changes the dongle's eFuse ($burn: 0x006, 0x008, 0x00C). It cannot be erased."
    echo "Keep out/dongle-vm/efuse-dump.txt as the record of the original. Type BURN to go ahead:"
    read -r answer
    [ "$answer" = BURN ] || { echo "Not burned."; exit 1; }
    append="$append wcpburnok=1"
fi
# The serial console always stays in this terminal. --vnc adds a screen with its own shell at
# vnc://127.0.0.1:5901 (macOS: open vnc://127.0.0.1:5901, or any VNC viewer).
display=(-nographic)
if [ -n "${vnc:-}" ]; then
    # macOS Screen Sharing always asks for a password, so the screen has a fixed one. Local only (127.0.0.1).
    display=(-display none -object secret,id=vncpw,data=dongle -vnc 127.0.0.1:1,password-secret=vncpw
             -serial mon:stdio -device virtio-gpu-pci -device virtio-keyboard-pci -device virtio-tablet-pci)
    append="console=tty0 ${append} wcpvm_vnc"
    echo "VNC screen: vnc://127.0.0.1:5901 (password: dongle)"
fi
exec qemu-system-arm -M virt,highmem=off -cpu cortex-a15 -smp 2 -m 1024 "${display[@]}" -nic none -no-reboot \
    -kernel "$OUT/vmlinuz" -initrd "$OUT/initramfs.gz" -append "$append" \
    -device qemu-xhci,id=xhci ${usb[@]+"${usb[@]}"} ${QEMU_EXTRA:-}
