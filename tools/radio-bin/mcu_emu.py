#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""mcu_emu.py: run the radio MCU's real firmware (bootloader, then the app) in Unicorn, across resets.

boot_emu.py answers one question: does the bootloader start the app? This goes further. It runs the app
itself on an emulated SAM V70 (Cortex-M7, the Keil RTX kernel that the app uses), with a small model of
the interrupt controller and the peripherals the link to the SoC needs, so a patched app can be checked for
the one property that keeps it recoverable by software: it must reach its main loop and still hand over to
the bootloader when the SoC sends 0x5413.

usage:
  mcu_emu.py check IMAGE [--ms N] [--trace]      the escape-hatch check; exit 0 = ESCAPE-HATCH-OK
  mcu_emu.py run IMAGE [--boots N] [--ms N] [--inject-5413-at MS] [gpbrI=HEX ...] [--uart] [--trace]

check: boot 1, the app runs, the SoC opens the link and sends 0x5401 {03 00}, then 0x5413 {00 10}; the app
must answer, call the bootloader API [0x400140] and reset. Boot 2: the bootloader must keep the app stopped,
power the SoC, and after 0x5413 and 0x5411 ask for the image header (0x5110 {0x6000, 0xD4}). It also fails
on CPU faults, flash erase/write/lock/GPNVM commands, or GPBR0/1 written by anything but bootloader code.
Stock 0317 passes in about 20 s.

