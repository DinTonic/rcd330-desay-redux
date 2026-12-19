#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for patch_lint.py: the guarded stock image passes; every kind of dangerous patch fails.

usage: python3 -I tests/radio-bin/test_patch_lint.py [PQ0317_radio.bin] [--quick]
--quick skips the --emulate run (about a minute; needs unicorn: docker/mcu.Dockerfile).
The image: the argument, $RADIO_BIN, or firmware/extracted/radio.bin. $RADIO_BIN_MQB adds one check.
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "radio-bin"))
import radio_bin  # noqa: E402
import safe_boot  # noqa: E402
import patch_lint  # noqa: E402

args = [a for a in sys.argv[1:] if not a.startswith("--")]
PQ = args[0] if args else os.environ.get("RADIO_BIN") or os.path.join(ROOT, "firmware", "extracted", "radio.bin")
MQB = os.environ.get("RADIO_BIN_MQB", "")
QUICK = "--quick" in sys.argv
passed = failed = 0
FLASH = radio_bin.FLASH


def expect(name, cond, lines=()):
    global passed, failed
    if cond:
        passed += 1
        print("ok    " + name)
    else:
        failed += 1
        print("FAIL  " + name)
        for l in lines:
            if l.startswith(("FAIL", "WARN")):
                print("      " + l)


def patched(base, edits):
    d = bytearray(base)
    for addr, data in edits:
        off = addr - FLASH
        if off + len(data) > len(d):
            d += b"\xFF" * (off + len(data) - len(d))
        d[off:off + len(data)] = data
    return radio_bin.fix_crc(bytes(d), "pq")


def movw(rd, v, top=False):
    i, imm4, imm3, imm8 = (v >> 11) & 1, (v >> 12) & 0xF, (v >> 8) & 7, v & 0xFF
    return struct.pack("<HH", (0xF2C0 if top else 0xF240) | (i << 10) | imm4, (imm3 << 12) | (rd << 8) | imm8)


def run(name, image, want_fail, needle=None, stock=None, allow=False):
    L = patch_lint.lint(image, stock or STOCK, "pq", allow)
    hit = needle is None or any(needle in l for l in L.lines if l.startswith(("FAIL", "WARN")))
    expect("%s -> %s%s" % (name, "FAIL" if want_fail else "PASS", " (%s)" % needle if needle else ""), L.failed == want_fail and hit, L.lines)
    return L


if not os.path.exists(PQ):
    sys.exit("no stock SW0317 radio.bin at %r: pass its path, set RADIO_BIN, or run scripts/unpack_firmware.sh" % PQ)
STOCK = open(PQ, "rb").read()
G, info = safe_boot.add(STOCK, "pq")
END = FLASH + ((len(G) + 3) & ~3)                    # free space after the guard
LDR0 = b"\x00\x48\x70\x47"                           # ldr r0, [pc, #0]; bx lr; then the literal

run("stock against itself", STOCK, False)
run("stock with the guard", G, False)
run("guard + a harmless appended function", patched(G, [(END, b"\x01\x20\x70\x47")]), False)
L = run("guard + a nop over unprotected stock code (the audio handler)", patched(G, [(0x41A260, b"\x00\xbf")]), False)
expect("  ...and it is reported as overwriting stock bytes", any("overwrites stock bytes" in l for l in L.lines), L.lines)
run("no guard, harmless appended function", patched(STOCK, [(FLASH + len(STOCK), b"\x01\x20\x70\x47")]), True, "no safe-boot guard")
run("no guard with --allow-no-guard (bench only)", patched(STOCK, [(FLASH + len(STOCK), b"\x01\x20\x70\x47")]), False, "no safe-boot guard", allow=True)
run("loads GPBR0 (the bootloader's mailbox)", patched(G, [(END, LDR0 + struct.pack("<I", 0x400E1890))]), True, "GPBR")
run("loads EEFC_FCR (flash commands)", patched(G, [(END, LDR0 + struct.pack("<I", 0x400E0C04))]), True, "flash controller")
run("loads the bootloader API table", patched(G, [(END, LDR0 + struct.pack("<I", 0x400140))]), True, "bootloader")
run("builds WDT_MR with movw/movt", patched(G, [(END, movw(0, 0x1854) + movw(0, 0x400E, True) + b"\x70\x47\x00\xbf")]), True, "watchdog")
run("builds the bus matrix address (SWD pin setting)", patched(G, [(END, movw(1, 0x8114) + movw(1, 0x4008, True) + b"\x70\x47\x00\xbf")]), True, "bus matrix")
run("udf in new code", patched(G, [(END, b"\x00\xde\x70\x47")]), True, "udf")
run("branches into the bootloader", patched(G, [(END, safe_boot.bl_encode(END, 0x401000) + b"\x70\x47\x00\xbf")]), True, "outside the app")
run("changes a byte in the 0x54xx handler (escape hatch)", patched(G, [(0x433400, b"\x00\xbf")]), True, "0x54xx handler")
run("changes the SPI1 frame parser", patched(G, [(0x449f90, b"\x00\xbf")]), True, "frame parser")
run("changes the NMI vector", patched(G, [(0x408008, struct.pack("<I", 0x412A31))]), True, "vector table")
run("crash at the app's reset handler, even with the guard", patched(G, [(0x412A3C, b"\x00\xde")]), True, "reset handler")
run("a stock word changed to a GPBR address", patched(G, [(0x420100, struct.pack("<I", 0x400E1894))]), True, "GPBR")
run("svc in new code is flagged, not failed", patched(G, [(END, b"\x00\xdf\x70\x47")]), False, "svc")
damaged = bytearray(G)
damaged[info["guard"] - FLASH + 0x10] ^= 0xFF
run("a damaged guard counts as no guard", radio_bin.fix_crc(bytes(damaged), "pq"), True, "no safe-boot guard")
bad = bytearray(G)
bad[0x100] ^= 1
run("a changed bootloader", bytes(bad), True, "bootloader")
if MQB and os.path.exists(MQB):
    run("the MQB image against PQ stock", open(MQB, "rb").read(), True, "radio_bin")

if QUICK:
    print("skip  --emulate (--quick)")
else:
    try:
        import mcu_emu  # noqa: F401
        L = patch_lint.lint(G, STOCK, "pq")
        patch_lint.emulate(G, STOCK, L)
        expect("--emulate on the guarded image: escape hatch OK, same frames as stock", not L.failed and
               any("mcu_emu check" in l for l in L.lines) and any("same frames" in l for l in L.lines), L.lines)
    except ImportError as e:
        print("skip  --emulate: %s" % e)

print("\n%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
