#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""patch_lint.py: check a patched radio.bin against stock before it goes anywhere near a unit.

The gates of docs/radio-mcu.md in one command:
  1. radio_bin.py check --against STOCK: right car, known bootloader, CRCs, nothing below 0x8000 changed.
  2. The safe-boot guard (safe_boot.py) is there and intact, byte for byte. Without it a crash in the patch
     cannot be fixed without SWD; that is a FAIL unless --allow-no-guard.
  3. Every changed byte outside the CRC fields and the verified guard is disassembled and checked:
       - nothing may touch the flash controller, the bootloader's mailbox or the app's GPBR record, the
         reset/supply controller, the watchdogs, the bus matrix (it holds the SWD pin setting), the SoC link
         (SPI1), or call the bootloader's API;
       - no udf/bkpt; svc, interrupt masking, wfi/wfe and other system-register writes are flagged;
       - branches must land in the app, on an instruction;
       - the vector table and the code the escape hatch runs (the SPI link, the command router, the 0x54xx
         handler, the bootloader call, the fault handlers, the RTX kernel) must not change;
       - overwritten stock code is listed with the places that still call into it.
  4. With --emulate (needs unicorn): mcu_emu.py's escape-hatch check on the patched image, and the frames the
     app sends to the SoC compared with stock's.
Static checks catch what the patch says; only 4 shows what it does. Neither replaces the bench.

