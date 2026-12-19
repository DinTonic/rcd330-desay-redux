# SPDX-License-Identifier: GPL-3.0-or-later
"""bridge_sim.py: an mcu_proxy.py plug-in that plays a radio MCU with the CAN bridge (src/mcu-bridge/bridge.c) on
the SoC link, so SoC-side software (behind the real canservice and devicemgr) can be tried in the QEMU emulator
(vw-rcd330-desay-b-version-qemu) without the patched radio.bin.

It answers the bridge's commands itself (they never reach the stock simulator):
  0x72F0 {id_hi, id_lo, dlc, data}  send: 0x67D only, 30 frames/s with a burst of 10, else 0x73F1 refusals
  0x72F1 {n, ids}                   BAP-path subscriptions (0x67C)
  0x72F2 {}                         -> 0x73F2 status, version 4, features 0x1F (the image with the AudioSD patch)
  0x72F3 {n, ids}                   car frames: 0x73F3 for each, every second (fuel 46 l, 844 rpm, ...)
  0x72F4 {on}                       RDS on/off; while on, a station (rds_gen.py) as 0x73F4 batches every 216 ms
and plays the cluster on 0x67C: GetAll after the navigation server's Reset, GetArray after each ChangedArray.
What the server sends is decoded into the proxy log (bap.describe).

  python3 -I mcu_proxy.py --upstream 127.0.0.1:7121 --log /tmp/bridge/proxy.log --plugin bridge_sim
Control socket: "bridge bap 0|1" (the MCU's BAP stack down or up: a restart clears the subscriptions),
"bridge stats", "bridge song <artist> | <title>" (a new radiotext with RT+), "bridge rt <text>" (radiotext
without RT+), "bridge rdsair 0|1" (the station's RDS stops or comes back: another band or source).
"""
import threading
import time

import bap
import rds_gen

NAV_LSG, NAV_GETALL, NAV_BAP_CONFIG, NAV_PQ_MANEUVER = 0x32, 1, 2, 0x16   # BAP Navigation_SD, PQ data format 3.0
CAR = {  # sample frames from a PQ car (fuel 46 l, 844 rpm, 14 C outside); the odometer is made up
    0x621: "2001142e02320000", 0x35B: "00300d7900180280", 0x60E: "05", 0x527: "1001004080808308",
    0x629: "fe1fd681341282fe", 0x62B: "fe1f00806400ffbf", 0x62D: "ae1112824d061380", 0x555: "0000000000000096",
}


