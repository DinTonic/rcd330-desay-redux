#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline test of update_sink.py: a fake SoC that behaves like updateservice's SendFile (SVPRmtUpdate, 0317)
drives the sink with stock and broken images. No emulator needed.

usage: python3 -I tests/radio-bin/test_update_sink.py [PQ0317_radio.bin] [MQB0394_radio.bin]
The images: the arguments, else $RADIO_BIN (or firmware/extracted/radio.bin) and $RADIO_BIN_MQB (optional).
"""
import io
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "radio-bin"))
import update_sink  # noqa: E402
from mcu_proxy import frame, parse  # noqa: E402

PQ = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("RADIO_BIN") or os.path.join(ROOT, "firmware", "extracted", "radio.bin")
MQB = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("RADIO_BIN_MQB", "")
passed = failed = 0


class FakeProxy:
    """What the plug-in uses of mcu_proxy: a log, a clock and to_soc()."""
    def __init__(self):
        self.log = io.StringIO()
        self.t0 = 0
        self.outbox = []

    def to_soc(self, data, only=None):
        self.outbox.append(data)


def soc_update(sink, proxy, image):
    """updateservice: 0x5413 {00,10}; 0x5411 {00,size}; per 0x5110: seek/read, 128-byte 0x5412 chunks, 0x5411
    {01} on EOF (and return without waiting) or {02}; done on 0x5111 {01} or 0x5112. Returns 'ok'/'fail'/'hang'."""
    f = io.BytesIO(image)
    sink.from_soc(1, 0x5413, b"\x00\x10", b"")
    sink.from_soc(1, 0x5411, b"\x00" + struct.pack("<I", len(image)), b"")
    for _ in range(64):
        if not proxy.outbox:
            return "hang"
        cmd, payload = parse(proxy.outbox.pop(0))
        if cmd == 0x5111 and payload[:1] == b"\x01":
            return "ok"
        if cmd == 0x5112:
            return "fail"
        if cmd != 0x5110:
            continue
        off, size = struct.unpack_from("<II", payload)
        f.seek(off)
        data = f.read(size)
        eof = f.tell() >= len(image) and len(data) < size
        for i in range(0, len(data), 128):
            sink.from_soc(1, 0x5412, data[i:i + 128], b"")
        sink.from_soc(1, 0x5411, b"\x01" if eof else b"\x02", b"")
        # after {01} the real SoC returns at once and only looks at the flags; the sink still answers
    return "hang"


def run(name, image, platform="pq", expect="ok", fail=None, check=None):
    global passed, failed
    os.environ["SINK_PLATFORM"] = platform
    os.environ["SINK_BOOTLOADER"] = PQ if platform == "pq" else MQB
    os.environ["SINK_OUT"] = tempfile.mkdtemp(prefix="sink-test.")
    os.environ["SINK_VENV_PY"] = "/nonexistent"        # boot_emu is covered by its own runs
    proxy = FakeProxy()
    sink = update_sink.Plugin(proxy)
    sink.fail_next = fail
    got = soc_update(sink, proxy, image)
    log = proxy.log.getvalue()
    ok = got == expect and (check is None or check in log)
    passed += ok
    failed += not ok
    print("%s  %s: %s" % ("ok  " if ok else "FAIL", name, got))
    if not ok:
        print("      " + "\n      ".join(log.splitlines()[-8:]))
    return sink


if not os.path.exists(PQ):
    sys.exit("no stock SW0317 radio.bin at %r: pass its path, set RADIO_BIN, or run scripts/unpack_firmware.sh" % PQ)
pq = open(PQ, "rb").read()

s = run("stock 0317", pq, check="radio_bin: PASS")
captured = bytes(s.image[:len(pq)])
ok = captured == pq
passed += ok
failed += not ok
print("%s  stock 0317: the captured image is byte-identical to radio.bin" % ("ok  " if ok else "FAIL"))

bad = bytearray(pq); bad[0x30000] ^= 1
run("one app byte flipped", bytes(bad), expect="fail", check="block 0x20000 CRC mismatch")
bad = bytearray(pq); bad[0x6024] ^= 2
run("version byte changed", bytes(bad), expect="fail", check="block 0x06000 CRC mismatch")
run("injected header failure", pq, expect="fail", fail="header")
run("injected region failure", pq, expect="fail", fail="region")
if MQB and os.path.exists(MQB):
    mqb = open(MQB, "rb").read()
    run("MQB image to a PQ unit", mqb, expect="fail", check="the real bootloader refuses it too")
    run("stock MQB 0394 to an MQB unit", mqb, platform="mqb", check="radio_bin: PASS")
# a patched app with recomputed CRCs is accepted by the bootloader: nothing stops a bad app here
fixed = bytearray(pq); fixed[0x30000] ^= 1
fixed = __import__("radio_bin").fix_crc(bytes(fixed), "pq")
run("patched app, CRCs recomputed (accepted: the CRCs only prove transport)", fixed, check="not a known stock image")

print("%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