What it models (everything else is RAM; a polling loop on a peripheral word is broken by flipping the
value, as in boot_emu.py, and every flip is reported). Peripherals are in mcu_periph.py:
  - Cortex-M exceptions: SVC, PendSV, SysTick and NVIC interrupts, with priorities, PRIMASK/BASEPRI,
    FP frames; exception return through EXC_RETURN. Interrupts are taken between chunks of 4000
    instructions, outside IT blocks. A CPU fault enters HardFault; a fault inside it is a lockup.
  - Double-precision FP in software (mcu_fpdp.py): Unicorn's M7 has no FPv5-DP; the app uses a few.
  - Flash: writes into the flash address space fill the EEFC latch only; EUS/WUS/STUS/SPUS on the user
    signature; every erase/write/lock/GPNVM command is recorded as dangerous.
  - Resets: RSTC_CR and AIRCR.SYSRESETREQ, and the watchdog (reset default 16 s; set once by WDT_MR), end
    the boot; run_boots() starts the next one from the bootloader with RSTC_SR.RSTTYP set. GPBR and the
    external EEPROM survive resets, as on the board.
  - Timers TC0-3, UARTs (the app's debug log on UART0 is captured), PIO pins and edge interrupts, I2C with
    a blank 24Cxx at 0x57 (everything else NACKs: tuner, LED driver), XDMAC.
  - The SoC end of the SPI link (mcu_periph.SocLink and Soc): the SoC boots when the MCU raises PC5, opens
    the link (PC25 low) 200 ms later and sends its script; frames are cut into the kernel driver's 8-byte
    packets; MCU frames are reassembled and ACKed.
Also in mcu_periph.py, in part: MCAN (filters, FIFOs, TX buffers) with a scripted car on the bus, and the tuner's
RDS reads. Not modelled: the audio chips, ADC values, real timing (1 ms = 60000 instructions here).
Needs unicorn and capstone (docker/mcu.Dockerfile has both). Nothing here touches hardware.
"""
import hashlib
import os
import struct
import sys
from collections import Counter, deque

from unicorn import (Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_INTR,
                     UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_UNMAPPED, UC_HOOK_CODE, UC_HOOK_INSN_INVALID, UC_PROT_ALL)
from unicorn.arm_const import (UC_ARM_REG_PC, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_R1,
                               UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_XPSR, UC_ARM_REG_IPSR,
                               UC_ARM_REG_CONTROL, UC_ARM_REG_PRIMASK, UC_ARM_REG_BASEPRI, UC_ARM_REG_FAULTMASK,
                               UC_ARM_REG_MSP, UC_ARM_REG_PSP, UC_ARM_REG_S0, UC_ARM_REG_FPSCR,
                               UC_CPU_ARM_CORTEX_M7)
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # python3 -I leaves our own folder out
import mcu_periph  # noqa: E402
import mcu_fpdp  # noqa: E402

FLASH, FLASH_SIZE = 0x400000, 0x100000
DTCM, DTCM_SIZE = 0x20000000, 0x40000
SRAM, SRAM_SIZE = 0x20400000, 0x60000
PERIPH = (0x40000000, 0x100000)
SCS = (0xE0000000, 0x100000)
EXC_PAGE = 0xFFFFF000            # EXC_RETURN fetches land here
SCRATCH = 0x1FFF0000             # a page for helper instructions (CLREX)

GPBR = 0x400E1890
RSTC_CR, RSTC_SR = 0x400E1800, 0x400E1804
ICSR, VTOR, AIRCR, SHPR = 0xE000ED04, 0xE000ED08, 0xE000ED0C, 0xE000ED18
SYST_CSR = 0xE000E010
NVIC_ISER, NVIC_ICER, NVIC_ISPR, NVIC_ICPR, NVIC_IPR = 0xE000E100, 0xE000E180, 0xE000E200, 0xE000E280, 0xE000E400
EXCP_SWI, EXCP_EXCEPTION_EXIT = 2, 8
# The bootloader's update-mode main, by bootloader (sha256 of 0x0-0x6000). PQ BOOT_2016.09.18 (0317 and 0358).
UPDATE_MAIN = {"188dcad32e7858a7f65a5ddc1e0c0ac31ac991b3ac06e3d9f61ed91dae346175": 0x400EBC}
SVC, PENDSV, SYSTICK, HARDFAULT = 11, 14, 15, 3

NAMES = {0x40000000: "HSMCI", 0x40004000: "SSC", 0x40008000: "SPI0", 0x4000C000: "TC0", 0x40010000: "TC1",
         0x40014000: "TC2", 0x40018000: "TWIHS0", 0x4001C000: "TWIHS1", 0x40020000: "PWM0", 0x40024000: "USART0",
         0x40028000: "USART1", 0x4002C000: "USART2", 0x40030000: "MCAN0", 0x40034000: "MCAN1", 0x40038000: "USBHS",
         0x4003C000: "AFEC0", 0x40040000: "DACC", 0x40044000: "ACC", 0x40048000: "ICM", 0x4004C000: "ISI",
         0x40050000: "GMAC", 0x40054000: "TC3", 0x40058000: "SPI1", 0x4005C000: "PWM1", 0x40060000: "TWIHS2",
         0x40064000: "AFEC1", 0x40068000: "MLB", 0x4006C000: "AES", 0x40070000: "TRNG", 0x40078000: "XDMAC",
         0x4007C000: "QSPI", 0x40080000: "SMC", 0x40084000: "SDRAMC", 0x40088000: "MATRIX", 0x400E0400: "UTMI",
         0x400E0600: "PMC", 0x400E0800: "UART0", 0x400E0940: "CHIPID", 0x400E0A00: "UART1", 0x400E0C00: "EEFC",
         0x400E0E00: "PIOA", 0x400E1000: "PIOB", 0x400E1200: "PIOC", 0x400E1400: "PIOD", 0x400E1600: "PIOE",
         0x400E1800: "RSTC", 0x400E1810: "SUPC", 0x400E1830: "RTT", 0x400E1850: "WDT", 0x400E1860: "RTC",
         0x400E1890: "GPBR", 0x400E1900: "RSWDT", 0x400E1A00: "UART2", 0x400E1C00: "UART3", 0x400E1E00: "UART4"}


def periph_name(a):
    best = None
    for base, n in NAMES.items():
        if base <= a and (best is None or base > best[0]):
            best = (base, n)
    if a >= 0xE0000000:
        return "SCS+0x%x" % (a - 0xE000E000)
    return "%s+0x%x" % (best[1], a - best[0]) if best else "0x%08x" % a


class BootEnd(Exception):
    pass


class Board:
    """State that survives a reset: flash contents, GPBR, and a log."""

    def __init__(self, image, gpbr=None, extra=()):
        self.flash = bytearray(b"\xFF" * FLASH_SIZE)
        self.flash[:len(image)] = image
        for blob, addr in extra:
            self.flash[addr - FLASH:addr - FLASH + len(blob)] = blob
        self.image_len = len(image)
        self.gpbr = list(gpbr or [0] * 8)
        self.eeprom = bytearray(b"\xFF" * 0x10000)     # the external 24Cxx: blank, survives resets


class Mcu:
    """One boot: a fresh core and fresh peripherals, from the bootloader's reset vector."""

    def __init__(self, board, ms=3000, insns_per_ms=60_000, script=(), trace=False, rstc_type=0, inputs=None, wdt_scale=1.0):
        self.board, self.trace = board, trace
        self.ms_budget, self.ipm = ms, insns_per_ms
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M7)      # FPv5 with double precision, as on the SAM V70
        for base, size in [(0, FLASH_SIZE), (FLASH, FLASH_SIZE)]:
            uc.mem_map(base, size, UC_PROT_ALL)
            uc.mem_write(base, bytes(board.flash))
        for base, size in [(DTCM, DTCM_SIZE), (SRAM, SRAM_SIZE), PERIPH, SCS, (EXC_PAGE, 0x1000), (SCRATCH, 0x1000)]:
            uc.mem_map(base, size, UC_PROT_ALL)
        uc.mem_write(SCRATCH, b"\xbf\xf3\x2f\x8f")          # clrex
        for i, v in enumerate(board.gpbr):
            uc.mem_write(GPBR + 4 * i, struct.pack("<I", v))
        uc.mem_write(RSTC_SR, struct.pack("<I", rstc_type << 8))
        self.cs = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
        # peripheral defaults: things the chip reports from the start
        self.defaults = {
            0x400E0C08: 0x1,                 # EEFC_FSR.FRDY
            0x400E0668: 0x0003000B | 0x100 | 0x20000 | 0x10000,   # PMC_SR: oscillators, PLLA, MCK ready
            0x400E0940: 0xA1220E00,          # CHIPID_CIDR
        }
        self.mmio = {}
        self.flips, self.recent = [], deque(maxlen=64)
        self.reads, self.first_reads = Counter(), []
        self.events = []                     # (ms, text)
        self.pending, self.active = set(), []
        self.nvic_en = set()
        self.ms = 0
        self.insns = 0
        self.end = None                      # (kind, detail)
        self.api_calls = []                  # bootloader API calls from the app
        self.stop_reason = None
        self.flash_cmds, self.danger = [], []
        self.schedule = []                   # (ms, fn(mcu)) run from the millisecond tick
        uc.hook_add(UC_HOOK_MEM_READ, self.on_read, begin=0x40000000, end=0x5FFFFFFF)
        uc.hook_add(UC_HOOK_MEM_READ, self.on_scs_read, begin=0xE000E000, end=0xE000EFFF)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.on_write, begin=0x40000000, end=0x5FFFFFFF)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.on_scs_write, begin=0xE000E000, end=0xE000EFFF)
        uc.hook_add(UC_HOOK_MEM_UNMAPPED, self.on_unmapped)
        uc.hook_add(UC_HOOK_INTR, self.on_intr)
        uc.hook_add(UC_HOOK_INSN_INVALID, self.on_invalid)
        self.fpdp_count, self.fpdp_error = 0, None
        # Writes into the flash address space only fill the EEFC's page latch; they never change flash.
        self.latch, self.dirty, self.user_sig, self.stus = {}, [], bytearray(b"\xFF" * 512), False
        for base in (0, FLASH):
            uc.hook_add(UC_HOOK_MEM_WRITE, self.on_flash_write, begin=base, end=base + FLASH_SIZE - 1)
        # the bootloader API table: calls into it from outside the bootloader are logged
        self.api = {struct.unpack_from("<I", board.flash, 0x140 + 4 * i)[0] & ~1: i for i in range(5)}
        for a in self.api:
            uc.hook_add(UC_HOOK_CODE, self.on_api, begin=a, end=a)
        default_inputs = {("A", 0): 1, ("A", 2): 1, ("C", 25): 1}   # wake inputs present; SoC link not enabled yet
        default_inputs.update(inputs or {})
        self.periph = mcu_periph.default_models(default_inputs, board.eeprom, script, wdt_scale)
        self.pio = next(p for p in self.periph if isinstance(p, mcu_periph.Pio))
        self.uart = next(p for p in self.periph if isinstance(p, mcu_periph.Uarts))
        self.link = next(p for p in self.periph if isinstance(p, mcu_periph.SocLink))
        self.soc = next(p for p in self.periph if isinstance(p, mcu_periph.Soc))
        self.can = next(p for p in self.periph if isinstance(p, mcu_periph.Mcan))
        self.car = next(p for p in self.periph if isinstance(p, mcu_periph.Car))
        self.irq_logged = set()
        self.svc_count, self.faults, self.mailbox_writes = 0, [], []
        # Where the bootloader hands over: whatever the app's reset vector points at.
        self.app_entry = struct.unpack_from("<I", board.flash, 0x8004)[0] & ~1
        self.app_entered = None
        uc.hook_add(UC_HOOK_CODE, self.on_app_entry, begin=self.app_entry, end=self.app_entry)
        self.update_mode = None
        if UPDATE_MAIN.get(hashlib.sha256(bytes(board.flash[:0x6000])).hexdigest()):
            a = UPDATE_MAIN[hashlib.sha256(bytes(board.flash[:0x6000])).hexdigest()]
            uc.hook_add(UC_HOOK_CODE, self.on_update_main, begin=a, end=a)

    # ---- logging -------------------------------------------------------------------------------------
    def log(self, text, quiet=False):
        self.events.append((self.ms, text))
        if self.trace and (not quiet or self.trace == "all"):
            print("  [%6d ms] %s" % (self.ms, text))

    def disasm(self, addr, n=4):
        try:
            code = bytes(self.uc.mem_read(addr & ~1, 4 * n))
        except UcError:
            return "unmapped"
        return "; ".join("%x: %s %s" % (i.address, i.mnemonic, i.op_str) for i in self.cs.disasm(code, addr & ~1, n))

    def pend_irq(self, n):
        # No emu_stop() here: from a memory hook it makes Unicorn run the same instruction again.
        # Pending interrupts are taken at the next chunk boundary.
        self.pending.add(16 + n)

    def word(self, a):
        return struct.unpack("<I", bytes(self.uc.mem_read(a, 4)))[0]

    def put(self, a, v):
        self.uc.mem_write(a, struct.pack("<I", v & 0xFFFFFFFF))

    # ---- hooks ---------------------------------------------------------------------------------------
    def on_app_entry(self, uc, addr, size, data):
        if self.app_entered is None:
            self.app_entered = self.ms
            self.log("bootloader starts the app at 0x%08x" % addr)

    def on_update_main(self, uc, addr, size, data):
        if self.update_mode is None:
            self.update_mode = self.ms
            self.log("bootloader enters update mode (0x%08x)" % addr)

    def pc_now(self):
        return self.uc.reg_read(UC_ARM_REG_PC)

    def on_api(self, uc, addr, size, data):
        lr = uc.reg_read(UC_ARM_REG_LR)
        if not (FLASH <= lr < FLASH + 0x6000 or lr < 0x6000):
            name = ["request-update", "boot-version", "last-update-ok", "last-update-failed", "clear-mailbox"][self.api[addr]]
            self.api_calls.append((self.ms, name, lr))
            self.log("app calls bootloader API [0x%x] %s from 0x%08x" % (0x400140 + 4 * self.api[addr], name, lr & ~1))

    def on_read(self, uc, access, addr, size, value, data):
        if addr not in self.reads:
            self.first_reads.append((uc.reg_read(UC_ARM_REG_PC), addr))
        self.reads[addr] += 1
        self.recent.append(addr)
        for p in self.periph:
            if not p.covers(addr):
                continue
            v = p.read(self, addr)
            if v is not None:
                uc.mem_write(addr, struct.pack("<I", v & 0xFFFFFFFF)[:size])
                return
        v = self.mmio.get(addr, self.defaults.get(addr))
        if v is not None:
            uc.mem_write(addr, struct.pack("<I", v & 0xFFFFFFFF)[:size])

    def on_write(self, uc, access, addr, size, value, data):
        if addr == RSTC_CR and (value >> 24) == 0xA5 and value & 1:
            self.finish("reset", "software reset (RSTC_CR=0x%08x) from 0x%08x" % (value, uc.reg_read(UC_ARM_REG_PC)))
        elif GPBR <= addr < GPBR + 32:
            pc = uc.reg_read(UC_ARM_REG_PC)
            n = (addr - GPBR) // 4
            if n < 2:
                self.mailbox_writes.append((self.ms, n, value & 0xFFFFFFFF, pc))
            self.log("GPBR%d = 0x%08x (pc 0x%08x)" % (n, value & 0xFFFFFFFF, pc), quiet=n in (2, 3))
        elif addr == 0x400E0C04 and (value >> 24) == 0x5A:
            self.eefc(value & 0xFF, (value >> 8) & 0xFFFF)
        for p in self.periph:
            if p.covers(addr):
                p.write(self, addr, size, value & 0xFFFFFFFF)

    def on_flash_write(self, uc, access, addr, size, value, data):
        off = addr & (FLASH_SIZE - 1)
        for i in range(size):
            self.latch[(off + i) & 0x1FF] = (value >> (8 * i)) & 0xFF
        self.dirty.append((addr, size))     # undone at the next EEFC command or chunk boundary

    def flash_view(self):
        view = bytearray(self.board.flash)
        if self.stus:
            view[:512] = self.user_sig
        return view

    def restore_flash(self):
        view = self.flash_view()
        for addr, size in self.dirty:
            off = addr & (FLASH_SIZE - 1)
            self.uc.mem_write(addr, bytes(view[off:off + size]))
        self.dirty = []

    def eefc(self, cmd, arg):
        names = {0x00: "GETD", 0x01: "WP", 0x02: "WPL", 0x03: "EWP", 0x04: "EWPL", 0x05: "EA", 0x07: "EPA",
                 0x08: "SLB", 0x09: "CLB", 0x0A: "GLB", 0x0B: "SGPB", 0x0C: "CGPB", 0x0D: "GGPB", 0x0E: "STUI",
                 0x0F: "SPUI", 0x10: "GCALB", 0x11: "ES", 0x12: "WUS", 0x13: "EUS", 0x14: "STUS", 0x15: "SPUS"}
        name = names.get(cmd, "0x%02x" % cmd)
        self.flash_cmds.append((self.ms, name, arg))
        self.log("EEFC %s arg 0x%x (pc 0x%08x)" % (name, arg, self.uc.reg_read(UC_ARM_REG_PC)))
        self.restore_flash()
        if cmd == 0x13:
            self.user_sig[:] = b"\xFF" * 512
        elif cmd == 0x12:
            for o, b in self.latch.items():
                self.user_sig[o] &= b
        elif cmd in (0x14, 0x15):
            self.stus = cmd == 0x14
            view = self.flash_view()
            for base in (0, FLASH):
                self.uc.mem_write(base, bytes(view[:512]))
        elif cmd in (0x01, 0x02, 0x03, 0x04, 0x05, 0x07, 0x08, 0x09, 0x0B, 0x0C, 0x11):
            self.danger.append((self.ms, name, arg, self.uc.reg_read(UC_ARM_REG_PC)))
        if cmd in (0x01, 0x03, 0x12):
            self.latch = {}

    def on_scs_read(self, uc, access, addr, size, value, data):
        if NVIC_ISER <= addr < NVIC_ISER + 0x40 or NVIC_ICER <= addr < NVIC_ICER + 0x40:
            base = NVIC_ISER if addr < NVIC_ICER else NVIC_ICER
            i = (addr - base) // 4
            m = sum(1 << (n - 32 * i) for n in self.nvic_en if 32 * i <= n < 32 * i + 32)
            uc.mem_write(addr & ~3, struct.pack("<I", m))
        elif addr & ~3 == ICSR:
            v = (1 << 28 if PENDSV in self.pending else 0) | (1 << 26 if SYSTICK in self.pending else 0)
            v |= self.active[-1] if self.active else 0
            uc.mem_write(ICSR, struct.pack("<I", v))

    def on_scs_write(self, uc, access, addr, size, value, data):
        value &= 0xFFFFFFFF
        if addr == ICSR:
            if value & (1 << 28): self.pending.add(PENDSV)
            if value & (1 << 27): self.pending.discard(PENDSV)
            if value & (1 << 26): self.pending.add(SYSTICK)
            if value & (1 << 25): self.pending.discard(SYSTICK)
        elif addr == AIRCR and (value >> 16) == 0x05FA and value & 4:
            self.finish("reset", "system reset request (AIRCR) from 0x%08x" % uc.reg_read(UC_ARM_REG_PC))
        elif NVIC_ISER <= addr < NVIC_ISER + 0x40:
            for b in range(32):
                if value >> b & 1:
                    n = 32 * ((addr - NVIC_ISER) // 4) + b
                    if n not in self.irq_logged:
                        self.irq_logged.add(n)
                        self.log("IRQ%d enabled" % n)
                    self.nvic_en.add(n)
        elif NVIC_ICER <= addr < NVIC_ICER + 0x40:
            for b in range(32):
                if value >> b & 1:
                    self.nvic_en.discard(32 * ((addr - NVIC_ICER) // 4) + b)
        elif NVIC_ISPR <= addr < NVIC_ISPR + 0x40:
            for b in range(32):
                if value >> b & 1:
                    self.pending.add(16 + 32 * ((addr - NVIC_ISPR) // 4) + b)
        elif NVIC_ICPR <= addr < NVIC_ICPR + 0x40:
            for b in range(32):
                if value >> b & 1:
                    self.pending.discard(16 + 32 * ((addr - NVIC_ICPR) // 4) + b)

    def on_unmapped(self, uc, access, addr, size, value, data):
        self.log("unmapped access 0x%08x (size %d) at pc 0x%08x" % (addr, size, uc.reg_read(UC_ARM_REG_PC)))
        return False

    def on_invalid(self, uc, data):
        # Unicorn's M7 has no double-precision FPU; mcu_fpdp does those few instructions in software.
        pc = uc.reg_read(UC_ARM_REG_PC)
        try:
            n = mcu_fpdp.emulate(uc, pc)
        except mcu_fpdp.NotVfp:
            return False
        except mcu_fpdp.Unsupported as e:
            self.fpdp_error = str(e)
            return False
        uc.reg_write(UC_ARM_REG_PC, (pc + n) | 1)
        self.fpdp_count += 1
        return True

    def on_intr(self, uc, intno, data):
        self.stop_reason = intno
        uc.emu_stop()

    def finish(self, kind, detail):
        # emu_stop() from a memory hook re-runs the instruction; harmless here, the boot is over.
        if self.end is None:
            self.end = (kind, detail)
            self.log("%s: %s" % (kind, detail))
        self.uc.emu_stop()

    # ---- exceptions ----------------------------------------------------------------------------------
    def prio(self, exc):
        if exc == HARDFAULT:
            return -1
        if exc < 16:
            if exc < 4:
                return -2
            return self.uc.mem_read(SHPR + exc - 4, 1)[0]
        return self.uc.mem_read(NVIC_IPR + exc - 16, 1)[0]

    def exec_prio(self):
        p = 256
        for e in self.active:
            p = min(p, self.prio(e))
        bp = self.uc.reg_read(UC_ARM_REG_BASEPRI) & 0xFF
        if bp:
            p = min(p, bp)
        if self.uc.reg_read(UC_ARM_REG_PRIMASK) & 1:
            p = min(p, 0)
        if self.uc.reg_read(UC_ARM_REG_FAULTMASK) & 1:
            p = min(p, -1)
        return p

    def next_pending(self):
        cand = [e for e in self.pending if e < 16 or (e - 16) in self.nvic_en]
        if not cand:
            return None
        e = min(cand, key=lambda x: (self.prio(x), x))
        return e if self.prio(e) < self.exec_prio() else None

    def enter(self, exc, ret_pc):
        uc = self.uc
        ipsr = uc.reg_read(UC_ARM_REG_IPSR) & 0x1FF
        control = uc.reg_read(UC_ARM_REG_CONTROL)
        thread = ipsr == 0
        psp = thread and bool(control & 2)
        fp = bool(control & 4)                     # FPCA: an FP context is live
        sp = uc.reg_read(UC_ARM_REG_SP)
        xpsr = uc.reg_read(UC_ARM_REG_XPSR)
        regs = [uc.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_LR)]
        frame = struct.pack("<8I", *regs, ret_pc & ~1, (xpsr & ~0x1FF & ~(1 << 9)) | ipsr)
        if fp:
            frame += b"".join(struct.pack("<I", uc.reg_read(UC_ARM_REG_S0 + i)) for i in range(16))
            frame += struct.pack("<2I", uc.reg_read(UC_ARM_REG_FPSCR), 0)
        if (sp - len(frame)) & 4:
            sp -= 4
            frame = frame[:28] + struct.pack("<I", struct.unpack_from("<I", frame, 28)[0] | (1 << 9)) + frame[32:]
        sp -= len(frame)
        uc.mem_write(sp, frame)
        uc.reg_write(UC_ARM_REG_SP, sp)
        if psp:
            uc.reg_write(UC_ARM_REG_CONTROL, control & ~2 & ~4)
        elif fp:
            uc.reg_write(UC_ARM_REG_CONTROL, control & ~4)
        exc_return = 0xFFFFFFE1 | (0 if fp else 0x10) | (0x8 if thread else 0) | (0x4 if psp else 0)
        uc.reg_write(UC_ARM_REG_IPSR, exc)
        uc.reg_write(UC_ARM_REG_LR, exc_return)
        uc.emu_start(SCRATCH | 1, 0, count=1)     # CLREX: exception entry clears the exclusive monitor
        self.pending.discard(exc)
        self.active.append(exc)
        handler = self.word((self.word(VTOR) & ~0x7F) + 4 * exc)
        if handler in (0, 0xFFFFFFFF):
            raise BootEnd(("fault", "exception %d has no handler" % exc))
        return handler

    def leave(self, exc_return):
        uc = self.uc
        if not self.active:
            raise BootEnd(("fault", "exception return 0x%08x outside any exception" % exc_return))
        self.active.pop()
        psp = bool(exc_return & 4)
        thread = bool(exc_return & 8)
        fp = not (exc_return & 0x10)
        uc.reg_write(UC_ARM_REG_IPSR, 0)
        control = uc.reg_read(UC_ARM_REG_CONTROL)
        if psp:
            uc.reg_write(UC_ARM_REG_CONTROL, control | 2)
        sp = uc.reg_read(UC_ARM_REG_SP)
        r0, r1, r2, r3, r12, lr, pc, xpsr = struct.unpack("<8I", bytes(uc.mem_read(sp, 32)))
        size = 32
        if fp:
            fr = bytes(uc.mem_read(sp + 32, 72))
            for i in range(16):
                uc.reg_write(UC_ARM_REG_S0 + i, struct.unpack_from("<I", fr, 4 * i)[0])
            uc.reg_write(UC_ARM_REG_FPSCR, struct.unpack_from("<I", fr, 64)[0])
            size += 72
        if xpsr & (1 << 9):
            size += 4
        uc.reg_write(UC_ARM_REG_SP, sp + size)
        for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_LR), (r0, r1, r2, r3, r12, lr)):
            uc.reg_write(r, v)
        uc.reg_write(UC_ARM_REG_XPSR, xpsr | (1 << 24))
        uc.reg_write(UC_ARM_REG_IPSR, (xpsr & 0x1FF) if not thread else 0)
        control = uc.reg_read(UC_ARM_REG_CONTROL)
        uc.reg_write(UC_ARM_REG_CONTROL, (control | 4) if fp else (control & ~4))
        return pc

    # ---- run -----------------------------------------------------------------------------------------
    def run(self, chunk=4_000):
        uc = self.uc
        sp, pc = struct.unpack_from("<2I", self.board.flash, 0)
        uc.reg_write(UC_ARM_REG_MSP, sp)
        uc.reg_write(UC_ARM_REG_SP, sp)
        pc |= 1
        since_tick = 0
        try:
            while self.end is None:
                # interrupts are taken between chunks, never inside an IT block
                if self.pending:
                    xpsr = uc.reg_read(UC_ARM_REG_XPSR)
                    if not (xpsr & 0x0600FC00):
                        e = self.next_pending()
                        if e is not None:
                            pc = self.enter(e, pc) | 1
                self.stop_reason = None
                try:
                    uc.emu_start(pc, 0xFFFFFFFF, count=chunk)
                except UcError as err:
                    # A CPU fault: on the chip it is a HardFault (the enabled fault handlers are not modelled).
                    # A fault inside the HardFault handler locks the core up, and only the watchdog gets it out.
                    pcf = uc.reg_read(UC_ARM_REG_PC)
                    what = "%s at 0x%08x (%s)%s" % (err, pcf, self.disasm(pcf, 3), "; " + self.fpdp_error if self.fpdp_error else "")
                    self.faults.append((self.ms, what))
                    self.fpdp_error = None
                    if HARDFAULT in self.active:
                        raise BootEnd(("lockup", "fault in the fault handler: " + what))
                    self.log("CPU fault -> HardFault: " + what)
                    pc = self.enter(HARDFAULT, pcf) | 1
                    continue
                pc = uc.reg_read(UC_ARM_REG_PC) | 1
                if self.end:
                    break
                if self.dirty:
                    self.restore_flash()
                r = self.stop_reason
                if r == EXCP_SWI:
                    self.svc_count += 1
                    pc = self.enter(SVC, pc) | 1
                elif r == EXCP_EXCEPTION_EXIT:
                    pc = self.leave(pc) | 1          # the PC holds EXC_RETURN without its Thumb bit
                elif r is not None and r not in (EXCP_SWI, EXCP_EXCEPTION_EXIT):
                    if r in (0x10001, 0x10002, 9, 11):     # WFI/WFE/halt: skip to the next tick
                        since_tick = self.ipm
                    else:
                        what = "CPU exception %d at 0x%08x (%s)" % (r, pc, self.disasm(pc, 3))
                        self.faults.append((self.ms, what))
                        if HARDFAULT in self.active:
                            raise BootEnd(("lockup", what))
                        pc = self.enter(HARDFAULT, pc) | 1
                ran = chunk if r is None else chunk // 8
                self.insns += ran
                since_tick += ran
                while since_tick >= self.ipm:
                    since_tick -= self.ipm
                    self.ms += 1
                    self.tick()
                if self.ms >= self.ms_budget:
                    raise BootEnd(("timeout", "still running after %d ms, pc 0x%08x (%s)" % (self.ms, pc, self.disasm(pc, 3))))
                # polling loop on one peripheral word?
                window = Counter(self.recent)
                if window and not self.active:
                    addr, hits = window.most_common(1)[0]
                    if hits >= 48:
                        cur = self.word(addr & ~3)
                        if self.flips.count(addr) < 3:
                            self.mmio[addr] = 0 if cur else 0xFFFFFFFF
                            self.flips.append(addr)
                            self.log("poll at pc 0x%08x on %s: now reads 0x%08x" % (pc, periph_name(addr), self.mmio[addr]))
                        self.recent.clear()
        except BootEnd as e:
            self.end = e.args[0]
            self.log("%s: %s" % self.end)
        # GPBR back to the board: it survives the reset
        self.board.gpbr = [self.word(GPBR + 4 * i) for i in range(8)]
        self.gpbr_after = list(self.board.gpbr)
        return self.end

    def at(self, ms, fn):
        self.schedule.append((ms, fn))
        self.schedule.sort(key=lambda x: x[0])

    def tick(self):
        while self.schedule and self.schedule[0][0] <= self.ms:
            self.schedule.pop(0)[1](self)
        if self.word(SYST_CSR) & 1:
            self.put(SYST_CSR, self.word(SYST_CSR) | 0x10000)
            if self.word(SYST_CSR) & 2:
                self.pending.add(SYSTICK)
        for p in self.periph:
            p.tick(self)


RESET_TYPE = {"reset": 3, "watchdog": 2, "lockup": 2}     # RSTC_SR.RSTTYP the next boot sees
NORMAL_SOC = [(0, 0x5401, b"\x03\x00")]                   # powermgr: "SoC ready"


def run_boots(board, scripts, ms=3000, trace=False, wdt_scale=1.0, stop=None, first_reset=0):
    """Boot the board repeatedly. scripts[i] is the SoC script for boot i (the last one repeats).
    A boot ends with a reset (software, watchdog, lockup), or with a timeout, which ends the run."""
    boots = []
    rtype = first_reset
    i = 0
    while i < len(scripts):
        m = Mcu(board, ms=ms, script=scripts[min(i, len(scripts) - 1)], trace=trace, rstc_type=rtype, wdt_scale=wdt_scale)
        if trace:
            print("--- boot %d (GPBR %s)" % (i + 1, " ".join("%08x" % g for g in board.gpbr)))
        end = m.run()
        boots.append(m)
        if end[0] not in RESET_TYPE or (stop and stop(m)):
            break
        rtype = RESET_TYPE[end[0]]
        i += 1
    return boots


def summary(m, n):
    kind, detail = m.end
    lines = ["boot %d: %s (%s)" % (n, kind, detail[:150])]
    if m.app_entered is not None:
        lines.append("  app started at %d ms; RTX kernel calls: %d; UART lines: %d" % (m.app_entered, m.svc_count, len(m.uart.lines)))
    elif m.update_mode is not None:
        lines.append("  stayed in the bootloader: update mode at %d ms" % m.update_mode)
    else:
        lines.append("  the app was not started")
    if m.soc.power_ons:
        lines.append("  SoC powered at %s ms" % ", ".join(str(t) for t in m.soc.power_ons))
    for t, cmd, data in m.link.received[:12]:
        lines.append("  %6d ms MCU>SoC 0x%04x %s" % (t, cmd, data.hex(" ")))
    for t, name, lr in m.api_calls:
        lines.append("  %6d ms bootloader API %s (from 0x%08x)" % (t, name, lr & ~1))
    for t, what in m.faults[:3]:
        lines.append("  %6d ms FAULT %s" % (t, what))
    return lines


def check_hatch(image, ms=3000, trace=False):
    """The property a patched app must keep: it runs, takes the SoC's 0x5413, and the bootloader then waits
    for an update. Returns (ok, report lines)."""
    board = Board(image)
    size = struct.pack("<I", len(image))
    scripts = [
        NORMAL_SOC + [(300, 0x5413, b"\x00\x10")],                                   # boot 1: the app
        NORMAL_SOC + [(100, 0x5413, b"\x00\x10"), (200, 0x5411, b"\x00" + size)],   # boot 2: the bootloader
    ]
    boots = run_boots(board, scripts, ms=ms, trace=trace)
    out, ok = [], True

    def need(cond, text):
        nonlocal ok
        out.append(("ok    " if cond else "FAIL  ") + text)
        ok &= bool(cond)

    for n, m in enumerate(boots, 1):
        out += summary(m, n)
    b1 = boots[0]
    need(b1.app_entered is not None, "boot 1: the bootloader starts the app")
    need(b1.svc_count > 0, "boot 1: the app starts its RTX kernel")
    need(not b1.faults, "boot 1: no CPU faults")
    replies = [c for t, c, d in b1.link.received]
    need(replies, "boot 1: the app answers the SoC on the SPI link (%s)" % " ".join("0x%04x" % c for c in replies[:6]))
    need(any(name == "request-update" for t, name, lr in b1.api_calls), "boot 1: on 0x5413 the app asks the bootloader for update mode (API 0x400140)")
    bad = [w for w in b1.mailbox_writes if not (FLASH <= w[3] < FLASH + 0x6000)]
    need(not bad, "boot 1: the bootloader mailbox (GPBR0/1) is written only by bootloader code%s" % (
        "" if not bad else ": written from " + ", ".join("0x%08x" % w[3] for w in bad[:3])))
    danger = [d for d in b1.danger]
    need(not danger, "boot 1: no flash erase/write/lock/GPNVM commands%s" % ("" if not danger else ": " + ", ".join("%s at %d ms" % (d[1], d[0]) for d in danger[:3])))
    need(b1.end[0] == "reset", "boot 1: the app resets the MCU")
    need(len(boots) > 1, "a second boot happened")
    if len(boots) > 1:
        b2 = boots[1]
        need(b2.app_entered is None, "boot 2: the bootloader keeps the app stopped")
        need(b2.update_mode is not None or b2.app_entered is None, "boot 2: the bootloader is in update mode")
        need(b2.soc.power_ons, "boot 2: the bootloader powers the SoC")
        req = [d for t, c, d in b2.link.received if c == 0x5110]
        need(req and req[0][:4] == b"\x00\x60\x00\x00", "boot 2: after 0x5413 and 0x5411 the bootloader asks for the image header (0x5110 %s)" % (req[0].hex(" ") if req else "never sent"))
    return ok, out


def main(argv):
    if len(argv) < 3 or argv[1] not in ("run", "check"):
        sys.exit(__doc__.split("usage:", 1)[1].split("What it models", 1)[0].rstrip())
    image = open(argv[2], "rb").read()
    opts = argv[3:]
    ms = int(opts[opts.index("--ms") + 1]) if "--ms" in opts else 3000
    trace = "all" if "--trace-all" in opts else ("--trace" in opts)
    if argv[1] == "check":
        ok, lines = check_hatch(image, ms=ms, trace=trace)
        print("\n".join(lines))
        print("VERDICT %s" % ("ESCAPE-HATCH-OK" if ok else "ESCAPE-HATCH-BROKEN"))
        return 0 if ok else 1
    board = Board(image)
    for o in opts:
        if o.startswith("gpbr") and "=" in o:
            k, v = o[4:].split("=")
            board.gpbr[int(k)] = int(v, 16)
    nboots = int(opts[opts.index("--boots") + 1]) if "--boots" in opts else 1
    script = list(NORMAL_SOC)
    if "--inject-5413-at" in opts:
        script.append((int(opts[opts.index("--inject-5413-at") + 1]), 0x5413, b"\x00\x10"))
    boots = run_boots(board, [script] * nboots, ms=ms, trace=trace)
    for n, m in enumerate(boots, 1):
        print("\n".join(summary(m, n)))
        if "--uart" in opts:
            for t, port, line in m.uart.lines:
                print("  %6d ms %s %s" % (t, port, line))
    print("GPBR after: %s" % " ".join("%08x" % g for g in board.gpbr))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
