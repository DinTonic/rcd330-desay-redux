#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""safe_boot.py: add a safe-boot guard to a (patched) radio.bin, so an app that keeps crashing sends the MCU
back to the bootloader's update mode instead of looping until someone gets a probe on it.

Why: the bootloader starts any app whose marker is present, without checking it (docs/radio-mcu.md),
and only the running app can ask it for update mode (API [0x400140], from the 0x5413 handler). So a
patched app that crashes before it takes 0x5413 is the one case the SD card cannot fix. The guard makes that
case fixable by software too.

How (all of it lives in the app area; the bootloader is not touched):
  - 152 bytes appended after the image (4-byte aligned, inside the last CRC region).
  - The app's reset vector (0x408004) points at guard_reset. On every start it reads a counter in GPBR7
    (0x5AFE << 16 | flag << 8 | count; GPBR survives resets. GPBR0-1 are the bootloader's mailbox and GPBR2-3
    the app's own 7-byte record, the latter seen only by running the app in mcu_emu.py).
      - Only crash resets count: after a power-on, a wake from backup mode or an NRST reset (RSTC_SR.RSTTYP
        0, 1, 4) the count starts at 0, so car sleep/wake cycles that never start the SoC cannot add up.
        A crash ends in a watchdog (2) or software reset (3): the app's and the bootloader's fault handlers
        both reset through RSTC_CR.
      - The first start after a successful update (bootloader API [0x400148]) also counts from 0. The flag
        remembers that status was seen: an app that crashes before it clears the status must not get a fresh
        count on every start (mcu_emu.py caught exactly that in the first version).
      - At LIMIT (3) it clears GPBR7, calls [0x400140] (GPBR0 = 0x395399CC) and resets: the bootloader
        then stays in update mode, powers the SoC and takes the stock radio.bin from the card. It stays there
        (every 300 s it power-cycles and waits again) until an update arrives.
      - Below LIMIT it jumps to the app's own reset handler.
  - The healthy point: one `bl` in the app is redirected to guard_healthy, which clears the counter and goes
    on to the original function. For SW0317 PQ it is 0x4332c6, the app's handling of the SoC's 0x5401 {03}
    ("first connect complete"): by then the SPI link and the 0x54xx handler that takes 0x5413 both work.
What it does not cover: an app that crashes after the healthy point. That app still answers 0x5413 between
crashes, so the SoC's updater can get through, but only if the window is long enough.

usage:
  safe_boot.py add IN OUT --platform pq [--limit N] [--healthy ADDR]   then run radio_bin.py and mcu_emu.py on OUT
  safe_boot.py verify IMAGE [--against STOCK]                          is the guard there, byte for byte?

Pure Python; the guard is pre-assembled below (GUARD_SRC is its source; tests/radio-bin/test_safe_boot.py
re-assembles it with clang when clang is there and checks the bytes match).
"""
import struct
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # python3 -I leaves our own folder out
import radio_bin  # noqa: E402

GPBR7, TAG, API, RSTC_CR, PROCRST = 0x400E18AC, 0x5AFE, 0x400140, 0x400E1800, 0xA5000001
LIMIT = 3

GUARD_SRC = r"""
        .syntax unified
        .thumb
        .text
        .align  2
        .global guard_reset, guard_healthy
@ The app's reset vector points here; the bootloader has just decided to start the app.
@ GPBR7 = 0x5AFE << 16 | flag << 8 | count. count: starts in a row that ended in a crash reset without
@ reaching the healthy point. flag: the bootloader's "last update OK" status was already seen.
guard_reset:
        push    {r4, r5, r6, lr}
        ldr     r4, lit_gpbr            @ r4 = &GPBR7 (survives resets)
        ldr     r5, [r4]
        lsrs    r0, r5, #16
        ldr     r1, lit_tag
        cmp     r0, r1
        it      ne
        movne   r5, #0                  @ not ours (cold start, garbage): count 0, flag 0
        uxth    r5, r5                  @ r5 = flag << 8 | count
        ldr     r6, lit_rstc
        ldr     r0, [r6, #4]            @ RSTC_SR
        ubfx    r0, r0, #8, #3          @ RSTTYP: 0 power-on, 1 wake from backup, 2 watchdog, 3 software, 4 NRST
        subs    r0, r0, #2
        cmp     r0, #1
        it      hi
        bichi   r5, r5, #0xFF           @ not a watchdog or software reset: a clean start, count 0
        ldr     r0, lit_api
        ldr     r0, [r0, #8]            @ bootloader API [0x400148]: "the last update succeeded"
        blx     r0
        cbz     r0, 1f
        tst     r5, #0x100
        bne     2f
        mov     r5, #0x100              @ first start after that update: count 0, flag set
        b       2f
1:      bic     r5, r5, #0x100          @ no such status (the app cleared it): flag off
2:      adds    r5, r5, #1
        uxtb    r0, r5
limit_cmp:
        cmp     r0, #3                  @ LIMIT
        bhs     3f
        ldr     r1, lit_tagword
        orrs    r1, r5
        str     r1, [r4]
        pop     {r4, r5, r6, lr}
        ldr     r0, lit_reset           @ the app's own reset handler
        bx      r0
3:      movs    r0, #0
        str     r0, [r4]                @ the next app start counts from 0 again
        ldr     r0, lit_api
        ldr     r0, [r0, #0]            @ bootloader API [0x400140]: request update mode (GPBR0 magic)
        blx     r0
        dsb     sy
        ldr     r1, lit_procrst
        str     r1, [r6]                @ RSTC_CR = PROCRST: reset into the bootloader
4:      b       4b

@ The app calls this instead of the original function at its healthy point; it clears GPBR7, then goes on
@ to the original function with the arguments and return address untouched.
guard_healthy:
        push    {r0, r1}
        ldr     r0, lit_gpbr
        movs    r1, #0
        str     r1, [r0]
        pop     {r0, r1}
        ldr     ip, lit_healthy
        bx      ip

        .align  2
lit_gpbr:       .word 0x400E18AC
lit_tag:        .word 0x00005AFE
lit_tagword:    .word 0x5AFE0000
lit_api:        .word 0x00400140
lit_rstc:       .word 0x400E1800
lit_procrst:    .word 0xA5000001
lit_reset:      .word 0x11111111       @ filled in: the app's original reset vector
lit_healthy:    .word 0x22222222       @ filled in: the original target of the healthy-point call
"""
GUARD_HEX = ("70b51d4c2568280c1c49884218bf0025adb21d4e7068c0f30220801e012888bf25f0ff0517488068804728b115f4807f04d1"
             "40f2001501e025f480756d1ce8b2032806d20e4929432160bde8704010480047002020600b4800688047bff34f8f0a493160"
             "fee703b403480021016003bcdff820c0604700bfac180e40fe5a00000000fe5a4001400000180e40010000a5111111112222"
             "2222")
GUARD = bytes.fromhex(GUARD_HEX)
OFF = {"guard_reset": 0x00, "limit": 0x40, "guard_healthy": 0x66, "lit_gpbr": 0x78, "lit_tag": 0x7C,
       "lit_tagword": 0x80, "lit_api": 0x84, "lit_rstc": 0x88, "lit_procrst": 0x8C, "lit_reset": 0x90,
       "lit_healthy": 0x94}
FIXED_LITERALS = {"lit_gpbr": GPBR7, "lit_tag": TAG, "lit_tagword": TAG << 16, "lit_api": API,
                  "lit_rstc": RSTC_CR, "lit_procrst": PROCRST}
# Healthy points by stock image (md5): (address of a `bl`, what it is)
HEALTHY = {"2167757e445f9fde6d02f9b841ccb96f": (0x4332C6, "0x5401 {03} handling (SoC first connect complete)")}


def bl_decode(d, at):
    """Target of a 32-bit Thumb BL at flash address `at`, or None."""
    off = at - radio_bin.FLASH
    if off < 0 or off + 4 > len(d):
        return None
    h1, h2 = struct.unpack_from("<HH", d, off)
    if (h1 & 0xF800) != 0xF000 or (h2 & 0xD000) != 0xD000:
        return None
    s = (h1 >> 10) & 1
    i1, i2 = 1 - (((h2 >> 13) & 1) ^ s), 1 - (((h2 >> 11) & 1) ^ s)
    imm = (s << 24) | (i1 << 23) | (i2 << 22) | ((h1 & 0x3FF) << 12) | ((h2 & 0x7FF) << 1)
    if s:
        imm -= 1 << 25
    return at + 4 + imm


def bl_encode(at, target):
    off = target - (at + 4)
    if off % 2 or not -(1 << 24) <= off < (1 << 24):
        raise ValueError("BL from 0x%x cannot reach 0x%x" % (at, target))
    s, i1, i2 = (off >> 24) & 1, (off >> 23) & 1, (off >> 22) & 1
    j1, j2 = (1 - i1) ^ s, (1 - i2) ^ s
    return struct.pack("<HH", 0xF000 | (s << 10) | ((off >> 12) & 0x3FF), 0xD000 | (j1 << 13) | (j2 << 11) | ((off >> 1) & 0x7FF))


def build(guard_at, reset, healthy_target, limit=LIMIT):
    g = bytearray(GUARD)
    if not 1 <= limit <= 255:
        raise ValueError("limit must be 1..255")
    g[OFF["limit"]] = limit                          # cmp r5, #imm8
    struct.pack_into("<I", g, OFF["lit_reset"], reset | 1)
    struct.pack_into("<I", g, OFF["lit_healthy"], healthy_target | 1)
    return bytes(g)


def add(d, platform, limit=LIMIT, healthy=None):
    """Return (image with the guard, info). Refuses anything it cannot do safely."""
    r = radio_bin.check(d, platform)
    fails = [l for l in r.lines if l.startswith("FAIL")]
    if fails:
        raise SystemExit("refusing: the input does not pass radio_bin.py check:\n  " + "\n  ".join(fails))
    reset = struct.unpack_from("<I", d, radio_bin.APP + 4)[0]
    if verify(d)[0]:
        raise SystemExit("refusing: this image already has the guard")
    if healthy is None:
        import hashlib
        known = HEALTHY.get(hashlib.md5(d).hexdigest())
        if known is None:
            # a patched image built from stock 0317: accept the 0317 site if its bytes are still the stock call
            site = HEALTHY["2167757e445f9fde6d02f9b841ccb96f"][0]
            if bl_decode(d, site) == 0x430FD4 and reset == 0x412A31:
                known = HEALTHY["2167757e445f9fde6d02f9b841ccb96f"]
            else:
                raise SystemExit("refusing: no known healthy point for this image; pass --healthy ADDR (a `bl` the app runs once healthy)")
        healthy = known[0]
    target = bl_decode(d, healthy)
    if target is None:
        raise SystemExit("refusing: 0x%x is not a BL instruction" % healthy)
    guard_at = radio_bin.FLASH + ((len(d) + 15) & ~15)
    out = bytearray(d) + b"\xFF" * (guard_at - radio_bin.FLASH - len(d))
    out += build(guard_at, reset & ~1, target, limit)
    if len(out) > radio_bin.FLASH_END:
        raise SystemExit("refusing: no room for the guard inside the flash")
    struct.pack_into("<I", out, radio_bin.APP + 4, (guard_at + OFF["guard_reset"]) | 1)
    off = healthy - radio_bin.FLASH
    out[off:off + 4] = bl_encode(healthy, guard_at + OFF["guard_healthy"])
    out = radio_bin.fix_crc(bytes(out), platform)
    info = {"guard": guard_at, "reset": reset & ~1, "healthy": healthy, "healthy_target": target, "limit": limit}
    return out, info


def verify(d, stock=None):
    """(present, message). With stock, also checks that the guard chains to stock's reset handler and that the
    healthy point is stock's call, redirected."""
    reset = struct.unpack_from("<I", d, radio_bin.APP + 4)[0] & ~1
    g = reset - radio_bin.FLASH
    if g < radio_bin.APP or g + len(GUARD) > len(d):
        return False, "no guard: the reset vector points at 0x%x" % reset
    have = bytearray(d[g:g + len(GUARD)])
    want = bytearray(GUARD)
    for k in ("lit_reset", "lit_healthy"):
        have[OFF[k]:OFF[k] + 4] = want[OFF[k]:OFF[k] + 4]
    limit = have[OFF["limit"]]
    have[OFF["limit"]] = want[OFF["limit"]]
    if have != want:
        diff = [i for i in range(len(GUARD)) if have[i] != want[i]]
        return False, "no guard at 0x%x (differs at +0x%x)" % (reset, diff[0])
    if g % 4:
        return False, "guard at 0x%x is not 4-byte aligned: its literal loads would be off" % reset
    lit = lambda k: struct.unpack_from("<I", d, g + OFF[k])[0]
    chain, htarget = lit("lit_reset") & ~1, lit("lit_healthy") & ~1
    app_lo, app_hi = radio_bin.FLASH + radio_bin.APP, radio_bin.FLASH + len(d)
    if not (app_lo <= chain < app_hi) or not (lit("lit_reset") & 1):
        return False, "guard chains to 0x%08x, outside the app" % lit("lit_reset")
    msg = "guard at 0x%x, limit %d, chains to 0x%x; healthy call goes on to 0x%x" % (reset, limit, chain, htarget)
    if stock is not None:
        sreset = struct.unpack_from("<I", stock, radio_bin.APP + 4)[0] & ~1
        if chain != sreset:
            return False, "guard chains to 0x%x, but stock's reset handler is 0x%x" % (chain, sreset)
        sites = [a for a in range(radio_bin.FLASH + radio_bin.APP, radio_bin.FLASH + min(len(d), len(stock)) - 3, 2)
                 if bl_decode(d, a) == reset + OFF["guard_healthy"]]
        if len(sites) != 1:
            return False, "expected one call to guard_healthy, found %d" % len(sites)
        if bl_decode(stock, sites[0]) != htarget:
            return False, "the healthy call at 0x%x was not a call to 0x%x in stock" % (sites[0], htarget)
        msg += "; healthy point 0x%x (stock: bl 0x%x)" % (sites[0], htarget)
    return True, msg


def main(argv):
    if len(argv) < 3 or argv[1] not in ("add", "verify"):
        sys.exit(__doc__.split("usage:", 1)[1].split("Pure Python", 1)[0].rstrip())
    args, opts = [], {}
    it = iter(argv[2:])
    for a in it:
        if a.startswith("--"):
            opts[a[2:]] = next(it, None)
        else:
            args.append(a)
    d = open(args[0], "rb").read()
    if argv[1] == "verify":
        stock = open(opts["against"], "rb").read() if opts.get("against") else None
        ok, msg = verify(d, stock)
        print(("ok    " if ok else "FAIL  ") + msg)
        return 0 if ok else 1
    platform = opts.get("platform")
    if platform not in radio_bin.PROJECT:
        sys.exit("--platform pq|mqb is required")
    out, info = add(d, platform, int(opts.get("limit", LIMIT)), int(opts["healthy"], 16) if opts.get("healthy") else None)
    open(args[1], "wb").write(out)
    print("wrote %s: guard at 0x%x (limit %d), reset vector -> guard, healthy point 0x%x -> guard -> 0x%x" % (
        args[1], info["guard"], info["limit"], info["healthy"], info["healthy_target"]))
    print("next: radio_bin.py check %s --platform %s --against <stock>; mcu_emu.py check %s; patch_lint.py" % (args[1], platform, args[1]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
