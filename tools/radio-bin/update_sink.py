#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""update_sink.py: an mcu_proxy plug-in that plays the radio MCU's bootloader during a radio.bin update.

The SoC's updateservice (SVPRmtUpdate) does not push the image: the MCU's bootloader pulls it, region by
region, and checks every region's CRC16 before writing (docs/radio-mcu.md).
This plug-in answers that protocol instead of an MCU, so a whole update can be rehearsed on the emulator with
the real updateservice, and keeps exactly the bytes the MCU would have written. At the end it rebuilds the
flash image (the chip's own bootloader + what arrived) and runs radio_bin.py on it, plus boot_emu.py (the real
bootloader) when unicorn is there.

Wire (frames [cmd_hi&7, cmd_hi, cmd_lo, n+1, 0, data]; u32 little-endian; offsets are file offsets):
  S>M 0x5413 {00 10}          start (in the bootloader: stores a mode byte; boot A is skipped here)
  S>M 0x5411 {00, size u32}   total size; M>S 0x5110 {0x6000, 0xD4} asks for the info header
  S>M 0x5412 {<=128 bytes}... data;  S>M 0x5411 {02} more / {01} end of file: end of the block
  header: project at +0x10 must be this platform's, else 2 re-requests then M>S 0x5112 {00}
  then M>S 0x5110 per region: (0x6000,0x2000) (0x8000,0x18000) (0x20000,0x20000)... while bytes remain;
  each is padded with 0xFF and CRC-checked against the info block (the info region by the template rule);
  a mismatch is re-requested twice, then 0x5112 {00}
  all regions good: marker written, M>S 0x5111 {01}
  S>M 0x5413 {00 01}          after the transfer (no effect)

Options (environment, read when the proxy starts):
  SINK_PLATFORM=pq|mqb        default pq
  SINK_BOOTLOADER=FILE        a stock radio.bin of that platform: the chip's bootloader (0x0-0x6000), whose
                              template the info CRC needs. Default: firmware/extracted/radio.bin
                              (scripts/unpack_firmware.sh).
  SINK_OUT=DIR                where captured images go (default /tmp)
  SINK_VENV_PY=PATH           python with unicorn and capstone for boot_emu.py (default: this python)
