#!/usr/bin/env python3
"""Check built modules against the CRCs recovered from the radio firmware.
usage: check-imports.py RADIO_SYMVERS KERNEL_TREE DRIVER_DIR"""
import re, sys
radio_file, tree, driver = sys.argv[1:4]
VERMAGIC = "3.14.57 SMP preempt mod_unload modversions ARMv7 thumb2 p2v8"
radio = {f[1]: int(f[0], 16) for f in (l.split("\t") for l in open(radio_file))}
built = {f[1]: f[2] for f in (l.rstrip("\n").split("\t") for l in open(tree + "/Module.symvers"))}
mods = {"cfg80211": tree + "/net/wireless/cfg80211", "btusb": tree + "/drivers/bluetooth/btusb",
        "rfcomm": tree + "/net/bluetooth/rfcomm/rfcomm", "8821cu": driver + "/8821cu"}
ours = {s for s, owner in built.items() if owner.split("/")[-1] in mods}
bad = 0
for name, path in mods.items():
    text = open(path + ".mod.c").read()
    imports = re.findall(r'\{\s*(0x[0-9a-f]+),\s*(?:__VMLINUX_SYMBOL_STR\()?"?([A-Za-z0-9_.]+)', text)
    ok = sibling = 0; wrong = []; missing = []
    for crc, sym in imports:
        if sym in ours and sym not in radio: sibling += 1
        elif sym in radio and radio[sym] == int(crc, 16): ok += 1
        elif sym in radio: wrong.append(sym)
        else: missing.append(sym)
    m = re.search(r"vermagic=([ -~]+)", open(path + ".ko", "rb").read().decode("latin1"))
    magic = m.group(1).strip() if m else ""
    good = not wrong and not missing and magic == VERMAGIC and bool(imports)
    bad += not good
    print("%-9s imports %3d radio-match %3d our-modules %3d CRC-mismatch %d missing %d vermagic %s"
          % (name, len(imports), ok, sibling, len(wrong), len(missing), "ok" if magic == VERMAGIC else repr(magic)))
    for s in wrong + missing: print("   ", s)
print("RESULT", "PASS" if not bad else "FAIL")
sys.exit(bool(bad))