class Plugin:
    def __init__(self, proxy):
        self.proxy = proxy
        self.lock = threading.Lock()
        self.cid = None
        self.active = True
        self.subs, self.car, self.rds = [], [], False
        self.sent = self.dropped = self.fwd = 0
        self.tokens, self.refill = 10.0, time.time()
        self.rx = bap.Reassembler()
        self.navsd_frames = 0
        self.station = rds_gen.Station()
        self.station.set_rt("Jungle - The Wave", "Jungle", "The Wave")
        self.air, self.rds_reads, self.on_air, self.rds_batches = rds_gen.Air(), [], True, 0
        threading.Thread(target=self.ticker, daemon=True).start()
        threading.Thread(target=self.rds_ticker, daemon=True).start()
        self.say("ready: bridge version 4, features 0x1f")

    def say(self, msg):
        self.proxy.log.write("%9.3f bridge %s\n" % (time.time() - self.proxy.t0, msg))

    def send(self, cmd, payload):
        from mcu_proxy import frame
        if self.cid is not None:
            self.proxy.to_soc(frame(cmd, bytes(payload)), only=self.cid)

    def status(self):
        return bytes([4, int(self.active), len(self.subs)]) + self.fwd.to_bytes(2, "little") + \
            self.sent.to_bytes(2, "little") + bytes([self.dropped & 0xFF, 0x1F, 0, 0, len(self.car), int(self.rds)])

    def cluster(self, payload):
        """The cluster sends a frame on 0x67C (forwarded when subscribed)."""
        if 0x67C in self.subs:
            self.fwd += 1
            self.send(0x73F0, bytes([0x06, 0x7C, len(payload)]) + payload)

    def from_soc(self, cid, cmd, payload, raw):
        if not 0x72F0 <= cmd <= 0x72F4:
            return False
        with self.lock:
            self.cid = cid
            if cmd == 0x72F2:
                self.send(0x73F2, self.status())
            elif cmd == 0x72F1 and self.active:
                n = payload[0] if payload else 0
                self.subs = [payload[1 + 2 * i] << 8 | payload[2 + 2 * i] for i in range(min(n, 8))]
                self.say("BAP-path subscriptions %s" % " ".join("%03x" % i for i in self.subs))
            elif cmd == 0x72F3 and self.active:
                n = payload[0] if payload else 0
                ids = [payload[1 + 2 * i] << 8 | payload[2 + 2 * i] for i in range(n)]
                self.car = [i for i in ids if i in CAR]
                for i in ids:
                    if i not in CAR:
                        self.send(0x73F1, bytes([5, i >> 8, i & 0xFF]))
                self.say("car frames %s" % " ".join("%03x" % i for i in self.car))
            elif cmd == 0x72F4:
                self.rds = bool(payload[:1] == b"\x01")
                self.say("RDS %s" % ("on" if self.rds else "off"))
            elif cmd == 0x72F0:
                self.tx(payload)
        return True

    def tx(self, payload):
        if len(payload) < 3 or payload[2] > 8 or len(payload) < 3 + payload[2]:
            self.send(0x73F1, bytes([3]) + payload[:2])
            return
        cid = payload[0] << 8 | payload[1]
        data = payload[3:3 + payload[2]]
        if not self.active:
            self.send(0x73F1, bytes([4]) + payload[:2])
            return
        if cid != 0x67D:
            self.send(0x73F1, bytes([1]) + payload[:2])
            return
        now = time.time()
        self.tokens = min(10.0, self.tokens + (now - self.refill) * 30)
        self.refill = now
        if self.tokens < 1:
            self.dropped += 1
            self.send(0x73F1, bytes([2]) + payload[:2])
            return
        self.tokens -= 1
        self.sent += 1
        self.navsd_frames += 1
        m = self.rx.feed(data)
        if m:
            op, lsg, fct, d = m
            self.say("0x67D %s" % bap.describe(op, lsg, fct, d))
            if op == bap.RESET and lsg == NAV_LSG and fct == NAV_BAP_CONFIG:
                for f in bap.encode(bap.GET, NAV_LSG, NAV_GETALL, b""):
                    self.cluster(f)
            elif op == bap.HEARTBEAT and lsg == NAV_LSG and fct == NAV_PQ_MANEUVER:   # ChangedArray -> GetArray
                for f in bap.encode(bap.GET, NAV_LSG, NAV_PQ_MANEUVER, b"\x00\x00\x03"):
                    self.cluster(f)

    def ticker(self):
        while True:
            time.sleep(1.0)
            with self.lock:
                if self.active:
                    for i in self.car:
                        d = bytes.fromhex(CAR[i])
                        self.send(0x73F3, bytes([i >> 8, i & 0xFF, 0, len(d)]) + d)

    def rds_ticker(self):
        """About 1187.5 bit/s: 8 reads of 32 bits every 216 ms, as bridge.c batches them."""
        while True:
            time.sleep(0.216)
            with self.lock:
                if not (self.rds and self.on_air):
                    continue
                while len(self.rds_reads) < 8:
                    self.rds_reads += self.air.reads(self.station.cycle())
                batch, self.rds_reads = self.rds_reads[:8], self.rds_reads[8:]
                self.rds_batches += 1
                self.send(0x73F4, rds_gen.batches(batch)[0])

    def from_mcu(self, cid, cmd, payload, raw):
        return False

    def control(self, words, f):
        if words[:1] != ["bridge"]:
            return False
        with self.lock:
            if words[1:2] == ["bap"] and len(words) > 2:
                self.active = words[2] == "1"
                if self.active:
                    self.subs, self.car = [], []          # a BAP start clears them (bridge.c)
                self.say("BAP stack %s" % ("up (subscriptions cleared)" if self.active else "down"))
            elif words[1:2] == ["stats"]:
                f.write("subs %s car %d rds %d sent %d dropped %d fwd %d navsd frames %d rds batches %d\n" % (
                    self.subs, len(self.car), self.rds, self.sent, self.dropped, self.fwd, self.navsd_frames,
                    self.rds_batches))
            elif words[1:2] == ["song"]:
                artist, _, title = " ".join(words[2:]).partition("|")
                artist, title = artist.strip(), title.strip()
                self.station.set_rt("%s - %s" % (artist, title), artist, title)
                self.say("RDS: radiotext %r with RT+" % self.station.rt)
            elif words[1:2] == ["rt"]:
                self.station.set_rt(" ".join(words[2:]))
                self.say("RDS: radiotext %r" % self.station.rt)
            elif words[1:2] == ["rdsair"] and len(words) > 2:
                self.on_air = words[2] == "1"
                self.say("RDS %s the air" % ("back on" if self.on_air else "off"))
        return True
