#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ext_build.py: build the radio MCU's CAN bridge (src/mcu-bridge) into a stock radio.bin, with the safe-boot guard.

  ext_build.py build STOCK OUT [--audio-source 0x10|none] [--rebuild] [--define NAME=VALUE ...] [--no-guard] [--map]
  ext_build.py prebuild STOCK [--accept-new-lock]

build, by default, links the objects in src/mcu-bridge/prebuilt: no compiler is needed. They were compiled once with
the flags below by the compiler their MANIFEST names. From the stock SW0317 radio.bin they give one image, the one
that has run in a car; its md5 is in LOCK. Any other result fails. Options other than the defaults (another
--audio-source, --define, --no-guard) need --rebuild.

--rebuild compiles bridge.c and stub.s from src/mcu-bridge with the clang on PATH (any clang with the ARM target).
Other clang versions give other bytes. The build then warns: the image is not the tested one. It still has to pass
every gate (docs/radio-mcu.md).

prebuild (maintainers) compiles src/mcu-bridge into src/mcu-bridge/prebuilt and writes its MANIFEST, but only if
STOCK then gives the LOCK image; with --accept-new-lock it writes them anyway and prints the md5 to put in LOCK.

--audio-source also applies audiosd_patch.py's 12 bytes (0x72DF mode 4 -> that ActiveSource), each checked against
its stock bytes, and builds the bridge with AUDIO_SOURCE_PATCH (status feature bit 4). Default 0x10; none leaves it
out.

Steps, each refusing when something does not match:
  1. The objects: the prebuilt ones (their sources and bytes checked against the MANIFEST), or clang (thumbv7em,
     Cortex-M7, -Os, freestanding) compiles the .c/.s files.
  2. A small linker (below: ELF32 ARM REL objects, the relocations clang emits for this code) places the code
     after the stock image. No .data or .bss: state lives at a fixed RAM address (see stock_pq0317.h).
  3. Hooks: each is a `bl` in stock code (checked against its expected target) redirected to an extension
     function, or a prologue (checked byte for byte) replaced with b.w to an extension stub.
  4. Data patches, each checked against its stock value. A "ptr" hook is a data word (a function pointer in a stock
     table) set to an extension symbol's address, checked against its stock value too.
  5. radio_bin.fix_crc, then safe_boot.add (the guard goes after the extension).
  6. The default build: the image's md5 must be LOCK's.
