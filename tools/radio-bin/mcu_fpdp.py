# SPDX-License-Identifier: GPL-3.0-or-later
"""mcu_fpdp.py: double-precision VFP instructions in software, for Unicorn's Cortex-M7 (which lacks them).

The SAM V70's FPU (FPv5) does doubles; Unicorn's M-profile cores only do singles. The radio MCU's app uses a
few doubles (vcvt.f64, vmla.f64, ...), so these are decoded with capstone and done in Python on the
invalid-instruction hook. Only what the app uses is covered; anything else ends the run with a clear message.
"""
import math
import struct

from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS
from capstone.arm import ARM_OP_REG, ARM_OP_IMM, ARM_OP_FP, ARM_OP_MEM
from unicorn.arm_const import UC_ARM_REG_S0, UC_ARM_REG_PC, UC_ARM_REG_FPSCR, UC_ARM_REG_R0, UC_ARM_REG_SP

_cs = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
_cs.detail = True


class Unsupported(Exception):
    pass


class NotVfp(Exception):
    """Not a VFP instruction at all: a real invalid instruction (UsageFault on the chip)."""


def _s(uc, n):
    return struct.unpack("<f", struct.pack("<I", uc.reg_read(UC_ARM_REG_S0 + n)))[0]


def _set_s(uc, n, f):
    uc.reg_write(UC_ARM_REG_S0 + n, struct.unpack("<I", struct.pack("<f", f))[0])


def _sbits(uc, n):
    return uc.reg_read(UC_ARM_REG_S0 + n)


def _d(uc, n):
    lo, hi = uc.reg_read(UC_ARM_REG_S0 + 2 * n), uc.reg_read(UC_ARM_REG_S0 + 2 * n + 1)
    return struct.unpack("<d", struct.pack("<II", lo, hi))[0]


def _set_d(uc, n, f):
    lo, hi = struct.unpack("<II", struct.pack("<d", f))
    uc.reg_write(UC_ARM_REG_S0 + 2 * n, lo)
    uc.reg_write(UC_ARM_REG_S0 + 2 * n + 1, hi)


def _core(uc, name):
    if name == "sp":
        return UC_ARM_REG_SP
    if name == "pc":
        return UC_ARM_REG_PC
    return {"sb": 9, "sl": 10, "fp": 11, "ip": 12, "lr": 14}.get(name, None) if not name.startswith("r") else int(name[1:])


def _reg(insn, op):
    name = insn.reg_name(op.reg)
    return name[0], int(name[1:]) if name[1:].isdigit() else name


