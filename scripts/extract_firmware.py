#!/usr/bin/env python3
"""Extract what the build needs from the user's SW0317 image. Runs in the tools image."""
import gzip, hashlib, json, os, struct, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # run with python3 -I, which leaves this folder out
import firmware_image as fwimage  # noqa: E402

fw, out = sys.argv[1:3]
emulator_dir = sys.argv[3] if len(sys.argv) > 3 else None  # also keep what emulator/prepare.sh needs
pins = dict(l.strip().split("=", 1) for l in open("/p/config/pins.env") if "=" in l and not l.startswith("#"))
data = open(fw, "rb").read()
if hashlib.sha256(data).hexdigest() != pins["FIRMWARE_SHA256"]:
    sys.exit("this is not the SW0317 image the project was built against")
os.makedirs(out, exist_ok=True)
parts = fwimage.outer_parts(data)
open(out + "/svp.bin", "wb").write(parts["svp.bin"])
items = fwimage.os_items(parts["os.bin"])

open(out + "/mbr.bin", "wb").write(items["mbr.bin"])

open(out + "/kernel.decompressed", "wb").write(fwimage.kernel(items["uImage"]))

rootfs = out + "/targetfs.ext4"
open(rootfs, "wb").write(gzip.decompress(items["targetfs.bin"]))
subprocess.run(["rm", "-rf", out + "/rootfs"], check=True)
os.makedirs(out + "/rootfs")
subprocess.run(["debugfs", "-R", "rdump /lib/modules " + out + "/rootfs", rootfs], check=True, stderr=subprocess.DEVNULL)
if emulator_dir:
    os.makedirs(emulator_dir + "/extracted/os", exist_ok=True)
    os.replace(rootfs, emulator_dir + "/extracted/os/targetfs.ext4")
    for name in ("svp.bin", "app-pkg.bin"):
        open(emulator_dir + "/" + name, "wb").write(parts[name])
else:
    os.remove(rootfs)

def versions(path):
    b = open(path, "rb").read()
    shoff, = struct.unpack_from("<I", b, 32)
    entsize, count, strndx = struct.unpack_from("<HHH", b, 46)
    secs = [struct.unpack_from("<10I", b, shoff + i * entsize) for i in range(count)]
    names = secs[strndx][4]
    for s in secs:
        if b[names + s[0]:].split(b"\0", 1)[0] == b"__versions":
            for o in range(s[4], s[4] + s[5], 64):
                yield b[o + 4:o + 64].split(b"\0", 1)[0].decode(), struct.unpack_from("<I", b, o)[0]

crcs = {}
mods = 0
for d, _, files in os.walk(out + "/rootfs"):
    for f in files:
        if f.endswith(".ko"):
            mods += 1
            for n, c in versions(os.path.join(d, f)):
                crcs[n] = "0x%08x" % c
json.dump(crcs, open(out + "/module-import-crcs.json", "w"), sort_keys=True)
print("extracted", {k: len(v) for k, v in parts.items()}, "modules", mods, "imports", len(crcs))
