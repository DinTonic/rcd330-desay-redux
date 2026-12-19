#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for safe_boot.py: the guard is built right, and in mcu_emu.py (the real bootloader and app) it turns a
crash loop into update mode while leaving the escape hatch (0x5413) working.

usage: python3 -I tests/radio-bin/test_safe_boot.py [PQ0317_radio.bin] [--quick]
--quick skips the emulator runs (they need unicorn and take about a minute: docker/mcu.Dockerfile).
The image: the argument, $RADIO_BIN, or firmware/extracted/radio.bin. $RADIO_BIN_MQB adds the MQB checks.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "radio-bin"))
import radio_bin  # noqa: E402
import safe_boot  # noqa: E402

args = [a for a in sys.argv[1:] if not a.startswith("--")]
PQ = args[0] if args else os.environ.get("RADIO_BIN") or os.path.join(ROOT, "firmware", "extracted", "radio.bin")
MQB = os.environ.get("RADIO_BIN_MQB", "")
QUICK = "--quick" in sys.argv
passed = failed = 0


def expect(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print("ok    " + name)
    else:
        failed += 1
        print("FAIL  " + name + (("\n      " + str(detail)) if detail else ""))


def refused(fn):
    try:
        fn()
    except SystemExit as e:
        return str(e)
    return None


if not os.path.exists(PQ):
    sys.exit("no stock SW0317 radio.bin at %r: pass its path, set RADIO_BIN, or run scripts/unpack_firmware.sh" % PQ)
stock = open(PQ, "rb").read()

# ---- static -------------------------------------------------------------------------------------------
if shutil.which("clang"):
    tmp = tempfile.mkdtemp(prefix="guard-asm.")
    s, o = os.path.join(tmp, "g.s"), os.path.join(tmp, "g.o")
    open(s, "w").write(safe_boot.GUARD_SRC)
    r = subprocess.run(["clang", "-target", "thumbv7em-none-eabi", "-mcpu=cortex-m7", "-c", s, "-o", o], capture_output=True)
    if r.returncode == 0:
        e = open(o, "rb").read()
        shoff, = struct.unpack_from("<I", e, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from("<HHH", e, 0x2E)
        secs = [struct.unpack_from("<10I", e, shoff + i * shentsize) for i in range(shnum)]
        names = secs[shstrndx]
        text = next(sh for sh in secs if e[names[4] + sh[0]:].split(b"\0", 1)[0] == b".text")
        expect("the embedded guard bytes are GUARD_SRC assembled by clang", e[text[4]:text[4] + text[5]] == safe_boot.GUARD)
    else:
        print("skip  clang cannot assemble Thumb here")
else:
    print("skip  no clang: the embedded guard bytes are not re-assembled")

for at, target in [(0x4332C6, 0x430FD4), (0x461F30, 0x408000), (0x408000, 0x4FFFFE)]:
    expect("BL 0x%x -> 0x%x encodes and decodes" % (at, target),
           safe_boot.bl_decode(b"\0" * (at - 0x400000) + safe_boot.bl_encode(at, target), at) == target)
expect("the stock 0x4332c6 is BL 0x430fd4 (the 0x5401 {03} handling)", safe_boot.bl_decode(stock, 0x4332C6) == 0x430FD4)

guarded, info = safe_boot.add(stock, "pq")
r = radio_bin.check(guarded, "pq", stock)
expect("guarded image passes radio_bin check --against stock", not r.failed, [l for l in r.lines if l.startswith("FAIL")])
expect("the guard sits after the image, 4-byte aligned, in the last region", info["guard"] == 0x400000 + ((len(stock) + 15) & ~15)
       and info["guard"] % 4 == 0 and len(guarded) < 0x80000)
ok, msg = safe_boot.verify(guarded, stock)
expect("verify finds the guard and checks it against stock (%s)" % msg, ok, msg)
expect("verify on stock says there is no guard", not safe_boot.verify(stock)[0])
changed = [i for i in range(len(stock)) if stock[i] != guarded[i]]
crc = radio_bin.DERIVED                                             # CRCs, their complements, the byte sum
expect("only the reset vector, the healthy call and the CRC fields change inside the stock bytes",
       all(i in crc or 0x8004 <= i < 0x8008 or 0x332C6 <= i < 0x332CA for i in changed), ["0x%x" % i for i in changed[:8]])
expect("adding the guard twice is refused", refused(lambda: safe_boot.add(guarded, "pq")))
bad = bytearray(stock)
bad[0x100] ^= 1
expect("an image with a changed bootloader is refused", refused(lambda: safe_boot.add(bytes(bad), "pq")))
if MQB and os.path.exists(MQB):
    expect("the MQB image is refused for pq", refused(lambda: safe_boot.add(open(MQB, "rb").read(), "pq")))
broken = bytearray(guarded)
broken[info["guard"] - 0x400000 + 0x20] ^= 0xFF
expect("verify notices a damaged guard", not safe_boot.verify(bytes(broken))[0])
g7 = bytearray(guarded)
struct.pack_into("<I", g7, info["guard"] - 0x400000 + safe_boot.OFF["lit_gpbr"], 0x400E1890)
expect("verify notices a guard pointed at GPBR0 (the bootloader's mailbox)", not safe_boot.verify(bytes(g7))[0])

# ---- in the emulator ----------------------------------------------------------------------------------
if QUICK:
    print("skip  emulator runs (--quick)")
else:
    try:
        import mcu_emu as M
    except ImportError as e:
        print("skip  emulator runs: %s (needs unicorn: docker/mcu.Dockerfile)" % e)
        M = None
    if M:
        def gpbr1(gpbr0, status):
            low = status & 0xFFFF
            return low | radio_bin.crc16(struct.pack("<I", gpbr0) + struct.pack("<H", low)) << 16

        expect("GPBR1 CRC as the bootloader writes it (seen in mcu_emu: 395399cc -> 8ef60000)", gpbr1(0x395399CC, 0) == 0x8EF60000)
        size = struct.pack("<I", len(guarded))
        to_update = M.NORMAL_SOC + [(100, 0x5413, b"\x00\x10"), (200, 0x5411, b"\x00" + size)]

        def crash_loop(image, gpbr=None, boots=4, wdt_scale=1.0, first_reset=0):
            b = M.Board(image, gpbr=gpbr)
            return M.run_boots(b, [M.NORMAL_SOC] * (boots - 1) + [to_update], ms=1500, wdt_scale=wdt_scale, first_reset=first_reset)

        def tripped_at(boots):
            for n, m in enumerate(boots, 1):
                if any(a[1] == "request-update" for a in m.api_calls):
                    return n
            return None

        def update_ok(m):
            return (m.app_entered is None and m.update_mode is not None and m.soc.power_ons
                    and any(c == 0x5110 and d[:4] == b"\x00\x60\x00\x00" for t, c, d in m.link.received))

        b = M.Board(stock)
        boots = M.run_boots(b, [M.NORMAL_SOC + [(300, 0x5413, b"\x00\x10")], to_update], ms=3000)
        touched = sorted({int(e.split()[0][4:]) for m in boots for t, e in m.events if e.startswith("GPBR")})
        expect("stock (app boot and update-mode boot) writes only GPBR0-3: GPBR7 is free for the guard (%s)" % touched,
               len(boots) == 2 and touched and max(touched) <= 3, touched)

        ok, lines = M.check_hatch(guarded)
        expect("guarded: the escape hatch still works (mcu_emu check)", ok, [l for l in lines if l.startswith("FAIL")])

        b = M.Board(guarded)
        boots = M.run_boots(b, [M.NORMAL_SOC + [(400, 0x5413, b"\x00\x10")]], ms=2500)
        m = boots[0]
        expect("guarded: the app reaches the healthy point and the counter is 0 again before 0x5413",
               any("SoC>MCU 0x5413" in e for t, e in m.events) and m.gpbr_after[7] == 0, "GPBR7 %08x" % m.gpbr_after[7])

        def crash(image, at, insn=b"\x00\xde"):
            d = bytearray(image)
            d[at - 0x400000:at - 0x400000 + len(insn)] = insn
            return bytes(d)

        early = crash(guarded, 0x412A3C)                      # after VTOR: the app's own HardFault handler resets
        boots = crash_loop(early)
        expect("crash after VTOR: counts 1, 2, then trips at boot 3", tripped_at(boots) == 3 and
               [m.gpbr_after[7] for m in boots[:2]] == [0x5AFE0001, 0x5AFE0002], [(m.end[0], "%08x" % m.gpbr_after[7]) for m in boots])
        expect("crash after VTOR: boot 4 is the bootloader in update mode, SoC powered, asking for the header",
               len(boots) == 4 and update_ok(boots[3]))

        first = crash(guarded, 0x412A30)                      # first instruction: the bootloader's fault handler resets
        boots = crash_loop(first)
        expect("crash at the app's first instruction: trips at boot 3, update mode at boot 4",
               tripped_at(boots) == 3 and len(boots) == 4 and update_ok(boots[3]), [m.end for m in boots])

        hang = crash(guarded, 0x412A3C, b"\xfe\xe7")          # b . : only the watchdog ends it
        boots = crash_loop(hang, wdt_scale=0.05)
        expect("hang (watchdog, period scaled x0.05): trips at boot 3, update mode at boot 4",
               tripped_at(boots) == 3 and [m.end[0] for m in boots[:2]] == ["watchdog", "watchdog"] and update_ok(boots[3]),
               [m.end for m in boots])

        stale = [0, 0, 0, 0, 0, 0, 0, 0x5AFE0002]
        boots = crash_loop(early, gpbr=stale, boots=2, first_reset=3)
        expect("count 2 and a software reset: the next crash start trips at once", tripped_at(boots) == 1, [m.gpbr_after for m in boots])
        boots = crash_loop(early, gpbr=stale, first_reset=1)
        expect("count 2 but a wake from backup: a clean start, counts from 0 (trips at boot 3)", tripped_at(boots) == 3,
               [(m.end[0], "%08x" % m.gpbr_after[7]) for m in boots])
        after_update = [0, gpbr1(0, 0x5A55), 0, 0, 0, 0, 0, 0x5AFE0002]
        boots = crash_loop(early, gpbr=after_update, first_reset=3)
        expect("first start after a successful update counts from 0, and a crashing app that never clears the "
               "status still trips at boot 3", tripped_at(boots) == 3, [(m.end[0], "%08x" % m.gpbr_after[7]) for m in boots])

        b = M.Board(guarded)
        quiet = []
        for n in range(4):          # the MCU wakes from backup mode, the SoC is never started, it sleeps again
            m = M.Mcu(b, ms=500, script=(), rstc_type=1)
            m.run()
            quiet.append(m)
        expect("four wake cycles without the SoC (no healthy point) never trip the guard",
               not any(a[1] == "request-update" for m in quiet for a in m.api_calls) and b.gpbr[7] == 0x5AFE0001,
               "GPBR7 %08x" % b.gpbr[7])

        unguarded = crash(stock, 0x412A3C)
        boots = crash_loop(unguarded, boots=4)
        expect("without the guard the same crash never reaches update mode (why the guard exists)",
               tripped_at(boots) is None and not any(m.update_mode is not None for m in boots), [m.end for m in boots])

print("\n%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