Control socket (mcu_proxy --ctl): "sink status", "sink fail header|region|none" (answer the next block with a
failure, to test the SoC's handling).
"""
import os
import struct
import subprocess
import sys
import time

import radio_bin

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
REGIONS = [(0x6000, 0x2000), (0x8000, 0x18000)] + [(o, 0x20000) for o in range(0x20000, 0x100000, 0x20000)]


class Plugin:
    def __init__(self, proxy):
        self.proxy = proxy
        self.platform = os.environ.get("SINK_PLATFORM", "pq")
        boot = os.environ.get("SINK_BOOTLOADER", os.path.join(ROOT, "firmware", "extracted", "radio.bin"))
        self.bootloader = open(boot, "rb").read()[:0x6000]
        self.template = radio_bin.template(self.bootloader + b"\xFF" * 0x2000)
        if self.template is None:
            raise SystemExit("update_sink: no info template in %s" % boot)
        self.out = os.environ.get("SINK_OUT", "/tmp")
        self.venv = os.environ.get("SINK_VENV_PY", sys.executable)
        self.fail_next = None
        self.reset()
        self.say("ready: platform %s, bootloader %s, out %s" % (self.platform, boot, self.out))

    def reset(self):
        self.state = "idle"          # idle -> header -> region -> done
        self.total = 0
        self.buf = b""
        self.req = None              # (offset, size) being sent
        self.region = 0
        self.tries = 0
        self.image = bytearray()
        self.cid = None
        self.t_start = None

    def say(self, msg):
        self.proxy.log.write("%9.3f sink  %s\n" % (time.time() - self.proxy.t0, msg))

    def send(self, cmd, payload):
        from mcu_proxy import frame
        self.proxy.to_soc(frame(cmd, payload), only=self.cid)

    def request(self, off, size):
        self.req, self.buf = (off, size), b""
        self.send(0x5110, struct.pack("<II", off, size))

    def fail(self, why):
        self.say("FAIL: %s -> 0x5112 {00}" % why)
        self.send(0x5112, b"\x00")
        self.state = "failed"

    # --- mcu_proxy plug-in interface: return True when the frame is answered here (not forwarded)
    def from_soc(self, cid, cmd, payload, raw):
        if cmd == 0x5413:
            self.say("0x5413 %s (%s)" % (payload.hex(" "), "start" if payload[-1:] == b"\x10" else "after transfer"))
            return True
        if cmd == 0x5411 and payload[:1] == b"\x00" and len(payload) >= 5:
            self.reset()
            self.cid = cid
            self.total = struct.unpack_from("<I", payload, 1)[0]
            self.t_start = time.time()
            self.say("transfer of %d bytes (0x%x) starts" % (self.total, self.total))
            self.state = "header"
            self.request(0x6000, 0xD4)
            return True
        if cmd == 0x5412 and self.state in ("header", "region"):
            self.buf += payload
            if len(self.buf) > 0x20000 + 0x100:
                self.fail("more data than the block size (the bootloader aborts on overflow)")
            return True
        if cmd == 0x5411 and payload[:1] in (b"\x01", b"\x02") and self.state in ("header", "region"):
            self.end_of_block(eof=payload[:1] == b"\x01")
            return True
        return False

    def from_mcu(self, cid, cmd, payload, raw):
        return False

    def control(self, words, f):
        if words[:1] != ["sink"]:
            return False
        if words[1:2] == ["status"]:
            f.write("state %s, total %d, request %s, captured %d bytes\n" % (
                self.state, self.total, self.req, len(self.image)))
        elif words[1:2] == ["fail"] and len(words) > 2:
            self.fail_next = None if words[2] == "none" else words[2]
            f.write("next %s block answered with 0x5112\n" % self.fail_next)
        return True

    # --- the bootloader's checks
    def end_of_block(self, eof):
        off, size = self.req
        got = self.buf
        if self.state == "header":
            if self.fail_next == "header":
                self.fail_next = None
                return self.fail("injected failure on the header")
            project = got[0x10:0x20].split(b"\0", 1)[0].decode("latin-1")
            want = radio_bin.PROJECT[self.platform]
            self.say("header: %d bytes, project %r, version %r" % (
                len(got), project, got[0x20:0x30].split(b"\0", 1)[0].decode("latin-1")))
            if project != want:
                self.tries += 1
                if self.tries <= 2:
                    self.say("project is not %s: asking again (%d)" % (want, self.tries))
                    return self.request(0x6000, 0xD4)
                return self.fail("project %r is not %s (the real bootloader refuses it too)" % (project, want))
            self.say("erase 0x406000-0x4FFFFF (marker first), then pull the regions")
            self.state, self.region, self.tries = "region", 0, 0
            self.image = bytearray(self.bootloader) + bytearray(b"\xFF" * (0x100000 - 0x6000))
            return self.request(*REGIONS[0])
        # a region
        if self.fail_next == "region":
            self.fail_next = None
            return self.fail("injected failure on block 0x%05x" % off)
        padded = got[:size] + b"\xFF" * (size - min(len(got), size))
        info = bytes(self.image[0x6000:0x8000]) if self.region else padded
        hw = struct.unpack_from("<26H", info, 0x30)
        if self.region == 0:
            img = bytes(self.bootloader) + padded
            have, want = radio_bin.info_crc(img, self.template), hw[9]
        else:
            have, want = radio_bin.crc16(padded), hw[9 + self.region]
        if have != want:
            self.tries += 1
            self.say("block 0x%05x+0x%x: CRC %04x, info block says %04x (try %d)" % (off, size, have, want, self.tries))
            if self.tries <= 2:
                return self.request(off, size)
            return self.fail("block 0x%05x CRC mismatch after 3 tries" % off)
        self.image[off:off + len(padded)] = padded
        if self.region == 0:
            self.image[0x6000:0x6010] = b"\xFF" * 16      # the marker stays blank until the end
        self.say("block 0x%05x: %d bytes, CRC %04x ok%s" % (off, len(got), have, ", end of file" if eof else ""))
        self.tries = 0
        if off + len(got) < self.total and self.region + 1 < len(REGIONS):
            self.region += 1
            return self.request(*REGIONS[self.region])
        self.image[0x6000:0x6010] = b"RUN_APPLICATION\0"
        self.send(0x5111, b"\x01")
        self.state = "done"
        self.say("update accepted in %.1f s: 0x5111 {01}" % (time.time() - self.t_start))
        self.verify()

    def verify(self):
        img = bytes(self.image[:self.total])
        path = os.path.join(self.out, "mcu-captured-%s.bin" % time.strftime("%Y%m%d-%H%M%S"))
        open(path, "wb").write(img)
        self.say("captured image: %s (%d bytes)" % (path, len(img)))
        r = radio_bin.check(img, self.platform)
        for line in r.lines:
            if not line.startswith("ok    region") and not line.startswith("ok    app exc"):
                self.say("  " + line)
        self.say("radio_bin: %s" % ("FAIL" if r.failed else "PASS"))
        if os.path.exists(self.venv):
            p = subprocess.run([self.venv, "-I", os.path.join(os.path.dirname(__file__), "boot_emu.py"), path],
                               capture_output=True, text=True, timeout=900)
            self.say("real bootloader: %s" % (p.stdout.strip().splitlines() or ["(no output)"])[-1])
