#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for ext_build.py: the prebuilt objects, the LOCK, --rebuild, and what the default build refuses.

usage: python3 -I tests/radio-bin/test_ext_build.py [PQ0317_radio.bin]     (a few seconds; clang for the --rebuild part)
The image: the argument, $RADIO_BIN, or firmware/extracted/radio.bin. Pure Python apart from clang.
"""
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOLS = os.path.join(ROOT, "tools", "radio-bin")
sys.path.insert(0, TOOLS)
import ext_build  # noqa: E402
import radio_bin  # noqa: E402
import safe_boot  # noqa: E402

PQ = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("RADIO_BIN") or os.path.join(ROOT, "firmware", "extracted", "radio.bin")
passed = failed = 0


def expect(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print("ok    " + name)
    else:
        failed += 1
        print("FAIL  " + name + ("\n      %s" % (detail,) if detail != "" else ""))


def refused(fn):
    try:
        fn()
    except SystemExit as e:
        return str(e)
    return None


def cli(*args):
    p = subprocess.run([sys.executable, "-I", os.path.join(TOOLS, "ext_build.py")] + list(args), capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


if not os.path.exists(PQ):
    sys.exit("no stock SW0317 radio.bin at %r: pass its path, set RADIO_BIN, or run scripts/unpack_firmware.sh" % PQ)
stock = open(PQ, "rb").read()
expect("the image is the stock SW0317 radio.bin", hashlib.md5(stock).hexdigest() == ext_build.PQ0317)
LOCKED = ext_build.LOCK[ext_build.lock_key(stock, "bridge", ext_build.DEFAULT_AUDIO_SOURCE, True)]
tmp = tempfile.mkdtemp(prefix="ext-build-test.")

# ---- the prebuilt objects ----------------------------------------------------------------------------------
spec = ext_build.EXTENSIONS["bridge"]
paths, cc = ext_build.prebuilt_objects(spec, ["AUDIO_SOURCE_PATCH=1"])
expect("the prebuilt objects match their MANIFEST: flags, defines, sources and object hashes (%s)" % cc,
       [os.path.basename(p) for p in paths] == ["bridge.c.o", "stub.s.o"])
blobs = b"".join(open(p, "rb").read() for p in paths)
expect("the prebuilt objects hold no local path", b"/Users/" not in blobs and b"/home/" not in blobs and b"/tmp/" not in blobs)

img, log, syms = ext_build.build(stock)
expect("default build: the prebuilt objects give the LOCK image %s" % LOCKED, hashlib.md5(img).hexdigest() == LOCKED, log[-1])
expect("default build: no compiler is run", any(l.startswith("objects: src/mcu-bridge/prebuilt") for l in log), log[:1])
r = radio_bin.check(img, "pq", stock)
expect("default build: radio_bin check --against stock passes", not r.failed, [l for l in r.lines if l.startswith("FAIL")])
ok, msg = safe_boot.verify(img, stock)
expect("default build: the safe-boot guard is on top (%s)" % msg, ok, msg)

out = os.path.join(tmp, "radio.bin")
rc, text = cli("build", PQ, out)
expect("CLI build: exit 0, the LOCK image written", rc == 0 and open(out, "rb").read() == img and "the tested image (LOCK)" in text, text)

# ---- what the default build refuses -------------------------------------------------------------------------
expect("a non-stock input is refused", refused(lambda: ext_build.build(img)))
for name, kw in (("--audio-source none", {"audio_source": None}), ("--audio-source 0x0b", {"audio_source": 0x0B}),
                 ("--no-guard", {"guard": False}), ("--define", {"defines": ["X=1"]})):
    e = refused(lambda: ext_build.build(stock, **kw))
    expect("without --rebuild, %s is refused (only the tested configuration links from the prebuilt objects)" % name,
           e and "needs --rebuild" in e, e)
rc, text = cli("build", PQ, out, "--audio-source", "none")
expect("CLI: --audio-source none without --rebuild exits non-zero", rc != 0 and "needs --rebuild" in text, text)


def with_copy(change):
    """Run the default build against a copy of src/mcu-bridge changed by change(dir)."""
    src = os.path.join(tmp, "src-%d" % len(os.listdir(tmp)))
    shutil.copytree(ext_build.SRC, src)
    change(src)
    saved = ext_build.SRC, ext_build.PREBUILT, ext_build.MANIFEST
    ext_build.SRC, ext_build.PREBUILT = src, os.path.join(src, "prebuilt")
    ext_build.MANIFEST = os.path.join(ext_build.PREBUILT, "MANIFEST")
    try:
        return refused(lambda: ext_build.build(stock))
    finally:
        ext_build.SRC, ext_build.PREBUILT, ext_build.MANIFEST = saved


def edit_source(src):
    with open(os.path.join(src, "bridge.c"), "a") as f:
        f.write("/* changed */\n")


def edit_header(src):
    with open(os.path.join(src, "stock_pq0317.h"), "a") as f:
        f.write("/* changed */\n")


def flip_object(src):
    p = os.path.join(src, "prebuilt", "bridge.c.o")
    d = bytearray(open(p, "rb").read())
    d[0x40] ^= 1
    open(p, "wb").write(d)


def drop_manifest(src):
    os.remove(os.path.join(src, "prebuilt", "MANIFEST"))


e = with_copy(edit_source)
expect("a changed bridge.c is refused until the objects are rebuilt", e and "bridge.c is not the source" in e, e)
e = with_copy(edit_header)
expect("a changed stock_pq0317.h is refused too", e and "stock_pq0317.h is not the source" in e, e)
e = with_copy(flip_object)
expect("a prebuilt object that is not the one in the MANIFEST is refused", e and "not the one in its MANIFEST" in e, e)
e = with_copy(drop_manifest)
expect("no MANIFEST: refused, pointing at --rebuild", e and "--rebuild" in e, e)
saved = dict(ext_build.LOCK)
ext_build.LOCK[ext_build.lock_key(stock, "bridge", 0x10, True)] = "0" * 32
e = refused(lambda: ext_build.build(stock))
ext_build.LOCK.clear()
ext_build.LOCK.update(saved)
expect("an image that differs from the LOCK fails the default build", e and "LOCK says" in e, e)

# ---- --rebuild ---------------------------------------------------------------------------------------------------
have = ext_build.compiler()
if have is None:
    print("skip  --rebuild: no clang on PATH")
else:
    img2, log2, syms2 = ext_build.build(stock, rebuild=True)
    same = hashlib.md5(img2).hexdigest() == LOCKED
    expect("--rebuild with %s: %s" % (have, "the LOCK image (this is the compiler the objects came from)" if same
                                      else "another image, and the build says it is not the tested one"),
           (same and have == cc) or (not same and any(l.startswith("WARNING") and "not the tested image" in l for l in log2)),
           log2[-1])
    r = radio_bin.check(img2, "pq", stock)
    expect("--rebuild: the image passes radio_bin check --against stock and carries the guard",
           not r.failed and safe_boot.verify(img2, stock)[0], [l for l in r.lines if l.startswith("FAIL")])
    expect("--rebuild: the same symbols as the prebuilt objects", sorted(syms2) == sorted(syms), sorted(set(syms2) ^ set(syms)))
    img3, log3, _ = ext_build.build(stock, audio_source=None, rebuild=True)
    expect("--rebuild --audio-source none: built, flagged as never tested in a car",
           any("not in LOCK" in l for l in log3) and img3[:0x8000] != img2[:0x8000], log3[-1])

shutil.rmtree(tmp, ignore_errors=True)
print("\n%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
