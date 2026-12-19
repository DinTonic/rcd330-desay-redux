#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A player source for the cluster's audio display: a patch for the stock PQ SW0317 radio MCU.

Stock, every 0x72DF mode but 0 is a phone call to the cluster: the sender at
0x43e9f0 publishes ActiveSource.audioSource 0x12 (PHONE_INCOMING_CALL) for mode 1 and 0x11 (PHONE) for modes
2..5. A PQ cluster then shows the heading PHONE, its own "Call" line and text 1 only.

The stock Bluetooth app sends modes 0, 1, 2, 3 and 5 (BapPhoneMgr::SendActiveCallStatusAndInfomation, call
states 0..6 -> 0, 2, 5, 3, 3, 1, 1), never 4. This patch gives mode 4 a source of its own (default 0x10,
GENERIC_PLAYER, what MIB2 PQ reports for its players and phone integration) and leaves every other mode as stock.
Software on the SoC that shows a track can send mode 4, which the stock MCU shows like 2.

The sender's cases for modes 2..5 are three 2-byte nops falling into one path that loads 0x11 into r0. r5 is
pushed, unused before 0x43eaba, and kept across the bl in that path, so:

    0x43ea26  tbb cases 2..5   2b 2c 2d 2e -> 2d 2d 2b 2d   (2, 3, 5 -> 0x43ea7e; 4 -> 0x43ea7a)
    0x43ea7a  nop              -> movs r5, #SOURCE         (mode 4)
    0x43ea7c  nop              -> b.n 0x43ea80
    0x43ea7e  nop              -> movs r5, #0x11           (modes 2, 3, 5: PHONE, as stock)
    0x43ea8c  movs r0, #0x11   -> mov r0, r5

12 bytes in three places, no new code, no vector change. Then the CRCs are fixed (radio_bin.fix_crc) and,
unless --no-guard, the safe-boot guard is added (safe_boot.add). Gates before any flash: docs/radio-mcu.md.
ext_build.py applies the same 12 bytes together with the CAN bridge (--audio-source).

usage: python3 -I audiosd_patch.py STOCK_0317_radio.bin OUT.bin [--source 0x10] [--no-guard]
Never commit the output; it is a modified vendor binary.
"""
import argparse
import hashlib
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import radio_bin  # noqa: E402
import safe_boot  # noqa: E402

FLASH = 0x400000
STOCK_MD5 = "2167757e445f9fde6d02f9b841ccb96f"  # SW0317 radio.bin (radio_bin.STOCK)
MODE = 4
PHONE = 0x11
# MIB2 PQ ActiveSource_Status.audioSource, in declaration order
SOURCES = {0x01: "FM", 0x02: "AM", 0x03: "DAB", 0x06: "CD", 0x0B: "SD", 0x0E: "AUX_IN",
           0x0F: "PORTABLE_DEVICE_MDI", 0x10: "GENERIC_PLAYER"}


def movs_r5(imm):
    return bytes([imm, 0x25])  # T1 MOVS Rd=r5, #imm8


def sites(source):
    """(address, stock bytes, patched bytes, why)"""
    return [
        (0x43ea26, bytes([0x2b, 0x2c, 0x2d, 0x2e]), bytes([0x2d, 0x2d, 0x2b, 0x2d]),
         "tbb cases 2..5: modes 2, 3, 5 -> 0x43ea7e, mode 4 -> 0x43ea7a"),
        (0x43ea7a, bytes.fromhex("00bf00bf00bf"), movs_r5(source) + bytes.fromhex("00e0") + movs_r5(PHONE),
         "movs r5,#0x%02x (mode 4); b.n 0x43ea80; movs r5,#0x11 (modes 2, 3, 5)" % source),
        (0x43ea8c, bytes.fromhex("1120"), bytes.fromhex("2846"), "movs r0,#0x11 -> mov r0,r5 (ActiveSource byte)"),
    ]


def patch(stock, source=0x10, guard=True):
    """The patched image (bytes) and a log, from the stock SW0317 radio.bin. Refuses anything else."""
    if hashlib.md5(stock).hexdigest() != STOCK_MD5:
        raise ValueError("not the stock SW0317 radio.bin (md5 %s)" % hashlib.md5(stock).hexdigest())
    if source not in SOURCES:
        raise ValueError("source 0x%02x is not one of %s" % (source, ", ".join("0x%02x" % s for s in SOURCES)))
    out, log = bytearray(stock), []
    for addr, old, new, why in sites(source):
        off = addr - FLASH
        if bytes(out[off:off + len(old)]) != old:
            raise ValueError("0x%x: %s, expected %s" % (addr, out[off:off + len(old)].hex(), old.hex()))
        out[off:off + len(new)] = new
        log.append("0x%x  %s -> %s  %s" % (addr, old.hex(), new.hex(), why))
    img = radio_bin.fix_crc(bytes(out), "pq")
    if guard:
        img, info = safe_boot.add(img, "pq")
        log.append("guard: %s" % (info,))
    return img, log


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("stock")
    ap.add_argument("out")
    ap.add_argument("--source", type=lambda s: int(s, 0), default=0x10, help="audioSource for mode 4 (default 0x10)")
    ap.add_argument("--no-guard", action="store_true", help="leave out the safe-boot guard (emulator tests only)")
    a = ap.parse_args(argv)
    try:
        img, log = patch(open(a.stock, "rb").read(), a.source, not a.no_guard)
    except ValueError as e:
        sys.exit("refusing: %s" % e)
    with open(a.out, "wb") as f:
        f.write(img)
    print("\n".join(log))
    print("mode %d -> audioSource 0x%02x (%s); %s, md5 %s" % (MODE, a.source, SOURCES[a.source], a.out,
                                                           hashlib.md5(img).hexdigest()))


if __name__ == "__main__":
    main(sys.argv[1:])
