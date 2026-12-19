#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""radio_bin.py: check an RCD 330 radio-MCU image (radio.bin) before it gets near a unit.

The radio MCU (Microchip SAM V70, 1 MB flash at 0x400000) is flashed by the SoC's updateservice whenever
a radio.bin is staged (presence-triggered, no version compare). A wrong image there is the one change that
can take the whole unit down, so every image is checked here first, the way the MCU's own bootloader checks
it, plus the things the bootloader cannot know (which car it is for, whether it is stock).

Layout (file offset = flash address - 0x400000):
  0x0000-0x6000  bootloader (BOOT_2016.09.18); the update path never writes it
  0x6000-0x8000  info block: "RUN_APPLICATION", project, version, then 26 halfwords at 0x6030:
                   [0..3]  fixed (0001 000c 0018 0ecc, as in the bootloader's own template)
                   [4..5]  u32 byte sum of the whole image padded with 0xFF to 1 MB, this header included
                   [6..8]  CRC16/XMODEM of the bootloader's three 8 KB blocks (0x0-0x6000)
                   [9]     info CRC16/XMODEM over the bootloader's template (0xd4 bytes, with this
                           image's version and halfword 0) followed by 0x60d4-0x8000
                   [10..17] region CRC16/XMODEM, one per region, 0 when unused:
                           region 0 = 0x8000-0x20000, region i = i*0x20000-(i+1)*0x20000, 0xFF-padded
                 at 0x6054: the complement of each CRC in use ([6..9], then one per region), then the u32
                           complement of the byte sum, then 0xFF. Each value and its complement add up to the
                           same bytes whatever the value, so the sum does not depend on itself.
                 Only [9..17] are checked by the bootloader (during an update); the sum, the bootloader CRCs and
                 the complements are not, but stock images carry them and fix-crc writes them too.
                 (Layout confirmed on stock SW0317 and SW0394; the meaning of the sum and the complements from
                 mofman's vw-rcd330-desay-b-version-qemu mcu-crc.py.)
  0x8000-        application (vector table at 0x8000), up to the end of flash (0x100000, the 8th region)
Per-unit data (coding etc.) is in an external I2C EEPROM, not in this flash; an update erases 0x6000-0xFFFFF.

What the bootloader itself checks (docs/radio-mcu.md): at boot only the marker and the GPBR
magic, never the CRCs; during an update the project string at 0x6010 and each region's CRC16 as it arrives.
So a CRC-valid image is written and then run unchecked on every boot: an app that faults before it can take
the next update can only be recovered over SWD. Nothing can check that from the image; boot_emu.py can at
least run it.

The template is the bootloader's default header, compressed in its scatter-load region (the region
table entry whose destination is 0x20400800, Keil LZ, 0x14c bytes).

usage:
  radio_bin.py check  IMAGE --platform pq|mqb [--against STOCK]   exit 0 = PASS, 1 = FAIL
  radio_bin.py layout IMAGE
  radio_bin.py fix-crc IN OUT --platform pq|mqb   (for a patched app: recompute the info and region CRCs, the
                 bootloader CRCs, the complements and the byte sum, as a stock image has them)
  radio_bin.py check-update UPDATE.bin --platform pq|mqb [--out FILE]   the radio.bin inside a whole update
                 container, plus its record and the .md5 sidecar (PROJECT, container md5): what this update will put
                 on the MCU. --out writes that radio.bin to FILE (only when the check passes).

Read-only towards IMAGE. Pure Python 3, no dependencies; run with python3 -I.
"""
import hashlib
import os
import re
import struct
import sys

FLASH = 0x400000
SRAM_LO, SRAM_HI = 0x20400000, 0x20460000
INFO, APP = 0x6000, 0x8000
HW = 0x6030                      # 26 halfwords
REGION = 0x20000
SLOTS = 8                        # halfwords 10..17
FLASH_END = SLOTS * REGION     # 0x100000: the 1 MB flash, 8 CRC regions
SUM = 0x6038                     # u32 byte sum (halfwords 4..5)
BOOT_CRCS = 0x603C               # halfwords 6..8
COMP = 0x6054                    # the complements, then the sum's complement
COMP_END = COMP + 2 * (3 + 1 + SLOTS) + 4
# The header bytes fix-crc computes: the byte sum, the info and region CRCs, the complements. (The bootloader
# CRCs are written too, but cannot change: fix-crc refuses an unknown bootloader.)
DERIVED = frozenset(range(SUM, SUM + 4)) | frozenset(range(HW + 2 * 9, HW + 2 * 18)) | frozenset(range(COMP, COMP_END))
PROJECT = {"pq": "GEN2_PQ_MP2017", "mqb": "GEN2_MQB_MP2017"}

# Known images. md5 of the whole radio.bin as shipped in the stock update.
STOCK = {
    "2167757e445f9fde6d02f9b841ccb96f": ("pq", "SW0317 (6RD 035 187B, 2020-03-03)", "07.54_200303__C"),
    "aa7fddee3dbc576bc461460112164dab": ("pq", "SW0358 (6RD 035 187B, 2018-03-28)", "07.30_180328__C"),
    "2042ce20afed5baabb13810a40bd8323": ("mqb", "SW0394 (5GG 035 280D, 2020-03-03)", "07.54_200303__C"),
}
# sha256 of file 0x0-0x6000. PQ: identical in SW0358 and SW0317.
BOOTLOADER = {
    "pq": "188dcad32e7858a7f65a5ddc1e0c0ac31ac991b3ac06e3d9f61ed91dae346175",
    "mqb": "8c42f5f9345d10a69241f927fa8bd1a834eb567fee529716b022d1195f161c17",
}


def crc16(data, c=0):
    """CRC16/XMODEM: poly 0x1021, init 0, not reflected."""
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def keil_lz(d, src, size):
    """Keil scatter-load decompressor (the bootloader's routine at 0x400190)."""
    out = bytearray()
    while len(out) < size:
        c = d[src]; src += 1
        lit = c & 7
        if lit == 0:
            lit = d[src]; src += 1
        run = c >> 4
        if run == 0:
            run = d[src]; src += 1
        out += d[src:src + lit - 1]; src += lit - 1
        if c & 8:
            off = d[src]; src += 1
            p = len(out) - off
            for _ in range(run + 2):
                out.append(out[p]); p += 1
        else:
            out += b"\0" * run
    return bytes(out[:size])


def template(d):
    """The bootloader's default info header, from its scatter-load table (destination 0x20400800)."""
    for off in range(0, INFO - 16, 4):
        src, dst, size, fn = struct.unpack_from("<4I", d, off)
        if dst == 0x20400800 and FLASH <= src < FLASH + INFO and 0xD4 <= size < 0x1000 and FLASH <= fn < FLASH + INFO:
            t = keil_lz(d, src - FLASH, size)
            if t.startswith(b"RUN_APPLICATION\0"):
                return t[:0xD4]
    return None


def boot_name(d):
    i = d.find(b"BOOT_20", 0, INFO)
    return cstr(d, i, 16) if i >= 0 else "?"


def cstr(d, off, n):
    return d[off:off + n].split(b"\0", 1)[0].decode("latin-1")


def region_crcs(d):
    n = (len(d) + REGION - 1) // REGION
    out = []
    for i in range(n):
        lo, hi = max(APP, i * REGION), (i + 1) * REGION
        chunk = d[lo:hi]
        out.append(crc16(chunk + b"\xFF" * ((hi - lo) - len(chunk))))
    return out


def info_crc(d, tpl):
    t = bytearray(tpl)
    t[0x20:0x30] = d[0x6020:0x6030]
    t[0x30:0x32] = d[0x6030:0x6032]
    return crc16(d[0x60D4:APP], crc16(bytes(t)))


def boot_crcs(d):
    return [crc16(d[i * 0x2000:(i + 1) * 0x2000]) for i in range(3)]


def byte_sum(d):
    """The sum of every byte of the image padded with 0xFF to the 1 MB flash, as a u32."""
    return (sum(d[:FLASH_END]) + 0xFF * max(0, FLASH_END - len(d))) & 0xFFFFFFFF


def stored_crcs(d):
    """The CRCs in use as the header stores them, in the complements' order: bootloader, info, regions."""
    hw = struct.unpack_from("<26H", d, HW)
    return list(hw[6:10]) + list(hw[10:10 + len(region_crcs(d))])


def sum_and_complements(d):
    """(problems, notes): whether the byte sum and the complements at 0x6054 match the stored CRCs."""
    crcs = stored_crcs(d)
    bad = []
    comp = struct.unpack_from("<%dH" % len(crcs), d, COMP)
    wrong = [i for i, (c, w) in enumerate(zip(comp, crcs)) if c != (~w & 0xFFFF)]
    if wrong:
        bad.append("CRC complements at 0x%x do not match %d of the %d CRCs" % (COMP, len(wrong), len(crcs)))
    at = COMP + 2 * len(crcs)
    s = struct.unpack_from("<I", d, SUM)[0]
    if struct.unpack_from("<I", d, at)[0] != (~s & 0xFFFFFFFF):
        bad.append("the byte sum's complement at 0x%x does not match the sum" % at)
    total = byte_sum(d)
    if total != s:
        bad.append("byte sum %08x, stored %08x" % (total, s))
    return bad, "byte sum %08x, %d CRC complements and the sum's at 0x%x-0x%x" % (s, len(crcs), COMP, at + 4)


class Report:
    def __init__(self):
        self.lines, self.failed = [], False

    def ok(self, msg):
        self.lines.append("ok    " + msg)

    def warn(self, msg):
        self.lines.append("WARN  " + msg)

    def fail(self, msg):
        self.lines.append("FAIL  " + msg)
        self.failed = True


def check(d, platform, against=None):
    r = Report()
    md5 = hashlib.md5(d).hexdigest()
    stock = STOCK.get(md5)
    r.ok("md5 %s, %d bytes (0x%x)" % (md5, len(d), len(d)))
    if stock:
        r.ok("stock image: %s %s, version %s" % (stock[0].upper(), stock[1], stock[2]))
        if stock[0] != platform:
            r.fail("this is the stock %s image, not %s" % (stock[0].upper(), platform.upper()))
    else:
        r.warn("not a known stock image: modified or unknown. Flash it only after every gate in docs/radio-mcu.md")

    # size: past the info block, inside the flash
    if len(d) < APP + 0x200:
        r.fail("too short to hold an application (%#x)" % len(d))
        return r
    if len(d) > FLASH_END:
        r.fail("image ends at flash 0x%x, past the end of flash 0x%x" % (FLASH + len(d), FLASH + FLASH_END))
    else:
        r.ok("ends at flash 0x%x, inside the 1 MB flash" % (FLASH + len(d)))

    # bootloader
    bl = hashlib.sha256(d[:INFO]).hexdigest()
    if bl == BOOTLOADER[platform]:
        r.ok("bootloader 0x0-0x6000 is the known %s one (%s)" % (platform.upper(), boot_name(d)))
    else:
        other = [p for p, h in BOOTLOADER.items() if h == bl]
        r.fail("bootloader 0x0-0x6000 is %s (sha256 %s...)" % ("the %s one" % other[0].upper() if other else "unknown", bl[:16]))

    # info block
    marker, project, version = cstr(d, INFO, 16), cstr(d, 0x6010, 16), cstr(d, 0x6020, 16)
    (r.ok if marker == "RUN_APPLICATION" else r.fail)("info marker %r" % marker)
    if project == PROJECT[platform]:
        r.ok("project %s" % project)
    else:
        r.fail("project %r: this image is not for a %s unit (%s)" % (project, platform.upper(), PROJECT[platform]))
    (r.ok if re.fullmatch(r"\d\d\.\d\d_\d{6}__[A-Z]", version) else r.fail)("version %r" % version)

    hw = struct.unpack_from("<26H", d, HW)
    tpl = template(d)
    if tpl is None:
        r.fail("no info template found in the bootloader's scatter-load table")
    else:
        fixed = struct.unpack_from("<4H", tpl, 0x30)
        (r.ok if hw[:4] == fixed else r.fail)("fixed header halfwords %s (template %s)" % (
            " ".join("%04x" % h for h in hw[:4]), " ".join("%04x" % h for h in fixed)))
        c = info_crc(d, tpl)
        (r.ok if c == hw[9] else r.fail)("info CRC %04x, stored %04x" % (c, hw[9]))

    regs = region_crcs(d)
    if len(regs) > SLOTS:
        r.fail("%d regions, the table holds %d" % (len(regs), SLOTS))
    for i in range(SLOTS):
        want = regs[i] if i < len(regs) else 0
        have = hw[10 + i]
        if i < len(regs):
            lo, hi = max(APP, i * REGION), (i + 1) * REGION
            (r.ok if want == have else r.fail)("region %d 0x%05x-0x%05x CRC %04x, stored %04x" % (i, lo, hi, want, have))
        elif have:
            r.fail("region slot %d holds %04x but the image has only %d regions" % (i, have, len(regs)))
    # fields the bootloader does not check, but stock images carry (and fix-crc writes): a WARN, not a FAIL
    bc = boot_crcs(d)
    (r.ok if list(hw[6:9]) == bc else r.warn)("bootloader block CRCs %s, stored %s (not checked by the bootloader)" % (
        " ".join("%04x" % c for c in bc), " ".join("%04x" % c for c in hw[6:9])))
    if len(regs) <= SLOTS:
        bad, note = sum_and_complements(d)
        if bad:
            r.warn("%s (not checked by the bootloader; fix-crc writes them)" % "; ".join(bad))
        else:
            r.ok(note)

    # application vector table
    sp, reset = struct.unpack_from("<2I", d, APP)
    app_lo, app_hi = FLASH + APP, FLASH + min(len(d), FLASH_END)
    (r.ok if SRAM_LO < sp <= SRAM_HI and sp % 8 == 0 else r.fail)("app initial SP 0x%08x" % sp)
    (r.ok if reset & 1 and app_lo <= reset & ~1 < app_hi else r.fail)("app reset vector 0x%08x" % reset)
    bad = []
    for i in range(2, 16):
        v = struct.unpack_from("<I", d, APP + 4 * i)[0]
        if v and not (v & 1 and app_lo <= v & ~1 < app_hi):
            bad.append("%d:0x%08x" % (i, v))
    (r.fail if bad else r.ok)("app exception vectors 2-15 %s" % ("outside the app: " + ", ".join(bad) if bad else "in the app"))

    if against is not None:
        diff = [i for i in range(max(len(d), len(against))) if (d[i] if i < len(d) else None) != (against[i] if i < len(against) else None)]
        body = [i for i in diff if i not in DERIVED]     # the CRC fields: CRCs, complements, byte sum
        if not diff:
            r.ok("identical to the reference")
        else:
            ranges = []
            if body:
                s = body[0]
                for a, b in zip(body, body[1:] + [None]):
                    if b != a + 1:
                        ranges.append((s, a)); s = b
            r.warn("%d bytes differ from the reference outside the CRC fields, in %d ranges%s%s; %d CRC-field bytes changed" % (
                len(body), len(ranges), ": " if ranges else "", ", ".join("0x%x-0x%x" % x for x in ranges[:8]) + (" ..." if len(ranges) > 8 else ""),
                len(diff) - len(body)))
            low = [i for i in body if i < APP]
            if low:
                r.fail("changes below the application outside the CRC fields: 0x%x ... (%d bytes)" % (low[0], len(low)))
    return r


def layout(d):
    hw = struct.unpack_from("<26H", d, HW)
    print("size        %d (0x%x), ends at flash 0x%x" % (len(d), len(d), FLASH + len(d)))
    print("bootloader  0x400000-0x406000  %s  sha256 %s" % (boot_name(d), hashlib.sha256(d[:INFO]).hexdigest()))
    print("info        0x406000-0x408000  %s / %s / %s" % (cstr(d, INFO, 16), cstr(d, 0x6010, 16), cstr(d, 0x6020, 16)))
    print("header      " + " ".join("%04x" % h for h in hw))
    sp, reset = struct.unpack_from("<2I", d, APP)
    print("app         0x408000-          SP 0x%08x reset 0x%08x" % (sp, reset))
    for i, c in enumerate(region_crcs(d)):
        print("region %d    0x%06x-0x%06x  crc %04x  stored %04x" % (i, FLASH + max(APP, i * REGION), FLASH + (i + 1) * REGION, c, hw[10 + i] if i < SLOTS else -1))
    tpl = template(d)
    print("info crc    %s  stored %04x" % ("%04x" % info_crc(d, tpl) if tpl else "no template", hw[9]))
    print("boot crcs   %s  stored %s" % (" ".join("%04x" % c for c in boot_crcs(d)), " ".join("%04x" % c for c in hw[6:9])))
    if len(region_crcs(d)) <= SLOTS:
        bad, note = sum_and_complements(d)
        print("sum, compl. %s%s" % (note, ": " + "; ".join(bad) if bad else ", consistent"))


def fix_crc(d, platform):
    d = bytearray(d)
    if hashlib.sha256(bytes(d[:INFO])).hexdigest() != BOOTLOADER[platform]:
        sys.exit("refusing: the bootloader region is not the known %s one" % platform.upper())
    tpl = template(bytes(d))
    regs = region_crcs(bytes(d))
    if tpl is None or len(regs) > SLOTS or len(d) > FLASH_END:
        sys.exit("refusing: no template, or the image is larger than the flash")
    for i in range(SLOTS):
        struct.pack_into("<H", d, HW + 2 * (10 + i), regs[i] if i < len(regs) else 0)
    info = info_crc(bytes(d), tpl)                   # the header's own fields are not in it (template rule)
    struct.pack_into("<H", d, HW + 2 * 9, info)
    boot = boot_crcs(bytes(d))
    struct.pack_into("<3H", d, BOOT_CRCS, *boot)
    # the complements of the CRCs in use, then the sum's; the rest of that area 0xFF (fewer regions than before)
    crcs = boot + [info] + regs
    d[COMP:COMP_END] = b"\xFF" * (COMP_END - COMP)
    for i, c in enumerate(crcs):
        struct.pack_into("<H", d, COMP + 2 * i, ~c & 0xFFFF)
    # the byte sum last: it covers everything, the header included. A value and its complement always add the
    # same bytes (0xFF per byte), so any placeholder pair gives the final sum.
    at = COMP + 2 * len(crcs)
    struct.pack_into("<I", d, SUM, 0)
    struct.pack_into("<I", d, at, 0xFFFFFFFF)
    s = byte_sum(bytes(d))
    struct.pack_into("<I", d, SUM, s)
    struct.pack_into("<I", d, at, ~s & 0xFFFFFFFF)
    return bytes(d)


CONTAINER_MAGIC, CONTAINER_HDR, CONTAINER_STRIDE = 0x81488148, 0x200000, 0x200


def check_update(path, platform):
    """The radio.bin an update container carries, as the unit's updateservice would stage it."""
    r = Report()
    data = open(path, "rb").read()
    radio = None
    for i in range(1, CONTAINER_HDR // CONTAINER_STRIDE):
        base = i * CONTAINER_STRIDE
        if struct.unpack_from("<I", data, base)[0] != CONTAINER_MAGIC:
            break
        name = data[base + 0x08:base + 0x48].split(b"\0")[0].decode("latin-1")
        off, ln = struct.unpack_from("<I", data, base + 0x04)[0], struct.unpack_from("<I", data, base + 0x28)[0]
        ver = data[base + 0x4C:base + 0x8C].split(b"\0")[0].decode("latin-1")
        if name == "radio.bin":
            if off < CONTAINER_HDR or off + ln > len(data):
                r.fail("radio.bin record points outside the file (0x%x+%d)" % (off, ln))
                return r, None
            radio = (data[off:off + ln], ver)
    if radio is None:
        r.ok("no radio.bin in this update: it will not touch the MCU")
        return r, None
    img, ver = radio
    r.ok("radio.bin record: %d bytes, version field %r" % (len(img), ver))
    if cstr(img, 0x6020, 16) != ver:
        r.fail("record version %r differs from the image's own %r" % (ver, cstr(img, 0x6020, 16)))
    side = path + ".md5"
    if os.path.exists(side):
        lines = open(side, "rb").read().decode("latin-1").split()
        projects = [l.split(":", 1)[1] for l in lines if l.startswith("PROJECT:")]
        if projects and projects[0] != PROJECT[platform]:
            r.fail("sidecar PROJECT %s is not %s" % (projects[0], PROJECT[platform]))
        elif projects:
            r.ok("sidecar PROJECT %s" % projects[0])
        want = lines[0].lower() if lines else ""
        have = hashlib.md5(data).hexdigest()
        (r.ok if want == have else r.fail)("container md5 %s, sidecar %s" % (have, want))
    else:
        r.warn("no .md5 sidecar next to the update (the unit refuses an update without it)")
    sub = check(img, platform)
    r.lines += ["  " + l for l in sub.lines]
    r.failed |= sub.failed
    return r, img


def main(argv):
    if len(argv) < 3 or argv[1] not in ("check", "layout", "fix-crc", "check-update"):
        sys.exit(__doc__.split("usage:", 1)[1].split("Read-only", 1)[0].rstrip())
    args, opts = [], {}
    it = iter(argv[2:])
    for a in it:
        if a.startswith("--"):
            opts[a[2:]] = next(it, None)
        else:
            args.append(a)
    d = open(args[0], "rb").read() if argv[1] != "check-update" else b""
    if argv[1] == "layout":
        layout(d)
        return 0
    platform = opts.get("platform")
    if platform not in PROJECT:
        sys.exit("--platform pq|mqb is required: an image for the other platform must never pass")
    if argv[1] == "check-update":
        r, img = check_update(args[0], platform)
        print("\n".join(r.lines))
        print("RESULT %s" % ("FAIL" if r.failed else "PASS"))
        if opts.get("out") and img is not None and not r.failed:
            open(opts["out"], "wb").write(img)
            print("wrote %s" % opts["out"])
        return 1 if r.failed else 0
    if argv[1] == "fix-crc":
        out = fix_crc(d, platform)
        open(args[1], "wb").write(out)
        print("wrote %s; now run: radio_bin.py check %s --platform %s" % (args[1], args[1], platform))
        return 0
    ref = open(opts["against"], "rb").read() if opts.get("against") else None
    r = check(d, platform, ref)
    print("\n".join(r.lines))
    print("RESULT %s" % ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