Then: patch_lint.py OUT --against STOCK --platform pq --emulate, and boot_emu.py OUT (scripts/build_radio_bin.sh runs
them all). Only SW0317 PQ is described here (EXTENSIONS). Never commit an image: it is a modified vendor binary.
"""
import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)                                  # python3 -I leaves our own folder out
import audiosd_patch  # noqa: E402
import radio_bin  # noqa: E402
import safe_boot  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "src", "mcu-bridge")
PREBUILT = os.path.join(SRC, "prebuilt")
MANIFEST = os.path.join(PREBUILT, "MANIFEST")

PQ0317 = "2167757e445f9fde6d02f9b841ccb96f"
DEFAULT_AUDIO_SOURCE = 0x10
# The image the default build must give: (stock radio.bin md5, extension, audio source, guard) -> md5 of the result.
# 02348c1a...: the bridge (TX, RX forwarding, car frames, RDS), the AudioSD source 0x10 and the guard, from the
# prebuilt objects. This image has run in a car.
LOCK = {(PQ0317, "bridge", 0x10, True): "02348c1acf3faca18a640cd5971fda32"}
EXTENSIONS = {
    "bridge": {
        "stock": PQ0317,
        "sources": ["bridge.c", "stub.s"],
        "headers": ["stock_pq0317.h"],
        "hooks": [
            ("bl", 0x43FA18, 0x4404D4, "bridge_rx", "BAP consumer -> frame layer: forward subscribed RX frames"),
            ("bl", 0x441F90, 0x43F9B8, "bridge_tick", "BAP main, every 10 ms: send one queued frame"),
            ("bl", 0x41EA6A, 0x440C7C, "bridge_start", "BAP start: reset the bridge state"),
            ("bw", 0x4208D4, bytes.fromhex("10b50446"), "ext_cmd_entry", "0x7266 handler prologue: commands 0x72F0-0x72F4"),
            ("bl", 0x41E9CE, 0x447EC0, "ext_put_entry", "BAP queue put (CAN receive path): note the frame's real DLC"),
            ("bl", 0x434EC0, 0x42ABB0, "bridge_rds_read", "RDS poll (tuner task): forward the raw RDS bits (M3)"),
            ("ptr", 0x44F554, 0x0040907D, "ext_precopy", "precopy[5] (0x62D): catch the trip computer (M2)"),
            ("ptr", 0x44F558, 0x0040907D, "ext_precopy", "precopy[6] (0x62B): catch the trip computer (M2)"),
            ("ptr", 0x44F55C, 0x0040907D, "ext_precopy", "precopy[7] (0x629): catch the trip computer (M2)"),
            ("ptr", 0x44F578, 0x0040907D, "ext_precopy", "precopy[14] (0x555): catch it (M2)"),
            ("ptr", 0x44F560, 0x0040AA43, "ext_precopy", "precopy[8] (0x621, fuel): catch it (M2)"),
            ("ptr", 0x44F594, 0x0040A9FD, "ext_precopy", "precopy[21] (0x35B, rpm/coolant): catch it (M2)"),
            ("ptr", 0x44F564, 0x0040A995, "ext_precopy", "precopy[9] (0x60E, units): catch it (M2)"),
            ("ptr", 0x44F57C, 0x0040A9E3, "ext_precopy", "precopy[15] (0x527, outside temperature): catch it (M2)"),
        ],
        "data": [
            (0x44F898, 0x00010698, 0x00023FE0, "MCAN0 TXBC: 2 dedicated TX buffers at message RAM 0x3FE0"),
            (0x44F8C0, 0x20400698, 0x20403FE0, "MCAN0 TX buffer address the stock driver writes (buffer 0)"),
        ],
    },
}
CFLAGS = ["-target", "thumbv7em-none-eabi", "-mcpu=cortex-m7", "-mthumb", "-mfloat-abi=soft", "-Os",
          "-ffreestanding", "-fno-builtin", "-fno-pic", "-fno-exceptions", "-fno-unwind-tables",
          "-fno-asynchronous-unwind-tables", "-ffunction-sections", "-fdata-sections", "-fno-common",
          "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]


# ---- the linker ---------------------------------------------------------------------------------------
class Obj:
    def __init__(self, path):
        e = open(path, "rb").read()
        if e[:4] != b"\x7fELF" or e[4] != 1 or e[5] != 1 or struct.unpack_from("<H", e, 0x12)[0] != 40:
            raise SystemExit("%s: not an ELF32 little-endian ARM object" % path)
        self.path, self.e = path, e
        shoff, = struct.unpack_from("<I", e, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from("<HHH", e, 0x2E)
        self.secs = [struct.unpack_from("<10I", e, shoff + i * shentsize) for i in range(shnum)]
        strtab = self.secs[shstrndx]
        self.names = [e[strtab[4] + s[0]:].split(b"\0", 1)[0].decode() for s in self.secs]
        self.syms = []
        for i, s in enumerate(self.secs):
            if s[1] == 2:                                  # SHT_SYMTAB
                st = self.secs[s[6]]
                for k in range(s[5] // 16):
                    name, value, size, info, other, shndx = struct.unpack_from("<IIIBBH", e, s[4] + 16 * k)
                    self.syms.append((e[st[4] + name:].split(b"\0", 1)[0].decode(), value, info, shndx))


def b32_decode(h1, h2):
    """imm of a 32-bit Thumb BL/B.W (T4)."""
    s = (h1 >> 10) & 1
    i1, i2 = 1 - (((h2 >> 13) & 1) ^ s), 1 - (((h2 >> 11) & 1) ^ s)
    imm = (s << 24) | (i1 << 23) | (i2 << 22) | ((h1 & 0x3FF) << 12) | ((h2 & 0x7FF) << 1)
    return imm - (1 << 25) if s else imm


def b32_encode(h1, h2, off):
    if off % 2 or not -(1 << 24) <= off < (1 << 24):
        raise SystemExit("branch offset %d out of range" % off)
    s, i1, i2 = (off >> 24) & 1, (off >> 23) & 1, (off >> 22) & 1
    j1, j2 = (1 - i1) ^ s, (1 - i2) ^ s
    return (h1 & 0xF800) | (s << 10) | ((off >> 12) & 0x3FF), (h2 & 0xD000) | (j1 << 13) | (j2 << 11) | ((off >> 1) & 0x7FF)


def movw_imm(h1, h2):
    return ((h1 & 0xF) << 12) | (((h1 >> 10) & 1) << 11) | (((h2 >> 12) & 7) << 8) | (h2 & 0xFF)


def movw_set(h1, h2, v):
    return (h1 & 0xFBF0) | ((v >> 12) & 0xF) | (((v >> 11) & 1) << 10), (h2 & 0x8F00) | (((v >> 8) & 7) << 12) | (v & 0xFF)


def link(objs, base):
    """Lay out every allocatable section from base; resolve symbols and relocations. Returns (blob, symbols)."""
    layout, addr = {}, base
    for oi, o in enumerate(objs):
        for si, s in enumerate(o.secs):
            name, flags, size, align = o.names[si], s[2], s[5], max(1, s[8])
            if not flags & 2 or size == 0:                  # SHF_ALLOC, non-empty
                continue
            if s[1] == 8 or name.startswith((".data", ".bss")) or flags & 1:   # NOBITS / writable
                raise SystemExit("%s: section %s needs RAM; keep state at a fixed address instead" % (o.path, name))
            if name.startswith((".ARM.exidx", ".ARM.extab")):
                continue                                   # unwind index ("cannot unwind"): only C++ exceptions use it
            addr = (addr + align - 1) & ~(align - 1)
            layout[(oi, si)] = addr
            addr += size
    blob = bytearray(addr - base)
    for (oi, si), a in layout.items():
        s = objs[oi].secs[si]
        blob[a - base:a - base + s[5]] = objs[oi].e[s[4]:s[4] + s[5]]
    glob = {}
    for oi, o in enumerate(objs):
        for name, value, info, shndx in o.syms:
            if info >> 4 == 1 and 0 < shndx < 0xFF00:      # STB_GLOBAL, defined
                if (oi, shndx) not in layout:
                    continue
                if name in glob:
                    raise SystemExit("symbol %s defined twice" % name)
                glob[name] = layout[(oi, shndx)] + value     # Thumb functions keep bit 0
    for oi, o in enumerate(objs):
        for si, s in enumerate(o.secs):
            if s[1] != 9:                                  # SHT_REL
                continue
            target = (oi, s[7])
            if target not in layout:
                continue
            tbase = layout[target]
            for k in range(s[5] // 8):
                off, info = struct.unpack_from("<II", o.e, s[4] + 8 * k)
                rtype, symi = info & 0xFF, info >> 8
                name, value, sinfo, shndx = o.syms[symi]
                if shndx == 0:
                    if name not in glob:
                        raise SystemExit("undefined symbol %s (use a STOCK_* address instead)" % name)
                    S = glob[name]
                elif (oi, shndx) in layout:
                    S = layout[(oi, shndx)] + value
                else:
                    raise SystemExit("relocation against a section that is not linked: %s" % name)
                P = tbase + off
                p = P - base
                if rtype in (2, 38):                       # ABS32, TARGET1
                    A, = struct.unpack_from("<I", blob, p)
                    struct.pack_into("<I", blob, p, (S + A) & 0xFFFFFFFF)
                elif rtype == 3:                           # REL32
                    A, = struct.unpack_from("<I", blob, p)
                    struct.pack_into("<I", blob, p, (S + A - P) & 0xFFFFFFFF)
                elif rtype in (10, 30):                    # THM_CALL, THM_JUMP24
                    h1, h2 = struct.unpack_from("<HH", blob, p)
                    A = b32_decode(h1, h2)
                    if rtype == 10:
                        h2 |= 0x1000                       # BL, never BLX: everything here is Thumb
                    struct.pack_into("<HH", blob, p, *b32_encode(h1, h2, (S & ~1) + A - P))
                elif rtype in (47, 48):                    # THM_MOVW_ABS_NC, THM_MOVT_ABS
                    h1, h2 = struct.unpack_from("<HH", blob, p)
                    A = movw_imm(h1, h2)
                    if A & 0x8000:
                        A -= 0x10000
                    v = (S + A) & 0xFFFFFFFF
                    struct.pack_into("<HH", blob, p, *movw_set(h1, h2, v & 0xFFFF if rtype == 47 else v >> 16))
                elif rtype in (0, 40):                     # NONE, V4BX
                    pass
                else:
                    raise SystemExit("relocation type %d not supported (%s)" % (rtype, o.path))
    return bytes(blob), glob


# ---- the objects -------------------------------------------------------------------------------------
def sha256(path):
    return hashlib.sha256(open(path, "rb").read()).hexdigest()


def compiler():
    """The first line of `clang --version`, or None without clang."""
    if not shutil.which("clang"):
        return None
    r = subprocess.run(["clang", "--version"], capture_output=True, text=True)
    return r.stdout.splitlines()[0].strip() if r.returncode == 0 and r.stdout else None


def compile_ext(spec, defines, workdir):
    """Compile the extension's sources into workdir with the clang on PATH. Run from SRC with relative names, so the
    objects do not depend on where the tree is."""
    if compiler() is None:
        raise SystemExit("--rebuild needs clang with the ARM target on PATH")
    objs = []
    for src in spec["sources"]:
        out = os.path.join(workdir, src + ".o")
        flags = CFLAGS if src.endswith(".c") else CFLAGS[:5]      # assembler: target and CPU only
        dflags = ["-D%s" % d for d in defines] if src.endswith(".c") else []
        cmd = ["clang"] + flags + dflags + ["-I", ".", "-c", src, "-o", out]
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=SRC)
        if r.returncode:
            raise SystemExit("clang failed on %s:\n%s" % (src, r.stderr))
        objs.append(out)
    return objs


def read_manifest():
    m = {"source": {}, "object": {}}
    if not os.path.exists(MANIFEST):
        raise SystemExit("no %s: use --rebuild (needs clang)" % os.path.relpath(MANIFEST, ROOT))
    for line in open(MANIFEST):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        key, _, rest = line.partition(" ")
        if key in ("source", "object"):
            name, digest = rest.split()
            m[key][name] = digest
        else:
            m[key] = rest
    return m


def prebuilt_objects(spec, defines):
    """The prebuilt objects, after checking that they are the ones the MANIFEST describes and that the sources and
    the defines are the ones they were compiled from."""
    m = read_manifest()
    rel = os.path.relpath(SRC, ROOT)
    if m.get("flags") != " ".join(CFLAGS):
        raise SystemExit("the prebuilt objects were compiled with other flags than CFLAGS: run ext_build.py prebuild, "
                         "or use --rebuild")
    if m.get("defines", "") != " ".join(defines):
        raise SystemExit("the prebuilt objects were compiled with defines %r, this build needs %r: use --rebuild" % (
            m.get("defines", ""), " ".join(defines)))
    for name in spec["sources"] + spec["headers"]:
        if m["source"].get(name) != sha256(os.path.join(SRC, name)):
            raise SystemExit("%s/%s is not the source the prebuilt objects were compiled from: run ext_build.py "
                             "prebuild with %s, or use --rebuild" % (rel, name, m.get("compiler", "the same compiler")))
    paths = []
    for src in spec["sources"]:
        p = os.path.join(PREBUILT, src + ".o")
        if not os.path.exists(p) or m["object"].get(src + ".o") != sha256(p):
            raise SystemExit("%s/prebuilt/%s.o is missing or not the one in its MANIFEST" % (rel, src))
        paths.append(p)
    return paths, m.get("compiler", "?")


def write_manifest(spec, defines, objdir, cc):
    lines = ["# Written by tools/radio-bin/ext_build.py prebuild. Do not edit: the default build checks the flags, the",
             "# defines and every hash against the files.",
             "compiler %s" % cc,
             "flags %s" % " ".join(CFLAGS),
             "defines %s" % " ".join(defines)]
    lines += ["source %s %s" % (n, sha256(os.path.join(SRC, n))) for n in spec["sources"] + spec["headers"]]
    lines += ["object %s.o %s" % (n, sha256(os.path.join(objdir, n + ".o"))) for n in spec["sources"]]
    return "\n".join(lines) + "\n"


def lock_key(stock, ext, audio_source, guard):
    return (hashlib.md5(stock).hexdigest(), ext, audio_source, guard)


# ---- the build ----------------------------------------------------------------------------------------
def build(stock, ext="bridge", defines=(), guard=True, audio_source=DEFAULT_AUDIO_SOURCE, rebuild=False, objdir=None):
    """(image, log lines, symbols). Without rebuild: the prebuilt objects, only for a configuration in LOCK, and the
    image must be LOCK's. objdir: link these compiled objects instead (prebuild)."""
    spec = EXTENSIONS[ext]
    if hashlib.md5(stock).hexdigest() != spec["stock"]:
        raise SystemExit("refusing: %s is described for the stock image md5 %s only" % (ext, spec["stock"]))
    if audio_source is not None and audio_source not in audiosd_patch.SOURCES:
        raise SystemExit("--audio-source 0x%02x is not one of %s" % (audio_source, sorted(audiosd_patch.SOURCES)))
    # A --define makes another program: no LOCK entry has one.
    key = None if defines else lock_key(stock, ext, audio_source, guard)
    defines = list(defines) + (["AUDIO_SOURCE_PATCH=1"] if audio_source is not None else [])
    log = []
    if objdir:
        paths = [os.path.join(objdir, s + ".o") for s in spec["sources"]]
    elif rebuild:
        work = tempfile.mkdtemp(prefix="ext-build.")
        paths = compile_ext(spec, defines, work)
        log.append("objects: compiled with %s (--rebuild)" % compiler())
    else:
        if key not in LOCK:
            raise SystemExit("refusing: the prebuilt objects are for the tested configuration only (--audio-source 0x%02x, "
                             "the guard, no --define); anything else needs --rebuild" % DEFAULT_AUDIO_SOURCE)
        paths, cc = prebuilt_objects(spec, defines)
        log.append("objects: %s (%s)" % (os.path.relpath(PREBUILT, ROOT), cc))
    objs = [Obj(p) for p in paths]
    base = radio_bin.FLASH + ((len(stock) + 15) & ~15)
    blob, syms = link(objs, base)
    out = bytearray(stock) + b"\xFF" * (base - radio_bin.FLASH - len(stock)) + blob
    log.append("extension %s: %d bytes at 0x%x-0x%x" % (ext, len(blob), base, base + len(blob)))
    for kind, site, expect, sym, why in spec["hooks"]:
        if sym not in syms:
            raise SystemExit("hook target %s is not defined" % sym)
        off = site - radio_bin.FLASH
        if kind == "bl":
            have = safe_boot.bl_decode(stock, site)
            if have != expect:
                raise SystemExit("refusing: 0x%x is not bl 0x%x" % (site, expect))
            out[off:off + 4] = safe_boot.bl_encode(site, syms[sym] & ~1)
            log.append("hook  0x%x  bl 0x%x -> bl %s (0x%x): %s" % (site, expect, sym, syms[sym] & ~1, why))
        elif kind == "ptr":
            have = struct.unpack_from("<I", stock, off)[0]
            if have != expect:
                raise SystemExit("refusing: word at 0x%x is 0x%08x, not 0x%08x" % (site, have, expect))
            if not syms[sym] & 1:
                raise SystemExit("ptr hook %s is not a Thumb function" % sym)
            struct.pack_into("<I", out, off, syms[sym])
            log.append("hook  0x%x  word 0x%08x -> %s (0x%08x): %s" % (site, expect, sym, syms[sym], why))
        elif kind == "bw":
            if stock[off:off + len(expect)] != expect:
                raise SystemExit("refusing: 0x%x does not hold %s" % (site, expect.hex()))
            h1, h2 = b32_encode(0xF000, 0x9000, (syms[sym] & ~1) - (site + 4))
            patch = struct.pack("<HH", h1, h2) + b"\x00\xbf" * ((len(expect) - 4) // 2)
            out[off:off + len(expect)] = patch
            log.append("hook  0x%x  %s -> b.w %s (0x%x): %s" % (site, expect.hex(), sym, syms[sym] & ~1, why))
    for addr, old, new, why in spec["data"]:
        off = addr - radio_bin.FLASH
        if struct.unpack_from("<I", stock, off)[0] != old:
            raise SystemExit("refusing: word at 0x%x is not 0x%08x" % (addr, old))
        struct.pack_into("<I", out, off, new)
        log.append("data  0x%x  0x%08x -> 0x%08x: %s" % (addr, old, new, why))
    if audio_source is not None:
        for addr, old, new, why in audiosd_patch.sites(audio_source):
            off = addr - radio_bin.FLASH
            if bytes(out[off:off + len(old)]) != old:
                raise SystemExit("refusing: 0x%x holds %s, not %s" % (addr, out[off:off + len(old)].hex(), old.hex()))
            out[off:off + len(new)] = new
            log.append("audio 0x%x  %s -> %s: %s" % (addr, old.hex(), new.hex(), why))
    img = radio_bin.fix_crc(bytes(out), "pq")
    if guard:
        img, info = safe_boot.add(img, "pq")
        log.append("guard at 0x%x (limit %d), healthy point 0x%x" % (info["guard"], info["limit"], info["healthy"]))
    md5 = hashlib.md5(img).hexdigest()
    want = LOCK.get(key)
    if want == md5:
        log.append("image md5 %s: the tested image (LOCK)" % md5)
    elif not rebuild and not objdir:
        raise SystemExit("refusing: the image's md5 is %s, LOCK says %s" % (md5, want))
    elif want:
        log.append("WARNING: image md5 %s, not the tested image %s: this compiler gives other bytes than the "
                   "prebuilt objects. It has not run in a car; every gate still applies." % (md5, want))
    else:
        log.append("WARNING: image md5 %s: a configuration that is not in LOCK, never tested in a car" % md5)
    return img, log, syms


def prebuild(stock, accept):
    spec = EXTENSIONS["bridge"]
    cc = compiler()
    if cc is None:
        raise SystemExit("prebuild needs clang with the ARM target on PATH")
    defines = ["AUDIO_SOURCE_PATCH=1"]
    work = tempfile.mkdtemp(prefix="ext-prebuild.")
    compile_ext(spec, defines, work)
    img, log, syms = build(stock, objdir=work)
    md5 = hashlib.md5(img).hexdigest()
    want = LOCK[lock_key(stock, "bridge", DEFAULT_AUDIO_SOURCE, True)]
    print("%s: image md5 %s (LOCK %s)" % (cc, md5, want))
    if md5 != want and not accept:
        raise SystemExit("refusing: the objects would not give the LOCK image; nothing written")
    os.makedirs(PREBUILT, exist_ok=True)
    for s in spec["sources"]:
        shutil.copyfile(os.path.join(work, s + ".o"), os.path.join(PREBUILT, s + ".o"))
    open(MANIFEST, "w").write(write_manifest(spec, defines, PREBUILT, cc))
    print("wrote %s" % os.path.relpath(PREBUILT, ROOT))
    if md5 != want:
        print("now set LOCK in %s to %s" % (os.path.relpath(__file__, ROOT), md5))
    return 0


def main(argv):
    if len(argv) >= 3 and argv[1] == "prebuild":
        return prebuild(open(argv[2], "rb").read(), "--accept-new-lock" in argv[3:])
    if len(argv) < 4 or argv[1] != "build":
        sys.exit(__doc__.split("Steps,", 1)[0].strip())
    ap = argparse.ArgumentParser(prog="ext_build.py build")
    ap.add_argument("stock")
    ap.add_argument("out")
    ap.add_argument("--ext", default="bridge", choices=sorted(EXTENSIONS))
    ap.add_argument("--define", action="append", default=[])
    ap.add_argument("--audio-source", default="0x%02x" % DEFAULT_AUDIO_SOURCE)
    ap.add_argument("--no-guard", action="store_true")
    ap.add_argument("--rebuild", action="store_true")
    ap.add_argument("--map", action="store_true")
    a = ap.parse_args(argv[2:])
    src = None if a.audio_source == "none" else int(a.audio_source, 0)
    img, log, syms = build(open(a.stock, "rb").read(), a.ext, a.define, not a.no_guard, src, a.rebuild)
    open(a.out, "wb").write(img)
    print("\n".join(log))
    if a.map:
        for name, addr in sorted(syms.items(), key=lambda kv: kv[1]):
            print("  0x%08x %s" % (addr, name))
    print("wrote %s; next: patch_lint.py %s --against %s --platform pq --emulate" % (a.out, a.out, a.stock))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