def emulate(uc, pc):
    """Run the instruction at pc if it is a double-precision op we know; return its size."""
    code = bytes(uc.mem_read(pc, 4))
    insns = list(_cs.disasm(code, pc, 1))
    if not insns:
        raise NotVfp(code.hex())
    i = insns[0]
    if not i.mnemonic.startswith("v"):
        raise NotVfp(i.mnemonic)
    m = i.mnemonic.split(".")[0]
    ops = i.operands
    t = i.mnemonic

    def val(op):
        if op.type == ARM_OP_FP:
            return op.fp
        if op.type == ARM_OP_IMM:
            return op.imm
        k, n = _reg(i, op)
        return _d(uc, n) if k == "d" else _s(uc, n)

    def put(op, f):
        k, n = _reg(i, op)
        (_set_d if k == "d" else _set_s)(uc, n, f)

    if m == "vcvt":
        dst, src = ops[0], ops[1]
        parts = t.split(".")[1:]                  # e.g. ['f64', 'u32']
        k, n = _reg(i, src)
        if parts[1] in ("u32", "s32"):
            raw = _sbits(uc, n)
            x = float(raw if parts[1] == "u32" else raw - (1 << 32) * (raw >> 31))
        else:
            x = _d(uc, n) if k == "d" else _s(uc, n)
        if parts[0] in ("u32", "s32"):
            x = 0 if math.isnan(x) else int(x)    # vcvt rounds towards zero
            lo, hi = (0, 0xFFFFFFFF) if parts[0] == "u32" else (-(1 << 31), (1 << 31) - 1)
            x = max(lo, min(hi, x))
            uc.reg_write(UC_ARM_REG_S0 + _reg(i, dst)[1], x & 0xFFFFFFFF)
        else:
            put(dst, x)
    elif m == "vmov" and len(ops) == 2:
        put(ops[0], val(ops[1]))
    elif m == "vmov" and len(ops) == 3:            # vmov dN, rA, rB  /  vmov rA, rB, dN
        if i.reg_name(ops[0].reg).startswith("d"):
            n = _reg(i, ops[0])[1]
            uc.reg_write(UC_ARM_REG_S0 + 2 * n, uc.reg_read(UC_ARM_REG_R0 + _core(uc, i.reg_name(ops[1].reg))))
            uc.reg_write(UC_ARM_REG_S0 + 2 * n + 1, uc.reg_read(UC_ARM_REG_R0 + _core(uc, i.reg_name(ops[2].reg))))
        else:
            n = _reg(i, ops[2])[1]
            uc.reg_write(UC_ARM_REG_R0 + _core(uc, i.reg_name(ops[0].reg)), uc.reg_read(UC_ARM_REG_S0 + 2 * n))
            uc.reg_write(UC_ARM_REG_R0 + _core(uc, i.reg_name(ops[1].reg)), uc.reg_read(UC_ARM_REG_S0 + 2 * n + 1))
    elif m in ("vldr", "vstr"):
        mem = ops[1].mem
        base = (pc + 4) & ~3 if i.reg_name(mem.base) == "pc" else uc.reg_read(UC_ARM_REG_R0 + _core(uc, i.reg_name(mem.base))) if i.reg_name(mem.base) != "sp" else uc.reg_read(UC_ARM_REG_SP)
        addr = base + mem.disp * (-1 if getattr(ops[1], "subtracted", False) else 1)
        k, n = _reg(i, ops[0])
        size = 8 if k == "d" else 4
        if m == "vldr":
            raw = bytes(uc.mem_read(addr, size))
            for j in range(size // 4):
                uc.reg_write(UC_ARM_REG_S0 + (2 * n if k == "d" else n) + j, struct.unpack_from("<I", raw, 4 * j)[0])
        else:
            words = [uc.reg_read(UC_ARM_REG_S0 + (2 * n if k == "d" else n) + j) for j in range(size // 4)]
            uc.mem_write(addr, struct.pack("<%dI" % len(words), *words))
    elif m in ("vadd", "vsub", "vmul", "vdiv", "vnmul"):
        a, b = val(ops[1]), val(ops[2])
        r = {"vadd": a + b, "vsub": a - b, "vmul": a * b, "vdiv": (a / b if b else math.copysign(math.inf, a) if a else math.nan), "vnmul": -(a * b)}[m]
        put(ops[0], r)
    elif m in ("vmla", "vmls", "vfma", "vfms", "vnmla", "vnmls"):
        acc, a, b = val(ops[0]), val(ops[1]), val(ops[2])
        r = {"vmla": acc + a * b, "vfma": acc + a * b, "vmls": acc - a * b, "vfms": acc - a * b,
             "vnmla": -acc - a * b, "vnmls": -acc + a * b}[m]
        put(ops[0], r)
    elif m in ("vneg", "vabs", "vsqrt"):
        a = val(ops[1])
        put(ops[0], {"vneg": -a, "vabs": abs(a), "vsqrt": math.sqrt(a) if a >= 0 else math.nan}[m])
    elif m in ("vcmp", "vcmpe"):
        a = val(ops[0])
        b = val(ops[1]) if len(ops) > 1 else 0.0
        if math.isnan(a) or math.isnan(b):
            nzcv = 0b0011
        elif a == b:
            nzcv = 0b0110
        elif a < b:
            nzcv = 0b1000
        else:
            nzcv = 0b0010
        fpscr = uc.reg_read(UC_ARM_REG_FPSCR)
        uc.reg_write(UC_ARM_REG_FPSCR, (fpscr & 0x0FFFFFFF) | (nzcv << 28))
    elif m.startswith("vsel"):
        cond = m[4:]
        from unicorn.arm_const import UC_ARM_REG_CPSR
        f = uc.reg_read(UC_ARM_REG_CPSR) >> 28
        n_, z, c, v = f >> 3 & 1, f >> 2 & 1, f >> 1 & 1, f & 1
        take = {"eq": z == 1, "ge": n_ == v, "gt": z == 0 and n_ == v, "vs": v == 1}[cond]
        put(ops[0], val(ops[1]) if take else val(ops[2]))
    else:
        raise Unsupported("double-precision instruction not emulated: 0x%08x %s %s" % (pc, i.mnemonic, i.op_str))
    return i.size
