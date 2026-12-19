#!/usr/bin/env python3
"""Assemble the /svp payload and a stock-format update image. It writes only under OUT."""
import hashlib, os, shutil, struct, subprocess, sys, tarfile

fw, svp, stage, out = sys.argv[1:5]
ROOT = "/p"
payload = out + "/payload"
shutil.rmtree(payload, ignore_errors=True)
os.makedirs(payload + "/bin")
wcp = payload + "/wcp"
for sub in ("bin", "modules", "firmware", "stock"):
    os.makedirs(wcp + "/" + sub)

def put(src, dst, mode=0o755):
    shutil.copyfile(src, dst)
    os.chmod(dst, mode)

put(ROOT + "/src/boot/carplayservice", payload + "/bin/carplayservice")
# ipodservice gets a wrapper too: wired CarPlay's route guidance and now playing (libwcp-cpnav.so, docs/how-it-works.md).
put(ROOT + "/src/boot/ipodservice", payload + "/bin/ipodservice")
put(ROOT + "/src/boot/wcp-init", wcp + "/wcp-init")
put(ROOT + "/src/boot/wcp.conf", wcp + "/wcp.conf", 0o644)
put(ROOT + "/src/boot/wcp-hotplug", wcp + "/wcp-hotplug")
# Root certificates for vp-player to check web servers (docs/carplay-video.md): the tools image's Mozilla bundle
# (Alpine ca-certificates). The radio has none.
put("/etc/ssl/certs/ca-certificates.crt", wcp + "/ca.pem", 0o644)
put(stage + "/libwcp-carplay.so", wcp + "/libwcp-carplay.so")
put(stage + "/libwcp-appconnect.so", wcp + "/libwcp-appconnect.so")
put(stage + "/libwcp-radio.so", wcp + "/libwcp-radio.so")
put(stage + "/libwcp-info.so", wcp + "/libwcp-info.so")
put(stage + "/libwcp-cpnav.so", wcp + "/libwcp-cpnav.so")
# The version Settings > System information shows (scripts/common.sh, src/libwcp-info/wcp_info.c).
version = os.environ.get("WCP_VERSION", "dev")
if not version or len(version) > 40 or any(not (c.isascii() and (c.isalnum() or c in ".-_() ")) for c in version):
    sys.exit("WCP_VERSION %r: letters, digits and . - _ ( ) only, at most 40" % version)
with open(wcp + "/version", "w") as f:
    f.write(version + "\n")
os.chmod(wcp + "/version", 0o644)
for sub, mode in (("bin", 0o755), ("modules", 0o644), ("firmware", 0o644)):
    for name in sorted(os.listdir(stage + "/" + sub)):
        put(stage + "/" + sub + "/" + name, wcp + "/" + sub + "/" + name, mode)
# App-Connect's Phones button icon: the radio's station-list icon, copied from this firmware's radio app
# (tools/radio_icons.py; docs/how-it-works.md). app-pkg.bin is found as in scripts/extract_firmware.py.
os.makedirs(wcp + "/res")
fwdata = open(fw, "rb").read()
for h in (0x200, 0x400, 0x600, 0x800):
    if fwdata[h + 8:h + 40].split(b"\0")[0] == b"app-pkg.bin":
        off, size = struct.unpack_from("<I", fwdata, h + 4)[0], struct.unpack_from("<I", fwdata, h + 0x28)[0]
        with open(stage + "/app-pkg.bin", "wb") as f:
            f.write(fwdata[off:off + size])
del fwdata
subprocess.run(["python3", "-I", ROOT + "/tools/radio_icons.py", stage + "/app-pkg.bin", wcp + "/res"], check=True,
               stdout=subprocess.DEVNULL)
os.remove(stage + "/app-pkg.bin")
subprocess.run(["python3", "-I", ROOT + "/tools/popup_art.py", wcp + "/res"], check=True)  # the pop-up's rows
subprocess.run(["python3", "-I", ROOT + "/tools/phones_art.py", wcp + "/res"], check=True)  # the Phones screen (desay-aa)
for name in os.listdir(wcp + "/res"):
    os.chmod(wcp + "/res/" + name, 0o644)
for name in ("carplayservice", "ipodservice"):  # the stock services the wrappers run
    with tarfile.open(svp, "r:gz") as t, open(wcp + "/stock/" + name, "wb") as f:
        shutil.copyfileobj(t.extractfile("./bin/" + name), f)
    os.chmod(wcp + "/stock/" + name, 0o755)

# A local build's own additions: private/payload/wcp (git-ignored; not part of this repository) is copied over /wcp,
# keeping each file's mode.
extra = ROOT + "/private/payload/wcp"
if os.path.isdir(extra):
    for d, _, names in os.walk(extra):
        os.makedirs(wcp + d[len(extra):], exist_ok=True)
        for n in sorted(names):
            put(os.path.join(d, n), wcp + d[len(extra):] + "/" + n, os.stat(os.path.join(d, n)).st_mode & 0o777)
    print("package: private payload added")

