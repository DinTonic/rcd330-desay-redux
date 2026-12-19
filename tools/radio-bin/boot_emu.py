#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""boot_emu.py: run the radio MCU's real bootloader on an image and see whether it starts the app.

The oracle behind radio_bin.py: instead of trusting our reading of the CRC rules, execute the stock
bootloader's own code (file 0x0-0x6000 of radio.bin, Cortex-M7 Thumb-2) in Unicorn, with the SAM V70
memory map and stubbed peripherals, and report whether control reaches the application's reset handler
(the bootloader accepted the image) or stays in the bootloader (it would wait for an update).

usage: boot_emu.py IMAGE [--flash-extra FILE@ADDR] [--max N] [--trace]
Needs unicorn and capstone (docker/mcu.Dockerfile has both). Nothing here touches hardware.

Peripherals are RAM with a read hook. A polling loop (the same few PCs reading the same MMIO word) is
broken by flipping the value that word returns, so the emulation keeps going without a model of each
peripheral; every flip is reported, so a run shows exactly what was faked.
"""
import struct
import sys
from collections import Counter, deque

from unicorn import (Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_CODE,
                     UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_UNMAPPED, UC_PROT_ALL)
from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS

FLASH, FLASH_SIZE = 0x400000, 0x100000
SRAM, SRAM_SIZE = 0x20400000, 0x60000
PERIPH = [(0x40000000, 0x100000)]   # peripherals and the system controller (0x400E0000-)
SCS = (0xE0000000, 0x100000)                              # NVIC, SysTick, SCB, MPU, cache control

NAMES = {0x400E0600: "PMC", 0x400E0800: "UART0", 0x400E0940: "CHIPID", 0x400E0A00: "UART1",
         0x400E0C00: "EEFC", 0x400E0E00: "PIOA", 0x400E1000: "PIOB", 0x400E1200: "PIOC",
         0x400E1400: "PIOD", 0x400E1600: "PIOE", 0x400E1800: "RSTC", 0x400E1810: "SUPC",
         0x400E1830: "RTT", 0x400E1850: "WDT", 0x400E1860: "RTC", 0x400E1890: "GPBR",
         0x40008000: "SPI0", 0x40058000: "SPI1", 0x40024000: "USART0", 0x40028000: "USART1",
         0x4002C000: "USART2", 0x40030000: "MCAN0", 0x40034000: "MCAN1", 0x4001C000: "TWIHS0",
         0x40088000: "MATRIX", 0x4000C000: "SSC", 0x40010000: "TC0", 0xE000E000: "SCS"}


def periph_name(a):
    best = None
    for base, n in NAMES.items():
        if base <= a < base + 0x200 and (best is None or base > best[0]):
            best = (base, n)
    return "%s+0x%x" % (best[1], a - best[0]) if best else "0x%08x" % a


class Emu:
    def __init__(self, image, extra=(), trace=False):
        self.trace = trace
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        flash = bytearray(b"\xFF" * FLASH_SIZE)
        flash[:len(image)] = image
        for blob, addr in extra:
            flash[addr - FLASH:addr - FLASH + len(blob)] = blob
        self.flash = flash
        for base, size in [(0, FLASH_SIZE), (FLASH, FLASH_SIZE)]:   # boot memory at 0 = flash (GPNVM1 = 1)
            uc.mem_map(base, size, UC_PROT_ALL)
            uc.mem_write(base, bytes(flash))
        uc.mem_map(0x20000000, 0x40000, UC_PROT_ALL)                # DTCM
        uc.mem_map(SRAM, SRAM_SIZE, UC_PROT_ALL)
        for base, size in PERIPH + [SCS]:
            uc.mem_map(base, size, UC_PROT_ALL)
        self.mmio = {}            # address -> value returned on read (when overridden)
        self.flips = []
        self.reads = Counter()
        self.first_reads = []
        self.recent = deque(maxlen=64)
        self.writes = []
        self.pc_hist = deque(maxlen=4096)
        uc.hook_add(UC_HOOK_MEM_READ, self.on_read, begin=0x40000000, end=0x5FFFFFFF)
        uc.hook_add(UC_HOOK_MEM_READ, self.on_read, begin=0xE0000000, end=0xE00FFFFF)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.on_write, begin=0x40000000, end=0x5FFFFFFF)
        uc.hook_add(UC_HOOK_MEM_UNMAPPED, self.on_unmapped)
        self.cs = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
        # The first instruction executed in the application region, and how we got there.
        self.entry = None
        uc.hook_add(UC_HOOK_CODE, self.on_app, begin=FLASH + 0x8000, end=FLASH + max(len(image), 0x8001) - 1)
        # Things the chip reports from the start: EEFC ready, PMC clocks/PLL locked, chip id of a V70Q20.
        self.defaults = {
            0x400E0C08: 0x1,                 # EEFC_FSR.FRDY
            0x400E0668: 0x0003000B | 0x100,  # PMC_SR: MOSCXTS, LOCKA, MCKRDY, MOSCSELS, MOSCRCS
            0x400E0940: 0xA1220E00,          # CHIPID_CIDR (SAM V70Q20; not checked by our code)
        }

    def on_read(self, uc, access, addr, size, value, data):
        if addr not in self.reads:
            self.first_reads.append((uc.reg_read(UC_ARM_REG_PC), addr))
        self.reads[addr] += 1
        self.recent.append(addr)
        v = self.mmio.get(addr, self.defaults.get(addr))
        if v is not None:
            uc.mem_write(addr, struct.pack("<I", v & 0xFFFFFFFF)[:size] if size <= 4 else bytes(size))

    def on_write(self, uc, access, addr, size, value, data):
        self.writes.append((uc.reg_read(UC_ARM_REG_PC), addr, size, value))
        if addr == 0x400E0C04:   # EEFC_FCR: an erase or write command
            print("  EEFC command 0x%08x (FCMD 0x%02x, FARG 0x%x) from 0x%08x" % (
                value, value & 0xFF, (value >> 8) & 0xFFFF, uc.reg_read(UC_ARM_REG_PC)))

    def on_app(self, uc, addr, size, data):
        if self.entry is None:
            regs = [uc.reg_read(r) for r in (UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_R1)]
            self.entry = (addr, regs)
            uc.emu_stop()

    def on_unmapped(self, uc, access, addr, size, value, data):
        print("  unmapped access 0x%08x (size %d) at pc 0x%08x" % (addr, size, uc.reg_read(UC_ARM_REG_PC)))
        return False

    def disasm(self, addr, n=6):
        try:
            code = bytes(self.uc.mem_read(addr & ~1, 4 * n))
        except UcError:
            return "unmapped"
        return "; ".join("%x: %s %s" % (i.address, i.mnemonic, i.op_str) for i in self.cs.disasm(code, addr, n))

    def run(self, stop_at, max_insns=200_000_000, chunk=200_000):
        uc = self.uc
        sp, pc = struct.unpack_from("<2I", self.flash, 0)
        uc.reg_write(UC_ARM_REG_SP, sp)
        pc_now = pc
        done = 0
        stuck_rounds = 0
        while done < max_insns:
            try:
                uc.emu_start(pc_now | 1, 0xFFFFFFFF, count=chunk)
            except UcError as e:
                pc_now = uc.reg_read(UC_ARM_REG_PC)
                return "fault", "%s at 0x%08x (%s)" % (e, pc_now, self.disasm(pc_now, 3))
            done += chunk
            pc_now = uc.reg_read(UC_ARM_REG_PC)
            if self.entry:
                pc, (sp, lr, r0, r1) = self.entry
                return "app", "first app instruction 0x%08x, SP 0x%08x, LR 0x%08x (called from %s)" % (
                    pc, sp, lr, self.disasm((lr & ~1) - 4, 2) if FLASH <= lr < FLASH + 0x6000 else "outside the bootloader")
            # Polling loop? The PC sits in a small window and the reads keep hitting a few MMIO words.
            window = Counter(self.recent)
            if window:
                addr, hits = window.most_common(1)[0]
                if hits >= 32:
                    cur = struct.unpack("<I", bytes(uc.mem_read(addr, 4)))[0]
                    new = 0 if cur else 0xFFFFFFFF
                    if self.flips.count(addr) >= 3:
                        stuck_rounds += 1
                        if stuck_rounds > 20:
                            return "loop", "pc 0x%08x polling %s (%s)" % (pc_now, periph_name(addr), self.disasm(pc_now, 4))
                    else:
                        self.mmio[addr] = new
                        self.flips.append(addr)
                        print("  poll at pc 0x%08x on %s: now reads 0x%08x" % (pc_now, periph_name(addr), new))
                    self.recent.clear()
            if self.trace:
                print("  ... %d M insns, pc 0x%08x" % (done // 1_000_000, pc_now))
        return "budget", "pc 0x%08x after %d instructions (%s)" % (pc_now, done, self.disasm(pc_now, 4))


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__.split("usage:", 1)[1].split("Needs", 1)[0].strip())
    image = open(argv[1], "rb").read()
    extra, max_insns, trace = [], 200_000_000, False
    args = iter(argv[2:])
    for a in args:
        if a == "--flash-extra":
            f, at = next(args).split("@")
            extra.append((open(f, "rb").read(), int(at, 16)))
        elif a == "--max":
            max_insns = int(next(args))
        elif a == "--trace":
            trace = True
    app_reset = struct.unpack_from("<I", image, 0x8004)[0] & ~1
    print("image %s: bootloader reset 0x%08x, app reset 0x%08x" % (argv[1], struct.unpack_from("<I", image, 4)[0], app_reset))
    emu = Emu(image, extra, trace)
    # The app is entered at its reset handler; any PC inside the app's code also counts as "started the app".
    end = 0x400000 + len(image)
    verdict, where = emu.run(lambda pc: pc == app_reset or 0x408000 <= pc < end, max_insns)
    if "--log-mmio" in argv:
        for pc, a in emu.first_reads:
            v = struct.unpack("<I", bytes(emu.uc.mem_read(a & ~3, 4)))[0]
            print("  read %-14s at pc 0x%08x x%d (now 0x%08x)" % (periph_name(a), pc, emu.reads[a], v))
        for pc, a, size, v in emu.writes[:400]:
            if a == 0x400E1890 or 0x400E1890 <= a < 0x400E18B0 or 0x400E1800 <= a < 0x400E1810:
                print("  write %-13s = 0x%08x at pc 0x%08x" % (periph_name(a), v, pc))
    print("faked peripheral reads: %s" % (", ".join(sorted({periph_name(a) for a in emu.flips})) or "none"))
    print("VERDICT %s %s" % ({"app": "BOOTS-APP", "loop": "STAYS-IN-BOOTLOADER", "budget": "STAYS-IN-BOOTLOADER",
                              "fault": "FAULT"}[verdict], where))
    return 0 if verdict == "app" else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
