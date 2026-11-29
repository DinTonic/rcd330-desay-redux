# Dongles

The radio needs **one USB dongle with both Wi-Fi and Bluetooth**: the iPhone sets up CarPlay over Bluetooth,
then streams over 5 GHz Wi-Fi. The radio's own Bluetooth module cannot do the set-up part.

## Supported: Realtek RTL8821CU

Wi-Fi 5 (802.11ac, 5 GHz) plus Bluetooth 4.2. This is the only chip the build supports.

| Dongle | State |
|---|---|
| Unbranded **W69** "600M Drive File Automatic Wireless Network Card + Bluetooth 4.2" (sold as JAPOO on Amazon UK, board `YH-3`) | Used in the car |
| Other RTL8821CU dongles (EDUP EP-AC1633, Alfa AWUS036EACS, Hardkernel Wi-Fi Module 5B, small-brand "AC600 Wi-Fi + Bluetooth") | Should work if their USB ID is known; untested |

Most "AC600 / 600 Mbps Wi-Fi + Bluetooth" dongles from small brands use this chip, but listings are often wrong.
Check that the chipset says **RTL8821CU**, not 8811CU, 8811AU or 8812BU.

**Not suitable:** Wi-Fi-only chips (RTL8811AU/CU, RTL8812AU/BU, for example the TP-Link Archer T2U Nano), Wi-Fi 6
chips (MediaTek MT7921AU, Realtek RTL8852BU/8851BU) that need a newer kernel, and two RTL8821CU dongles at once.

## Checking a dongle

Plug it into a Mac and run `system_profiler SPUSBHostDataType` (or System Information > USB):

1. If it shows as a CD (`0bda:1a2b`, a "WiFi Cdrom" disk), it has a virtual CD: turn it off first
   ([below](#the-virtual-cd-turn-it-off-before-use)). To just look, eject the disk in Finder and check again.
2. Note the Wi-Fi ID (for example `0bda:c820`). It must be in `WCP_USB_IDS` in `src/boot/wcp.conf`; add it
   before building if not.
3. Bluetooth should be part of the same device.

## The virtual CD: turn it off before use

"Driver-free" dongles first appear as a small CD holding Windows drivers (`0bda:1a2b`), and only become Wi-Fi and
Bluetooth after that CD is ejected.

> [!IMPORTANT]
> **A dongle that still has its virtual CD is not the recommended set-up.** The radio can work around it, but
> every time the dongle powers up (each start, and each plug-in) the radio has to catch the CD, eject it and wait
> for the dongle to come back as Wi-Fi. That adds a step that can fail: plugged in while the radio is running, it
> has left the radio cycling through "Loading USB…". **Flash the dongle once with
> [rtl-nocd](https://github.com/mofman/rtl-nocd)** so it starts straight as Wi-Fi and Bluetooth, and connects
> seamlessly every time.

**Flashing the dongle** (on a Mac, Linux or Windows computer, not the radio):

```bash
pip install git+https://github.com/mofman/rtl-nocd
rtl-nocd check              # read only: is the known CD pattern there?
rtl-nocd fix --dry-run      # shows exactly what would be written
rtl-nocd fix                # writes it; asks you to confirm
```

Then unplug the dongle, plug it in again, and check that it now shows only its Wi-Fi ID (for example `0bda:c820`),
with no CD. The change is in the dongle's eFuse: it is **permanent**, and a failed write can brick the dongle. It
has been done on one W69. Read rtl-nocd's warnings before you start, and use a dongle you can afford to lose.

**If you cannot flash it** (rtl-nocd reports `NO-PATCH` or `UNKNOWN`, or you would rather not), the radio still
works: it ejects the CD at start-up, and when the dongle is plugged in later it keeps the CD from being mounted and
ejects it. Plug the dongle in before switching the car on, so it is there from the start.
