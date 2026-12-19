#!/usr/bin/env python3
"""Offline checks of the generated image. usage: test_package.py STOCK.bin OUT_DIR"""
import hashlib, os, re, struct, sys, tarfile, tempfile

stock_path, out = sys.argv[1:3]
image_path = os.path.join(out, os.path.basename(stock_path))
fails = 0
def check(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ((" - " + str(detail)) if detail and not ok else ""))
    fails += not ok

def parts(d):
    r = {}
    for b in range(0x200, 0x200000, 0x200):
        if struct.unpack_from("<I", d, b)[0] != 0x81488148:
            break
        off = struct.unpack_from("<I", d, b + 4)[0]; size = struct.unpack_from("<I", d, b + 0x28)[0]
        r[d[b + 8:b + 0x48].split(b"\0")[0].decode()] = d[off:off + size]
    return r

stock = open(stock_path, "rb").read(); new = open(image_path, "rb").read()
a, b = parts(stock), parts(new)
check("same components", list(a) == list(b), list(b))
# The radio MCU firmware (docs/radio-mcu.md): stock, unless the build was asked for the CAN bridge (WCP_RADIO_BIN=1).
radio_on = os.environ.get("WCP_RADIO_BIN", "0") == "1"
diff = sorted(k for k in a if a[k] != b[k])
check("only svp.bin and radio.bin differ" if radio_on else "only svp.bin differs (radio.bin is stock)",
      diff == (["radio.bin", "svp.bin"] if radio_on else ["svp.bin"]), diff)
if radio_on:
    sys.path.insert(0, "/p/tools/radio-bin")
    import ext_build
    want = ext_build.LOCK.get((hashlib.md5(a["radio.bin"]).hexdigest(), "bridge", ext_build.DEFAULT_AUDIO_SOURCE, True))
    check("radio.bin is the gated CAN bridge image (md5 %s)" % want, hashlib.md5(b["radio.bin"]).hexdigest() == want,
          hashlib.md5(b["radio.bin"]).hexdigest())
md5 = open(image_path + ".md5").read().split()[0]
check("md5 file matches", md5 == hashlib.md5(new).hexdigest())

def members(blob):
    with tempfile.NamedTemporaryFile() as f:
        f.write(blob); f.flush()
        with tarfile.open(f.name, "r:gz") as t:
            return {m.name: (m, t.extractfile(m).read() if m.isreg() else None) for m in t}
s, n = members(a["svp.bin"]), members(b["svp.bin"])
changed = sorted(k for k in s if k in n and (s[k][1] != n[k][1] or s[k][0].mode != n[k][0].mode or s[k][0].uid != n[k][0].uid))
check("only carplayservice and ipodservice replaced", changed == ["./bin/carplayservice", "./bin/ipodservice"], changed)
check("no stock member removed", not set(s) - set(n))
extra = set(n) - set(s)
check("all additions are under ./wcp", all(k.startswith("./wcp/") for k in extra), sorted(extra)[:5])
for w in ("carplayservice", "ipodservice"):
    check("stock %s preserved byte for byte" % w, n["./wcp/stock/" + w][1] == s["./bin/" + w][1])
    check("%s wrapper is executable" % w, n["./bin/" + w][0].mode & 0o111 == 0o111 and n["./bin/" + w][1].startswith(b"#!/bin/sh"))
for name in ("cfg80211", "8821cu", "btusb", "rfcomm"):
    d = n["./wcp/modules/%s.ko" % name][1]
    check(name + " vermagic", b"vermagic=3.14.57 SMP preempt mod_unload modversions ARMv7 thumb2 p2v8 \0" in d)

def elf(d):
    if d[:5] != b"\x7fELF\x01": return None
    machine = struct.unpack_from("<H", d, 18)[0]; phoff = struct.unpack_from("<I", d, 28)[0]
    size, count = struct.unpack_from("<HH", d, 42)
    types = [struct.unpack_from("<I", d, phoff + i * size)[0] for i in range(count)]
    return machine, types
for name in ("wcpd", "hostapd", "rtk-btfw", "wcp-eject", "dropbearmulti"):
    e = elf(n["./wcp/bin/" + name][1])
    check(name + " is a static ARM program", bool(e) and e[0] == 40 and 3 not in e[1] and 2 not in e[1], e)
