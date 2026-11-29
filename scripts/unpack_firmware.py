#!/usr/bin/env python3
"""Unpack the whole SW0317 update for research and the QEMU emulator. Runs in the tools image (scripts/unpack_firmware.sh).

    python3 -I unpack_firmware.py FIRMWARE.bin OUT

OUT gets:
  os/                  os.bin's items as they are (uImage, dra7-mib2-g.dtb, MLO, mbr.bin, targetfs.bin, ...)
  kernel.decompressed  the plain kernel image from os/uImage
  rootfs/              the root file system (os/targetfs.bin, ext4)
  minifs/              the small recovery file system (os/uramdisk.img, ext4), when present
  svp/                 /svp (svp.bin, a tar)
  app-pkg/             app-pkg.bin (a tar of .pkg files)
  apps/<package>/      each .pkg unpacked
  radio.bin            the update's radio.bin member, as it is
Nothing from the image is run; ext4 images are read with debugfs, tars with tar.
"""
import gzip, os, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # run with python3 -I, which leaves this folder out
import firmware_image as fwimage  # noqa: E402

fw, out = sys.argv[1:3]
data = open(fw, "rb").read()
parts = fwimage.outer_parts(data)
items = fwimage.os_items(parts["os.bin"])
os.makedirs(out + "/os")
for name, body in items.items():
    if "/" in name or name in (".", ".."):
        sys.exit("unexpected os.bin item name %r" % name)
    open(out + "/os/" + name, "wb").write(body)
open(out + "/kernel.decompressed", "wb").write(fwimage.kernel(items["uImage"]))
if "radio.bin" in parts:
    open(out + "/radio.bin", "wb").write(parts["radio.bin"])


def ext4(item, folder):
    image = "/tmp/" + folder + ".ext4"
    open(image, "wb").write(gzip.decompress(items[item]))
    os.makedirs(out + "/" + folder)
    subprocess.run(["debugfs", "-R", "rdump / " + out + "/" + folder, image], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.remove(image)


def untar(path, folder):
    os.makedirs(folder, exist_ok=True)
    subprocess.run(["tar", "-xf", path, "-C", folder, "--no-same-owner"], check=True)


ext4("targetfs.bin", "rootfs")
if "uramdisk.img" in items:
    ext4("uramdisk.img", "minifs")
for member, folder in (("svp.bin", "svp"), ("app-pkg.bin", "app-pkg")):
    tmp = "/tmp/" + member
    open(tmp, "wb").write(parts[member])
    untar(tmp, out + "/" + folder)  # tar finds out itself that they are gzip'd
    os.remove(tmp)
for dirpath, _, files in os.walk(out + "/app-pkg"):
    for f in sorted(files):
        if f.endswith(".pkg"):
            untar(os.path.join(dirpath, f), out + "/apps/" + f[:-4])
print("os/: " + ", ".join(sorted(items)))