usage: patch_lint.py IMAGE --against STOCK --platform pq [--allow-no-guard] [--emulate]
Needs capstone (and unicorn for --emulate: docker/mcu.Dockerfile has both). Read-only.
"""
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # python3 -I leaves our own folder out
import radio_bin  # noqa: E402
import safe_boot  # noqa: E402
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS, CS_GRP_JUMP, CS_GRP_CALL  # noqa: E402
from capstone.arm import ARM_OP_IMM, ARM_OP_MEM, ARM_OP_REG  # noqa: E402

FLASH, APP = radio_bin.FLASH, radio_bin.APP

# Addresses a patch has no business with. (lo, hi, name, FAIL or WARN)
DANGER = [
    (0x400000, 0x406000, "the bootloader", "FAIL"),
    (0x400E0C00, 0x400E0E00, "the flash controller (EEFC)", "FAIL"),
    (0x400E1800, 0x400E1830, "the reset and supply controllers (RSTC/SUPC)", "FAIL"),
    (0x400E1850, 0x400E1860, "the watchdog (WDT)", "FAIL"),
    (0x400E1890, 0x400E18B0, "GPBR (bootloader mailbox, the app's record, the guard's counter)", "FAIL"),
    (0x400E1900, 0x400E1910, "the reinforced watchdog (RSWDT)", "FAIL"),
    (0x40088000, 0x40088200, "the bus matrix (CCFG_SYSIO holds the SWD pin setting)", "FAIL"),
    (0x40058000, 0x40058100, "SPI1, the link to the SoC", "FAIL"),
    (0xE000ED0C, 0xE000ED10, "AIRCR (system reset)", "FAIL"),
    (0x40078000, 0x40079000, "XDMAC (channels 3/4 carry the SoC link)", "WARN"),
    (0x40030000, 0x40038000, "the CAN controller (MCAN): what reaches the car's bus", "WARN"),
    (0x400E1200, 0x400E1400, "PIOC (SoC power PC4/PC5, link pins PC25/PC29)", "WARN"),
    (0xE000ED00, 0xE000ED90, "the system control block", "WARN"),
    (0xE000E180, 0xE000E200, "NVIC interrupt disable", "WARN"),
]

# Code the escape hatch runs, by stock image: entry points; each one's whole function is protected.
# Found by reading the stock app; all seen running in mcu_emu.py.
PROTECTED = {"2167757e445f9fde6d02f9b841ccb96f": {
    0x412A30: "reset handler", 0x4081CC: "RTX SVC", 0x40826C: "RTX PendSV", 0x4082D0: "RTX SysTick",
    0x40F5F8: "HardFault", 0x410DDC: "MemManage", 0x4090D0: "BusFault", 0x4150C8: "UsageFault",
    0x42E6B4: "MCU reset", 0x42EA36: "command router", 0x433250: "0x54xx handler", 0x433394: "0x5413 case",
    0x4333FA: "0x5414 case", 0x441EEC: "bootloader call (0x5413)", 0x432E34: "fault handler",
    0x431068: "power event post", 0x42E99C: "send (channel 0)", 0x42E9E8: "send (channel 1)",
    0x449A0C: "SPI1 init", 0x449C00: "link up (PC25 low)", 0x449C24: "link down (PC25 high)", 0x449C38: "SPI1 set-up",
    0x449C84: "link rings", 0x449D9C: "link reset", 0x449E10: "frame builder", 0x449F8C: "frame parser",
    0x44A264: "frame dedup", 0x44A3D4: "RX timeout", 0x44A410: "TX done", 0x44A540: "TX state machine",
    0x44A7A4: "dispatch", 0x44A7E8: "ACK builder", 0x44A814: "PC25 interrupt", 0x44CE8C: "XDMAC channel set-up",
    0x44CF00: "XDMAC transfer start", 0x4137CE: "XDMAC interrupt",
}}

_cs = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
_cs.detail = True


def insns(d, start, end):
    a = start
    out = []
    while a < end:
        got = list(_cs.disasm(d[a - FLASH:a - FLASH + 4], a, 1))
        if not got:
            out.append((a, None))
            a += 2
            continue
        out.append((a, got[0]))
        a += got[0].size
    return out


def is_return(i):
    if i.mnemonic in ("bx",) and i.op_str == "lr":
        return True
    if i.mnemonic.startswith("pop") and "pc" in i.op_str:
        return True
    if i.mnemonic.startswith("ldr") and i.op_str.startswith("pc"):
        return True
    return False


def branch_target(i):
    """Immediate target of a branch or call, else None."""
    if i.group(CS_GRP_JUMP) or i.group(CS_GRP_CALL):
        for op in i.operands:
            if op.type == ARM_OP_IMM:
                return op.imm
    return None


def func_extent(d, start, limit=0x1800):
    """[start, end) of the function at start: sweep forward until a return past every forward branch,
    following tbb/tbh jump tables (their size comes from the cmp #n that guards them)."""
    a, far = start, start
    end = start + limit
    last_cmp = None
    while a < end:
        got = list(_cs.disasm(d[a - FLASH:a - FLASH + 4], a, 1))
        if not got:
            a += 2
            continue
        i = got[0]
        if i.mnemonic.startswith("cmp") and len(i.operands) == 2 and i.operands[1].type == ARM_OP_IMM:
            last_cmp = i.operands[1].imm
        t = branch_target(i)
        if t is not None and start <= t < start + limit and not i.group(CS_GRP_CALL):
            far = max(far, t)
        if i.mnemonic in ("tbb", "tbh"):
            n = (last_cmp or 0) + 1
            w = 1 if i.mnemonic == "tbb" else 2
            base = a + 4
            for k in range(n):
                e = d[base - FLASH + k * w] if w == 1 else struct.unpack_from("<H", d, base - FLASH + 2 * k)[0]
                far = max(far, base + 2 * e)
            a = (base + n * w + 1) & ~1
            continue
        nxt = a + i.size
        uncond = (i.mnemonic in ("b", "b.w") and t is not None and not (start <= t < start + limit))
        if (is_return(i) or uncond) and nxt > far:
            return start, nxt
        a = nxt
    return start, end


def containing(d, addr):
    """The function holding addr: the nearest push {.., lr} before it whose extent covers it."""
    for back in range(0, 0x600, 2):
        a = addr - back
        h = struct.unpack_from("<H", d, a - FLASH)[0]
        h2 = struct.unpack_from("<H", d, a - FLASH + 2)[0]
        if (h & 0xFF00) == 0xB500 or (h == 0xE92D and h2 & 0x4000):
            s, e = func_extent(d, a)
            if s <= addr < e:
                return s, e
    return func_extent(d, addr)


def danger_of(v):
    for lo, hi, name, level in DANGER:
        if lo <= v < hi:
            return level, name
    return None


class Lint:
    def __init__(self):
        self.lines, self.failed = [], False

    def ok(self, m): self.lines.append("ok    " + m)
    def warn(self, m): self.lines.append("WARN  " + m)

    def fail(self, m):
        self.lines.append("FAIL  " + m)
        self.failed = True

    def say(self, level, m):
        (self.fail if level == "FAIL" else self.warn)(m)


def ranges_of(idx):
    out = []
    for i in idx:
        if out and i <= out[-1][1] + 1:
            out[-1][1] = i
        else:
            out.append([i, i])
    return [(FLASH + a, FLASH + b + 1) for a, b in out]


def lint(d, stock, platform, allow_no_guard=False):
    L = Lint()
    r = radio_bin.check(d, platform, stock)
    for line in r.lines:
        if line.startswith("FAIL"):
            L.fail("radio_bin: " + line[6:])
    if r.failed:
        return L
    L.ok("radio_bin check --against stock passes")
    if d == stock:
        L.ok("identical to stock: nothing to lint")
        return L

    skip = set(radio_bin.DERIVED)                                   # CRC fields, complements, byte sum
    has_guard, msg = safe_boot.verify(d, stock)
    if has_guard:
        L.ok("safe-boot guard: " + msg)
        g = (struct.unpack_from("<I", d, APP + 4)[0] & ~1) - FLASH
        skip |= set(range(g, g + len(safe_boot.GUARD))) | set(range(APP + 4, APP + 8))
        site = int(msg.rsplit("healthy point 0x", 1)[1].split()[0], 16) - FLASH
        skip |= set(range(site, site + 4))
    elif allow_no_guard:
        L.warn("no safe-boot guard (%s): a crash in this patch can only be fixed over SWD" % msg)
    else:
        L.fail("no safe-boot guard (%s). Add it with safe_boot.py add, or pass --allow-no-guard for bench-only images" % msg)

    n = max(len(d), len(stock))
    changed = [i for i in range(APP, n) if i not in skip and (d[i] if i < len(d) else None) != (stock[i] if i < len(stock) else None)]
    if not changed:
        L.ok("nothing changed beyond the guard and the CRC fields")
        return L
    protected = {}
    for a, name in sorted(PROTECTED.get(hashlib.md5(stock).hexdigest(), {}).items()):
        span = containing(stock, a)
        protected[span] = protected[span] + " / " + name if span in protected else name
    if not protected:
        L.warn("no list of protected functions for this stock image: the escape-hatch code is not guarded statically")

    end_stock = FLASH + len(stock)
    for lo, hi in ranges_of(changed):
        where = "0x%x-0x%x" % (lo, hi)
        if hi <= end_stock:
            old = stock[lo - FLASH:hi - FLASH]
            kind = "cave (was all 0x%02x)" % old[0] if old in (b"\xFF" * len(old), b"\0" * len(old)) else "overwrites stock bytes"
        else:
            kind = "appended after the stock image" if lo >= end_stock else "overwrites the stock end and appends"
        L.ok("changed %s (%d bytes): %s" % (where, hi - lo, kind))
        if lo < FLASH + APP + 0x140:
            L.fail("%s: changes the app's vector table" % where)
        for (fs, fe), name in protected.items():
            if lo < fe and hi > fs:
                L.fail("%s: changes the %s (0x%x-0x%x), which the escape hatch runs" % (where, name, fs, fe))
        # who in stock still points into overwritten bytes?
        if hi <= end_stock and kind == "overwrites stock bytes":
            refs = []
            for a in range(FLASH + APP, end_stock - 3, 2):
                if lo <= a < hi:
                    continue
                t = safe_boot.bl_decode(stock, a)
                if t is not None and lo < t < hi:
                    refs.append("bl at 0x%x -> 0x%x" % (a, t))
            for a in range(APP, len(stock) - 3, 4):
                if lo <= FLASH + a < hi:
                    continue
                v = struct.unpack_from("<I", stock, a)[0] & ~1
                if lo < v < hi:
                    refs.append("word at 0x%x = 0x%x" % (FLASH + a, v))
            if refs:
                L.warn("%s: stock code still points into the overwritten bytes: %s%s" % (where, ", ".join(refs[:4]), " ..." if len(refs) > 4 else ""))
        # data: changed words that are addresses
        for a in range(lo & ~3, hi, 4):
            if a + 4 > FLASH + len(d):
                break
            new = struct.unpack_from("<I", d, a - FLASH)[0]
            old = struct.unpack_from("<I", stock, a - FLASH)[0] if a + 4 <= end_stock else None
            dg = danger_of(new)
            if dg and new != old:
                L.say(dg[0], "%s: word at 0x%x is now 0x%08x, an address in %s" % (where, a, new, dg[1]))
            if old is not None and old != new and danger_of(old):
                L.warn("%s: word at 0x%x was 0x%08x (%s), stock code may use it" % (where, a, old, danger_of(old)[1]))
        # code: disassemble the new bytes (a little context on both sides)
        regs = {}
        for a, i in insns(d, max(FLASH + APP, (lo - 4) & ~1), min(FLASH + len(d), hi + 4)):
            if i is None:
                if lo <= a < hi:
                    L.warn("%s: 0x%x does not decode as Thumb (data?)" % (where, a))
                continue
            if not (lo <= a < hi or lo < a + i.size <= hi):
                continue
            m = i.mnemonic.split(".")[0]
            text = "0x%x %s %s" % (a, i.mnemonic, i.op_str)
            if m in ("udf", "bkpt"):
                L.fail("%s: %s (faults on the chip)" % (where, text))
            elif m in ("svc", "wfi", "wfe", "cpsid", "cpsie") or (m in ("msr",) and any(k in i.op_str for k in ("primask", "basepri", "faultmask", "control", "msp", "psp"))):
                L.warn("%s: %s (system instruction: check it)" % (where, text))
            if m == "ldr" and len(i.operands) == 2 and i.operands[1].type == ARM_OP_MEM and i.reg_name(i.operands[1].mem.base) == "pc":
                la = ((a + 4) & ~3) + i.operands[1].mem.disp
                if FLASH <= la < FLASH + len(d) - 3:
                    v = struct.unpack_from("<I", d, la - FLASH)[0]
                    dg = danger_of(v) or (("FAIL", "the bootloader API") if 0x400140 <= v < 0x400154 else None)
                    if dg:
                        L.say(dg[0], "%s: %s loads 0x%08x, an address in %s" % (where, text, v, dg[1]))
            if m in ("movw", "movt") and len(i.operands) == 2 and i.operands[1].type == ARM_OP_IMM:
                rn = i.reg_name(i.operands[0].reg)
                v = i.operands[1].imm & 0xFFFF
                regs[rn] = (regs.get(rn, 0) & 0xFFFF0000 | v) if m == "movw" else (regs.get(rn, 0) & 0xFFFF | v << 16)
                if m == "movt":
                    dg = danger_of(regs[rn])
                    if dg:
                        L.say(dg[0], "%s: %s builds 0x%08x, an address in %s" % (where, text, regs[rn], dg[1]))
            t = branch_target(i)
            if t is not None:
                if not (FLASH + APP <= t < FLASH + len(d)):
                    L.fail("%s: %s branches outside the app (0x%x)" % (where, text, t))
                elif not list(_cs.disasm(d[t - FLASH:t - FLASH + 4], t, 1)):
                    L.fail("%s: %s branches to 0x%x, which is not an instruction" % (where, text, t))
    return L


def emulate(d, stock, L):
    try:
        import mcu_emu
    except ImportError as e:
        L.fail("--emulate: %s (needs unicorn and capstone: docker/mcu.Dockerfile)" % e)
        return
    ok, lines = mcu_emu.check_hatch(d)
    for line in lines:
        if line.startswith("FAIL"):
            L.fail("mcu_emu: " + line[6:])
    if ok:
        L.ok("mcu_emu check: the patched app runs, takes 0x5413, and the bootloader then waits for an update")
    frames = []
    for img in (stock, d):
        b = mcu_emu.Board(img)
        m = mcu_emu.run_boots(b, [mcu_emu.NORMAL_SOC], ms=2500)[0]
        frames.append([(c, x) for t, c, x in m.link.received])
    if frames[0] == frames[1]:
        L.ok("the app sends the SoC the same frames as stock in the first 2.5 s (%d)" % len(frames[0]))
    else:
        L.warn("the app's frames to the SoC differ from stock's: stock %s / patched %s" % (
            " ".join("%04x" % c for c, x in frames[0][:8]), " ".join("%04x" % c for c, x in frames[1][:8])))


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__.split("usage:", 1)[1].split("Needs", 1)[0].strip())
    args, opts, flags = [], {}, set()
    it = iter(argv[1:])
    for a in it:
        if a in ("--allow-no-guard", "--emulate"):
            flags.add(a)
        elif a.startswith("--"):
            opts[a[2:]] = next(it, None)
        else:
            args.append(a)
    if not args or not opts.get("against") or opts.get("platform") not in radio_bin.PROJECT:
        sys.exit("usage: patch_lint.py IMAGE --against STOCK --platform pq|mqb [--allow-no-guard] [--emulate]")
    d, stock = open(args[0], "rb").read(), open(opts["against"], "rb").read()
    L = lint(d, stock, opts["platform"], "--allow-no-guard" in flags)
    if "--emulate" in flags and not L.failed:
        emulate(d, stock, L)
    print("\n".join(L.lines))
    print("RESULT %s" % ("FAIL" if L.failed else "PASS"))
    return 1 if L.failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