# The SSH client and the video player (docs/carplay-video.md).
db = n["./wcp/bin/dropbearmulti"][1]
check("dropbearmulti has the SSH client and key converter", b"dbclient" in db and b"dropbearconvert" in db)
vp = n["./wcp/bin/vp-player"][1]; e = elf(vp)
check("vp-player is a dynamic ARM program", bool(e) and e[0] == 40 and 3 in e[1], e)
vers = sorted({tuple(map(int, v.decode().split("."))) for v in re.findall(rb"GLIBC_([0-9.]+)\0", vp)})
check("vp-player needs no newer glibc than the radio", bool(vers) and vers[-1] <= (2, 15), vers)
# AirPlay screen mirroring (docs/mirroring.md).
wm = n["./wcp/bin/wcp-mirror"][1]; e = elf(wm)
check("wcp-mirror is a dynamic ARM program", bool(e) and e[0] == 40 and 3 in e[1], e)
vers = sorted({tuple(map(int, v.decode().split("."))) for v in re.findall(rb"GLIBC_([0-9.]+)\0", wm)})
check("wcp-mirror needs no newer glibc than the radio", bool(vers) and vers[-1] <= (2, 15), vers)
check("vp-player has the mirror mode", b"vp-player mirror <fd>" in vp)
check("CA bundle for vp-player", n.get("./wcp/ca.pem", (None, b""))[1].count(b"-----BEGIN CERTIFICATE-----") > 50)
check("libwcp-carplay.so has the proxy mode", b"video probe proxy" in n["./wcp/libwcp-carplay.so"][1])
# The radio program loads libwcp-radio.so in place of libGeneralCtrls-kanzi.so (docs/radio-stations.md): without that need the
# radio app would start without its UI library.
check("libwcp-radio.so loads libGeneralCtrls-kanzi.so", b"libGeneralCtrls-kanzi.so\0" in n["./wcp/libwcp-radio.so"][1])
# The Settings app loads libwcp-info.so the same way (src/libwcp-info/wcp_info.c).
check("libwcp-info.so loads libGeneralCtrls-kanzi.so", b"libGeneralCtrls-kanzi.so\0" in n["./wcp/libwcp-info.so"][1])
check("version file for System information", re.fullmatch(rb"[0-9A-Za-z.\-_() ]{1,40}\n", n["./wcp/version"][1]) is not None,
      n["./wcp/version"][1])
check("no test helper in the payload", not any(("fake" in k.lower()) for k in extra), sorted(k for k in extra if "fake" in k.lower()))
for libname in ("libwcp-carplay.so", "libwcp-appconnect.so", "libwcp-radio.so", "libwcp-info.so", "libwcp-cpnav.so"):
    lib = n["./wcp/" + libname][1]
    e = elf(lib)
    check(libname + " is a dynamic ARM library", bool(e) and e[0] == 40 and 2 in e[1])
    vers = sorted({tuple(map(int, v.split("."))) for v in re.findall(rb"GLIBC_([0-9.]+)\0", lib) for v in [v.decode()]})
    check(libname + " needs no newer glibc than the radio", bool(vers) and vers[-1] <= tuple(map(int, os.environ.get("RADIO_GLIBC", "2.15").split("."))), vers)
for f in ("wcp.conf", "wcp-init", "wcp-hotplug", "firmware/rtl8821c_fw.bin", "firmware/rtl8821c_config.bin",
          "res/wcp-list-N.png", "res/wcp-list-P.png", "res/wcp-del-N.png", "res/wcp-del-P.png",
          "res/wcp-kind-cp.png", "res/wcp-kind-aa.png"):
    check("present: " + f, "./wcp/" + f in n)
# wcp.conf: the bridge's Linux side (WCP_MCU_BRIDGE, wcp-car) is on exactly when the update carries the bridge's
# radio.bin (docs/radio-mcu.md); otherwise the file is the source's, byte for byte.
conf_src = "/p/private/payload/wcp/wcp.conf"
conf_src = open(conf_src if os.path.isfile(conf_src) else "/p/src/boot/wcp.conf", "rb").read()
conf = n["./wcp/wcp.conf"][1]
bridge = [l.split(b"=", 1)[1].split(b"#")[0].strip() for l in conf.split(b"\n") if l.startswith(b"WCP_MCU_BRIDGE=")]
if not radio_on:
    check("wcp.conf is the source's, unchanged (WCP_MCU_BRIDGE only with the bridge's radio.bin)", conf == conf_src)
elif re.search(rb"(?m)^WCP_MCU_BRIDGE=", conf_src):
    check("wcp.conf: WCP_MCU_BRIDGE=1, its comment and every other line kept",
          bridge[-1:] == [b"1"] and conf == re.sub(rb"(?m)^WCP_MCU_BRIDGE=[^\s#]*", b"WCP_MCU_BRIDGE=1", conf_src), bridge)
else:
    check("wcp.conf: WCP_MCU_BRIDGE=1 added with a comment, every other line kept",
          bridge == [b"1"] and conf.startswith(conf_src)
          and re.fullmatch(rb"\n?WCP_MCU_BRIDGE=1 +# [^\n]+\n", conf[len(conf_src):]) is not None, conf[len(conf_src):])
# A local build's own checks (private/, git-ignored; not part of this repository), with the same check() and n.
if os.path.isfile("/p/private/tests/test_private.py"):
    exec(open("/p/private/tests/test_private.py").read())
print("RESULT", "PASS" if not fails else "FAIL")
sys.exit(bool(fails))
