#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for radio_bin.py: every stock image passes, every way of getting it wrong fails.

usage: python3 -I tests/radio-bin/test_radio_bin.py [PQ0317_radio.bin] [PQ0358_radio.bin] [MQB0394_radio.bin]
Images are not in the repo (vendor firmware). The SW0317 one is needed: the argument, $RADIO_BIN, or
firmware/extracted/radio.bin (scripts/unpack_firmware.sh). SW0358 ($RADIO_BIN_0358) and the MQB SW0394
($RADIO_BIN_MQB) are optional. With $FIRMWARE (the stock SW0317 update and its .md5), the container checks run too.
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOL = os.path.join(ROOT, "tools", "radio-bin", "radio_bin.py")
DEFAULT = [
    os.environ.get("RADIO_BIN") or os.path.join(ROOT, "firmware", "extracted", "radio.bin"),
    os.environ.get("RADIO_BIN_0358", ""),
    os.environ.get("RADIO_BIN_MQB", ""),
]
PLATFORM = ["pq", "pq", "mqb"]
passed = failed = 0
tmp = tempfile.mkdtemp(prefix="radio-bin-test.")


def run(*args):
    p = subprocess.run([sys.executable, "-I", TOOL] + list(args), capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def consistent(d):
    """The byte sum and the complements, worked out here without radio_bin (as mcu-crc.py reads them): the CRCs
    in use (3 bootloader blocks, info, one per region) complemented at 0x6054, then the sum's complement, then
    0xFF to 0x60d4; the sum over the image padded with 0xFF to 1 MB."""
    hw = struct.unpack_from("<26H", d, 0x6030)
    crcs = list(hw[6:10]) + list(hw[10:10 + (len(d) + 0x1FFFF) // 0x20000])
    at = 0x6054 + 2 * len(crcs)
    s = struct.unpack_from("<I", d, 0x6038)[0]
    return (all(struct.unpack_from("<H", d, 0x6054 + 2 * i)[0] == (~c & 0xFFFF) for i, c in enumerate(crcs))
            and struct.unpack_from("<I", d, at)[0] == (~s & 0xFFFFFFFF)
            and set(d[at + 4:0x60D4]) <= {0xFF}
            and (sum(d) + 0xFF * (0x100000 - len(d))) & 0xFFFFFFFF == s)


def expect(name, cond, out=""):
    global passed, failed
    if cond:
        passed += 1
        print("ok    " + name)
    else:
        failed += 1
        print("FAIL  " + name)
        print("      " + "\n      ".join(l for l in out.splitlines() if l.startswith(("FAIL", "RESULT", "refusing", "Trace"))))


def write(name, data):
    p = os.path.join(tmp, name)
    open(p, "wb").write(data)
    return p


def mutate(d, off, xor=0x01):
    d = bytearray(d)
    d[off] ^= xor
    return bytes(d)


paths = sys.argv[1:] or DEFAULT
if not os.path.exists(paths[0]):
    sys.exit("no stock SW0317 radio.bin at %r: pass its path, set RADIO_BIN, or run scripts/unpack_firmware.sh" % paths[0])
for path, plat in zip(paths, PLATFORM):
    if not path or not os.path.exists(path):
        print("skip  %s image (none given)" % plat)
        continue
    tag = "%s %s" % (plat, os.path.basename(os.path.dirname(path)))
    d = open(path, "rb").read()
    other = "mqb" if plat == "pq" else "pq"

    rc, out = run("check", path, "--platform", plat)
    expect("%s: stock passes" % tag, rc == 0 and "RESULT PASS" in out, out)
    expect("%s: stock: bootloader CRCs, byte sum and complements consistent and reported" % tag,
           consistent(d) and "ok    bootloader block CRCs" in out and "ok    byte sum" in out, out)
    rc, out = run("check", path, "--platform", other)
    expect("%s: refused for the other platform" % tag, rc == 1 and "project" in out and "bootloader" in out, out)
    rc, out = run("check", path)
    expect("%s: --platform is required" % tag, rc != 0 and "--platform" in out, out)

    # one bit in the application
    app = write("app.bin", mutate(d, 0x30000))
    rc, out = run("check", app, "--platform", plat)
    expect("%s: app byte flipped -> region CRC fails" % tag, rc == 1 and "FAIL  region 1" in out, out)
    fixed = os.path.join(tmp, "app-fixed.bin")
    rc, out = run("fix-crc", app, fixed, "--platform", plat)
    rc2, out2 = run("check", fixed, "--platform", plat)
    expect("%s: fix-crc makes the CRCs consistent again" % tag, rc == 0 and rc2 == 0 and "not a known stock image" in out2, out + out2)
    rc, out = run("check", fixed, "--platform", plat, "--against", path)
    expect("%s: --against lists the change and passes (app only)" % tag, rc == 0 and "1 bytes differ from the reference outside the CRC fields, in 1 ranges: 0x30000-0x30000" in out, out)

    # the byte sum and the complements
    fd = open(fixed, "rb").read()
    expect("%s: fix-crc of a patched app writes a new, consistent byte sum and complements" % tag,
           consistent(fd) and fd[0x6038:0x603C] != d[0x6038:0x603C] and "ok    byte sum" in out2, out2)
    sf = os.path.join(tmp, "stock-fixed.bin")
    rc, out = run("fix-crc", path, sf, "--platform", plat)
    expect("%s: fix-crc of the stock image reproduces it byte for byte" % tag, rc == 0 and open(sf, "rb").read() == d, out)
    old = bytearray(fd)                         # what fix-crc wrote before: the CRCs only
    old[0x6038:0x603C] = d[0x6038:0x603C]
    old[0x6054:0x6070] = d[0x6054:0x6070]
    rc, out = run("check", write("old-fix.bin", bytes(old)), "--platform", plat)
    expect("%s: stale byte sum and complements -> WARN, not FAIL (the bootloader does not check them)" % tag,
           rc == 0 and "WARN  CRC complements" in out and "byte sum" in out and "fix-crc writes them" in out, out)
    n0 = (len(d) + 0x1FFFF) // 0x20000
    gp = write("grown.bin", d + b"\x00" * (n0 * 0x20000 + 0x10 - len(d)))
    run("fix-crc", gp, gp + ".f", "--platform", plat)
    g = open(gp + ".f", "rb").read()
    expect("%s: grown into region %d: one more complement, and the sum's moves along" % (tag, n0),
           consistent(g) and struct.unpack_from("<H", g, 0x6030 + 2 * (10 + n0))[0] != 0)
    sp_ = write("shrunk.bin", g[:len(d)])
    run("fix-crc", sp_, sp_ + ".f", "--platform", plat)
    expect("%s: cut back to the stock length: fix-crc gives the stock image again (nothing stale)" % tag,
           open(sp_ + ".f", "rb").read() == d)

    # bootloader
    bl = write("bl.bin", mutate(d, 0x1000))
    rc, out = run("check", bl, "--platform", plat)
    expect("%s: bootloader byte flipped -> fails" % tag, rc == 1 and "FAIL  bootloader" in out, out)
    rc, out = run("fix-crc", bl, os.path.join(tmp, "bl-fixed.bin"), "--platform", plat)
    expect("%s: fix-crc refuses an unknown bootloader" % tag, rc != 0 and "refusing" in out, out)

    # version string (covered by the info CRC)
    ver = write("ver.bin", mutate(d, 0x6024, 0x02))
    rc, out = run("check", ver, "--platform", plat)
    expect("%s: version changed -> info CRC fails" % tag, rc == 1 and "FAIL  info CRC" in out, out)

    # info block changed outside the CRC fields, CRCs recomputed: --against must still catch it
    blk = bytearray(d)
    blk[0x6100] = 0x00
    blk_p = write("blk.bin", bytes(blk))
    run("fix-crc", blk_p, blk_p + ".f", "--platform", plat)
    rc, out = run("check", blk_p + ".f", "--platform", plat, "--against", path)
    expect("%s: info-block change below the app is flagged against stock" % tag, rc == 1 and "changes below the application" in out, out)

    # reset vector out of the app, CRCs recomputed
    vec = bytearray(d)
    struct.pack_into("<I", vec, 0x8004, 0x00401001)
    vec_p = write("vec.bin", bytes(vec))
    run("fix-crc", vec_p, vec_p + ".f", "--platform", plat)
    rc, out = run("check", vec_p + ".f", "--platform", plat)
    expect("%s: reset vector into the bootloader -> fails" % tag, rc == 1 and "FAIL  app reset vector" in out, out)

    # stack pointer outside SRAM
    sp = bytearray(d)
    struct.pack_into("<I", sp, 0x8000, 0x10000000)
    sp_p = write("sp.bin", bytes(sp))
    run("fix-crc", sp_p, sp_p + ".f", "--platform", plat)
    rc, out = run("check", sp_p + ".f", "--platform", plat)
    expect("%s: initial SP outside SRAM -> fails" % tag, rc == 1 and "FAIL  app initial SP" in out, out)

    # larger than the flash
    big = write("big.bin", d + b"\x00" * (0x100000 + 0x10 - len(d)))
    rc, out = run("check", big, "--platform", plat)
    expect("%s: image larger than the flash -> fails" % tag, rc == 1 and "past the end of flash" in out, out)
    rc, out = run("fix-crc", big, big + ".f", "--platform", plat)
    expect("%s: fix-crc refuses an image larger than the flash" % tag, rc != 0, out)

    # truncated
    short = write("short.bin", d[:0x7000])
    rc, out = run("check", short, "--platform", plat)
    expect("%s: truncated image -> fails" % tag, rc == 1, out)

# the whole stock update container ($FIRMWARE), and one with a patched radio.bin put in the way the build does it
FW = os.environ.get("FIRMWARE", "")
if FW and os.path.exists(FW) and os.path.exists(FW + ".md5"):
    got = os.path.join(tmp, "from-update.bin")
    rc, out = run("check-update", FW, "--platform", "pq", "--out", got)
    expect("stock update: passes, its MCU image is stock SW0317", rc == 0 and "stock image: PQ SW0317" in out, out)
    expect("check-update --out writes the update's radio.bin (the SW0317 one)",
           os.path.exists(got) and open(got, "rb").read() == open(paths[0], "rb").read())
    rc, out = run("check-update", FW, "--platform", "mqb")
    expect("stock PQ update checked as MQB: refused", rc == 1 and "sidecar PROJECT GEN2_PQ_MP2017" in out, out)
    d = bytearray(open(paths[0], "rb").read())
    d[0x30000] ^= 1
    p = write("patched-app.bin", d)
    run("fix-crc", p, p + ".f", "--platform", "pq")
    new = os.path.join(tmp, "update.bin")
    r = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "desay_repack.py"), FW, new, "radio.bin=" + p + ".f"],
                       capture_output=True, text=True)
    rc, out = run("check-update", new, "--platform", "pq")
    expect("an update with a patched radio.bin (tools/desay_repack.py): passes, reported as not stock",
           r.returncode == 0 and rc == 0 and "not a known stock image" in out and "container md5" in out, r.stderr + out)
    rc, out = run("check-update", new, "--platform", "pq", "--out", got)
    expect("... and --out gives exactly the patched radio.bin", open(got, "rb").read() == open(p + ".f", "rb").read())
    data = bytearray(open(new, "rb").read())
    rec = next(b for b in range(0x200, 0x200000, 0x200) if data[b + 8:b + 0x48].split(b"\0")[0] == b"radio.bin")
    data[struct.unpack_from("<I", data, rec + 4)[0] + 0x30000] ^= 1
    open(new, "wb").write(data)
    rc, out = run("check-update", new, "--platform", "pq", "--out", got + ".bad")
    expect("a container whose radio.bin was damaged after packing: fails (md5 and region CRC), nothing written",
           rc == 1 and "FAIL  container md5" in out and "FAIL  region 1" in out and not os.path.exists(got + ".bad"), out)
    for f in (new, new + ".md5"):
        os.remove(f)
else:
    print("skip  the update container checks (set FIRMWARE to the stock SW0317 update)")

print("%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