# The radio MCU firmware with the CAN bridge (docs/radio-mcu.md): only with WCP_RADIO_BIN=1, and only the image that
# scripts/build_radio_bin.sh wrote after its gates (the LOCK md5). Otherwise the update keeps the stock radio.bin and
# wcp.conf stays as it is. With it, wcp.conf (after any private copy) turns on the bridge's Linux side
# (WCP_MCU_BRIDGE, wcp-car).
radio, radio_md5, parts = out + "/mcu/radio.bin", None, ["svp.bin=" + stage + "/svp.new.bin"]
if os.environ.get("WCP_RADIO_BIN", "0") == "1":
    sys.path.insert(0, ROOT + "/tools/radio-bin")
    import ext_build, re
    radio_md5 = ext_build.LOCK[(ext_build.PQ0317, "bridge", ext_build.DEFAULT_AUDIO_SOURCE, True)]
    if not os.path.isfile(radio) or hashlib.md5(open(radio, "rb").read()).hexdigest() != radio_md5:
        sys.exit("WCP_RADIO_BIN=1, but out/mcu/radio.bin is missing or not the gated image (md5 %s): "
                 "see scripts/build_radio_bin.sh" % radio_md5)
    parts.append("radio.bin=" + radio)
    conf = open(wcp + "/wcp.conf").read()
    conf, n = re.subn(r"(?m)^WCP_MCU_BRIDGE=[^\s#]*", "WCP_MCU_BRIDGE=1", conf)    # the value only: its comment stays
    if not n:
        conf += ("" if conf.endswith("\n") else "\n") + \
            "WCP_MCU_BRIDGE=1          # the radio MCU's CAN bridge is in this update's radio.bin (WCP_RADIO_BIN=1)\n"
    open(wcp + "/wcp.conf", "w").write(conf)
    print("package: radio.bin with the CAN bridge, md5 %s; wcp.conf: WCP_MCU_BRIDGE=1" % radio_md5)
elif os.path.exists(radio):
    print("package: out/mcu/radio.bin is left out (WCP_RADIO_BIN is not 1): the update keeps the stock radio.bin")

args = ["python3", "-I", ROOT + "/tools/svp_inject.py", svp, stage + "/svp.new.bin",
        "--replace", "./bin/carplayservice=" + payload + "/bin/carplayservice",
        "--replace", "./bin/ipodservice=" + payload + "/bin/ipodservice"]
files = []
for d, _, names in os.walk(wcp):
    for n in sorted(names):
        p = os.path.join(d, n)
        files.append("./" + os.path.relpath(p, payload))
        args += ["--add", files[-1] + "=" + p]
subprocess.run(args, check=True, stdout=subprocess.DEVNULL)
image = out + "/" + os.path.basename(fw)
subprocess.run(["python3", "-I", ROOT + "/tools/desay_repack.py", fw, image] + parts, check=True, stdout=subprocess.DEVNULL)

def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()

for helper in ("fake-mfi.so", "libwcp-fake-tuner.so"):  # emulator test helpers, beside the image, never in it
    if os.path.exists(stage + "/test/" + helper):
        os.makedirs(out + "/test", exist_ok=True)
        shutil.copyfile(stage + "/test/" + helper, out + "/test/" + helper)

added = sum(os.path.getsize(os.path.join(payload, f[2:])) for f in files)
mbr = open(os.path.dirname(svp) + "/mbr.bin", "rb").read()
svp_partition = struct.unpack_from("<I", mbr, 446 + 16 + 12)[0] * 512
with tarfile.open(stage + "/svp.new.bin", "r:gz") as t:
    svp_used = sum(m.size for m in t if m.isreg())
if svp_used > svp_partition * 0.8:
    sys.exit("/svp payload is too large for its partition")

lines = ["# Build manifest", "",
    "**HARDWARE-UNVERIFIED CANDIDATE. It has never run on a radio. Do not treat it as working or safe to flash.**", "",
    "Installing it through the stock updater would also rewrite the boot components it contains and format",
    "`/svp` and `/storage`. There is no proven recovery path without serial access.", "",
    "- Base image SHA-256: `%s`" % sha(fw), "- Candidate SHA-256: `%s`" % sha(image),
    "- Component changed: `svp.bin` only" if not radio_md5 else "- Components changed: `svp.bin`, and `radio.bin`: the "
    "radio MCU firmware with the CAN bridge (docs/radio-mcu.md), md5 `%s`; `wcp.conf` has `WCP_MCU_BRIDGE=1`" % radio_md5, "- Uncompressed `/svp` growth: %d bytes" % (added + sum(os.path.getsize(payload + "/bin/" + w) - os.path.getsize(wcp + "/stock/" + w) for w in ("carplayservice", "ipodservice"))),
    "- `/svp` file data: %d bytes; partition 2 in the stock `mbr.bin`: %d bytes" % (svp_used, svp_partition), "",
    "## Changed members", "", "| Member | SHA-256 |", "|---|---|",
    "| `./bin/carplayservice` (replaced) | `%s` |" % sha(payload + "/bin/carplayservice"),
    "| `./bin/ipodservice` (replaced) | `%s` |" % sha(payload + "/bin/ipodservice")]
lines += ["| `%s` (added) | `%s` |" % (f, sha(os.path.join(payload, f[2:]))) for f in sorted(files)]
lines += ["", "## Not tested", "",
    "Kernel module loading, the USB dongle, Bluetooth and Wi-Fi radio operation, MFi authentication over",
    "Bluetooth, iPhone acceptance, video and audio over Wi-Fi, the update process and recovery.", ""]
open(out + "/MANIFEST.md", "w").write("\n".join(lines))
print("packaged", image, "with", len(files), "added files")
