#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the CAN bridge extension (src/mcu-bridge), in mcu_emu.py with the real SW0317 bootloader and app.

usage: python3 -I tests/radio-bin/test_bridge.py [PQ0317_radio.bin]     (about 7 minutes; needs unicorn)
The image: the argument, $RADIO_BIN, or firmware/extracted/radio.bin. The image under test is the default build
(the prebuilt objects); the RDS checks build a test variant from source, so they need clang.
The car side is scripted: KL15 on (0x575), the BAP stack's start trigger (0x655), a cluster on 0x67C.
The SoC side is scripted too: it acknowledges power-on and runs a small NavSD (LSG 0x32) server through the
bridge, the way software on the SoC would.
"""
import hashlib
import os
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "radio-bin"))
import audiosd as A  # noqa: E402
import bap  # noqa: E402
import ext_build  # noqa: E402
import mcu_emu as M  # noqa: E402
import mcu_periph as P  # noqa: E402
from unicorn import UC_HOOK_CODE  # noqa: E402
from unicorn.arm_const import UC_ARM_REG_R0  # noqa: E402
import patch_lint  # noqa: E402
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


class NavSd:
    """A NavSD (LSG 0x32) server on the SoC side, behind the bridge. Answers the standard functions."""
    CONFIG = bytes([3, 0, 0x32, 0, 4, 1])
    FLIST = bytes([0x78, 0x03, 0xC0, 0, 0, 0, 0, 0])

    def __init__(self):
        self.rx = bap.Reassembler()
        self.requests = []

    def frame(self, mcu, data):
        msg = self.rx.feed(data)
        if not msg or msg[1] != 0x32:
            return
        op, lsg, fct, body = msg
        self.requests.append((mcu.ms, op, fct, body))
        reply = None
        if op == bap.GET and fct == 2:
            reply = bap.encode(bap.STATUS, 0x32, 2, self.CONFIG)
        elif op == bap.GET and fct == 3:
            reply = bap.encode(bap.STATUS, 0x32, 3, self.FLIST)
        elif op == bap.GET and fct == 1:
            reply = bap.encode(bap.STATUS, 0x32, 1, self.CONFIG + self.FLIST + bytes([0x0A, 0x00]))
        for f in reply or ():
            mcu.link.send(mcu, 0x72F0, bytes([0x06, 0x7D, len(f)]) + f)


def car_awake(image, script=(), ms=3000, cluster=(), navsd=None, extra=()):
    """Boot with KL15 on and the BAP stack started; the SoC acks power-on, runs `script` (link-relative) and
    feeds forwarded 0x67C frames to navsd. cluster: (ms, payload) frames on 0x67C; extra: (ms, id, payload)."""
    b = M.Board(image)
    m = M.Mcu(b, ms=ms, script=M.NORMAL_SOC + [(100, 0x7240, b"")] + list(script))
    m.car.every(100, 0, 0x575, bytes([0x03, 0, 0, 0]), start=600)
    m.car.every(100, 0, 0x655, bytes([0, 0, 0x10, 0, 0, 0, 0, 0]), start=900)
    for t, p in cluster:
        m.car.frames.append((t, 0, 0x67C, p))
    for t, cid, p in extra:
        m.car.frames.append((t, 0, cid, p))
    m.car.frames.sort(key=lambda x: x[0])

    def soc(mcu, cmd, data):
        if cmd == 0x5101 and data[:1] == b"\x02":
            mcu.link.send(mcu, 0x5401, bytes([1, data[1] if len(data) > 1 else 0]))
        if cmd == 0x73F0 and navsd and data[:2] == b"\x06\x7c":
            navsd.frame(mcu, data[3:3 + data[2]])
    m.link.on_frame = soc
    m.run()
    return m


def cluster_msgs(frames, *, at=0, gap=40):
    out = []
    for op, lsg, fct, body in frames:
        for p in bap.encode(op, lsg, fct, body):
            out.append((at, p))
            at += 10
        at += gap
    return out


def sent(m, cid):
    return [d for t, c, i, d in m.can.sent if i == cid]


def from_mcu(m, cmd):
    return [d for t, c, d in m.link.received if c == cmd]


if not os.path.exists(PQ):
    sys.exit("no stock SW0317 radio.bin at %r: pass its path, set RADIO_BIN, or run scripts/unpack_firmware.sh" % PQ)
stock = open(PQ, "rb").read()
img, log, syms = ext_build.build(stock)     # the default build: the prebuilt objects, M1-M4, the guard
expect("the default build gives the tested image (LOCK %s)" % ext_build.LOCK[ext_build.lock_key(stock, "bridge", 0x10, True)],
       hashlib.md5(img).hexdigest() == ext_build.LOCK[ext_build.lock_key(stock, "bridge", 0x10, True)], hashlib.md5(img).hexdigest())

# ---- static gates ---------------------------------------------------------------------------------------
r = radio_bin.check(img, "pq", stock)
expect("radio_bin check --against stock passes", not r.failed, [l for l in r.lines if l.startswith("FAIL")])
ok, msg = safe_boot.verify(img, stock)
expect("the safe-boot guard is on top and intact", ok, msg)
L = patch_lint.lint(img, stock, "pq")
expect("patch_lint (static) passes", not L.failed, [l for l in L.lines if l.startswith("FAIL")])
expect("patch_lint flags the extension's CAN controller access for review", any("CAN controller" in l for l in L.lines if l.startswith("WARN")),
       [l for l in L.lines if l.startswith("WARN")])
try:
    ext_build.build(img)
    expect("building onto a non-stock image is refused", False)
except SystemExit:
    expect("building onto a non-stock image is refused", True)

# ---- the escape hatch ----------------------------------------------------------------------------------
ok, lines = M.check_hatch(img)
expect("mcu_emu check: the escape hatch still works with the extension", ok, [l for l in lines if l.startswith("FAIL")])

# ---- idle: the stock behaviour is unchanged --------------------------------------------------------------
CAR = {0x621: "2001142e02320000", 0x35B: "00300d7900180280", 0x60E: "0502", 0x527: "1001004080807e08",
       0x629: "fe1fd681341280fe", 0x62B: "fe1f00806400ffbf", 0x62D: "ae1112824d061380", 0x555: "e8007e0000000046"}
car_frames = [(1500 + 100 * r + 7 * k, cid, bytes.fromhex(p)) for r in range(14) for k, (cid, p) in enumerate(CAR.items())]
audio = cluster_msgs([(bap.GET, 0x31, 2, b""), (bap.GET, 0x31, 3, b""), (bap.GET, 0x31, 1, b"")], at=1800)
ms_ = car_awake(stock, cluster=audio, extra=car_frames)
mb_ = car_awake(img, cluster=audio, extra=car_frames)
expect("idle bridge: every CAN frame the radio sends is the same as stock's (%d frames)" % len(ms_.can.sent),
       [(i, d) for t, c, i, d in ms_.can.sent] == [(i, d) for t, c, i, d in mb_.can.sent] and len(sent(ms_, 0x66C)) > 5)
expect("idle bridge: the same frames to the SoC as stock", [(c, d) for t, c, d in ms_.link.received] == [(c, d) for t, c, d in mb_.link.received])
expect("idle bridge: nothing forwarded, nothing on 0x67D", not from_mcu(mb_, 0x73F0) and not sent(mb_, 0x67D)
       and not from_mcu(mb_, 0x73F3))
def buffers(m):
    out = {}
    for i in range(34):
        cid = struct.unpack_from("<I", stock, 0x4F3C8 + 4 * i)[0] >> 18
        h = struct.unpack_from("<H", stock, 0x4F450 + 2 * i)[0]
        ptr = struct.unpack_from("<I", stock, 0x4F4B8 + 4 * h)[0]
        if 0x20400000 <= ptr < 0x20500000:
            out[cid] = bytes(m.uc.mem_read(ptr, 8))
    return out
bs, bb = buffers(ms_), buffers(mb_)
expect("with the 8 car-frame precopies hooked, the stock per-handle buffers end up the same as stock's (fuel %s)"
       % bb.get(0x621, b"").hex(), bs == bb and bb.get(0x621, b"").startswith(bytes.fromhex(CAR[0x621])),
       {hex(k): (bs[k].hex(), bb[k].hex()) for k in bs if bs[k] != bb.get(k)})

# ---- commands --------------------------------------------------------------------------------------------
early = car_awake(img, script=[(50, 0x72F0, bytes([0x06, 0x7D, 1, 0x55])), (60, 0x72F2, b"")], ms=1200)
expect("before the BAP stack starts: 0x72F0 refused with 4, status says inactive",
       from_mcu(early, 0x73F1)[:1] == [bytes([4, 0x06, 0x7D])] and from_mcu(early, 0x73F2)[:1] and from_mcu(early, 0x73F2)[0][1] == 0
       and not sent(early, 0x67D), (from_mcu(early, 0x73F1), from_mcu(early, 0x73F2)))

sub = [(1300, 0x72F1, bytes([1, 0x06, 0x7C])), (1350, 0x72F2, b"")]
frames = [(2000, bytes([0x1C, 0x82])), (2100, bytes([0x0C, 0x8F, 1, 2, 3])), (2200, bytes([0x1C, 0x42]))]
m = car_awake(img, script=sub, cluster=frames, ms=2600)
st = from_mcu(m, 0x73F2)
expect("status after subscribing: version 4, active, 1 subscription; 13 bytes, features TX + RX + car frames + RDS + "
       "the AudioSD patch (0x1F)", st and st[-1][:3] == bytes([4, 1, 1]) and len(st[-1]) == 13 and st[-1][8] == 0x1F, st)
fw = from_mcu(m, 0x73F0)
expect("subscribed 0x67C frames are forwarded with their real DLC (2, 5, 2 bytes)",
       fw == [bytes([6, 0x7C, 2, 0x1C, 0x82]), bytes([6, 0x7C, 5, 0x0C, 0x8F, 1, 2, 3]), bytes([6, 0x7C, 2, 0x1C, 0x42])], fw)
expect("the stock stack still gets every frame: AudioSD answers the Get BAP_Config it was sent",
       any(d[:2] == bytes([0x4C, 0x42]) for d in sent(m, 0x66C)), [d.hex() for d in sent(m, 0x66C)])

tx = [(1300, 0x72F0, bytes([0x06, 0x7D, 3, 0xA1, 0xA2, 0xA3])), (1400, 0x72F0, bytes([0x01, 0x00, 2, 0xAA, 0xBB])),
      (1500, 0x72F0, bytes([0x06, 0x7D, 9] + [0] * 9)), (1600, 0x72F0, bytes([0x06, 0x7D, 8] + list(range(8))))]
m = car_awake(img, script=tx, ms=2300)
expect("0x72F0 on 0x67D goes out once each, DLC and data as sent", sent(m, 0x67D) == [bytes([0xA1, 0xA2, 0xA3]), bytes(range(8))], [d.hex() for d in sent(m, 0x67D)])
expect("0x72F0 on an ID that is not allowed (0x100) is refused with 1 and never sent",
       bytes([1, 0x01, 0x00]) in from_mcu(m, 0x73F1) and not sent(m, 0x100), from_mcu(m, 0x73F1))
expect("0x72F0 with DLC 9 is refused with 3", any(d[0] == 3 for d in from_mcu(m, 0x73F1)), from_mcu(m, 0x73F1))

burst = [(1300 + i, 0x72F0, bytes([0x06, 0x7D, 1, i])) for i in range(12)]
m = car_awake(img, script=burst, ms=2400)
out = [d[0] for d in sent(m, 0x67D)]
refused = [d for d in from_mcu(m, 0x73F1) if d[0] == 2]
expect("a burst of 12: the frames that fit go out in order, the rest are refused with 2 (none lost silently)",
       out == sorted(out) and len(out) + len(refused) == 12 and len(out) >= 8, (out, refused))

# ---- M1: subscriptions, allowlist, rate limit, the trip computer ------------------------------------------
ids8 = [0x67C, 0x629, 0x62B, 0x62D, 0x555, 0x6DA, 0x6D8, 0x6D6]
ids9 = ids8 + [0x678]
def subcmd(ids):
    return bytes([len(ids)]) + b"".join(struct.pack(">H", i) for i in ids)
m = car_awake(img, script=[(1300, 0x72F1, subcmd(ids8)), (1350, 0x72F2, b""), (1400, 0x72F1, subcmd(ids9)),
                           (1450, 0x72F2, b"")], ms=2600)
st = from_mcu(m, 0x73F2)
expect("8 subscriptions are accepted; 9 are refused with 3 and leave the 8 in place",
       len(st) == 2 and st[0][2] == 8 and st[1][2] == 8 and bytes([3, 0, 0]) in from_mcu(m, 0x73F1), (st, from_mcu(m, 0x73F1)))

deny = [(1300 + 50 * k, 0x72F0, struct.pack(">H", i) + bytes([1, 0x11])) for k, i in enumerate((0x6CB, 0x66F, 0x66C, 0x665))]
m = car_awake(img, script=deny, ms=2600)
expect("the allowlist is 0x67D only: 0x6CB, 0x66F, 0x66C and 0x665 are refused with 1 and never sent",
       [d for d in from_mcu(m, 0x73F1) if d[0] == 1] == [bytes([1]) + struct.pack(">H", i) for i in (0x6CB, 0x66F, 0x66C, 0x665)]
       and not any(sent(m, i) for i in (0x6CB, 0x66F, 0x665)) and not [d for d in sent(m, 0x66C) if d == b"\x11"],
       from_mcu(m, 0x73F1))

N, GAP, T0 = 40, 12, 1300
flood = [(T0 + GAP * i, 0x72F0, bytes([0x06, 0x7D, 1, i])) for i in range(N)] + [(2400, 0x72F2, b"")]
m = car_awake(img, script=flood, ms=3400)
tx_t = [(t, d[0]) for t, c, i, d in m.can.sent if i == 0x67D]
out = [b for t, b in tx_t]
refused = [d for d in from_mcu(m, 0x73F1) if d[0] == 2]
times = [t for t, b in tx_t]
worst = max((sum(1 for u in times if a <= u < a + w) - (10 + 30 * w / 1000.0)
             for a in times for w in (100, 250, 500, 1000)), default=0)
late = [b - a for a, b in zip(times[12:], times[13:])]
st = from_mcu(m, 0x73F2)
expect("rate limit: 40 frames at 83/s; every frame either goes out (in order) or is refused with 2",
       out == sorted(out) and len(set(out)) == len(out) and len(out) + len(refused) == N, (out, len(refused)))
expect("rate limit: no window holds more than the burst (10) plus 30 frames/s",
       worst <= 1.0, "excess %.1f; send times %s" % (worst, times))
expect("rate limit: after the burst the spacing is about 1/30 s (mean gap 30-40 ms)",
       late and 30 <= sum(late) / len(late) <= 40, late)
expect("rate limit: the status counts the ticks frames waited (held > 0)",
       st and len(st[-1]) == 13 and (st[-1][9] | st[-1][10] << 8) > 0, st)

# ---- M2: car frames (0x72F3 / 0x73F3) ------------------------------------------------------------------------
ids = list(CAR)
m = car_awake(img, script=[(1300, 0x72F3, subcmd(ids)), (1350, 0x72F2, b""), (1400, 0x72F3, subcmd([0x621, 0x6DB])),
                           (1450, 0x72F3, subcmd(ids + [0x621])), (1500, 0x72F3, subcmd(ids))], ms=2300)
st = from_mcu(m, 0x73F2)
expect("0x72F3 takes the 8 car frames (status: 8); an ID not on the list (0x6DB) is refused with 5, 9 IDs with 3",
       st and st[0][11] == 8 and bytes([5, 0x06, 0xDB]) in from_mcu(m, 0x73F1) and bytes([3, 0, 0]) in from_mcu(m, 0x73F1),
       (st, from_mcu(m, 0x73F1)))

T_FIRST, T_FUEL, T_STOP, END = 2400, 3150, 3300, 4900
b = M.Board(img)
m = M.Mcu(b, ms=END, script=M.NORMAL_SOC + [(100, 0x7240, b""), (1300, 0x72F3, subcmd(ids))])
m.car.every(100, 0, 0x575, bytes([0x03, 0, 0, 0]), start=600)
m.car.every(100, 0, 0x655, bytes([0, 0, 0x10, 0, 0, 0, 0, 0]), start=900)
per = {}
for k, (cid, p) in enumerate(CAR.items()):
    m.car.every(100, 0, cid, bytes.fromhex(p), start=T_FIRST + 7 * k)
    per[cid] = m.car.periodic[-1]
m.at(T_FUEL, lambda mcu: per[0x621].__setitem__(4, bytes.fromhex("2001142d02320000")))
m.at(T_STOP, lambda mcu: per[0x629].__setitem__(1, 10 ** 9))        # 0x629 goes quiet
def soc(mcu, cmd, data):
    if cmd == 0x5101 and data[:1] == b"\x02":
        mcu.link.send(mcu, 0x5401, bytes([1, data[1] if len(data) > 1 else 0]))
m.link.on_frame = soc
m.run()
cf = [(t, bytes(d)) for t, c, d in m.link.received if c == 0x73F3]
byid = {}
for t, d in cf:
    byid.setdefault(d[0] << 8 | d[1], []).append((t, d[2], d[3], d[4:4 + d[3]]))
expect("nothing goes out for a car frame before the car's first one (no boot contents)",
       cf and all(t >= T_FIRST for t, d in cf), cf[:2])
first = {cid: (v[0][2], v[0][3]) for cid, v in byid.items()}
want = {cid: (len(bytes.fromhex(p)), bytes.fromhex(p)) for cid, p in CAR.items()}
expect("each of the 8 car frames is forwarded with its DLC and data as the car sent it (0x35B with all 8 bytes)",
       first == want, {hex(k): (v[0], v[1].hex()) for k, v in first.items() if want.get(k) != v})
fuel = [(t, x) for t, f, n, x in byid.get(0x621, []) if x[3] == 0x2D]
arrive = [t for t, c, i, d in [x[:4] for x in m.can.received] if i == 0x621 and d[3:4] == b"\x2d"]
expect("a change (fuel 46 -> 45 litres) is forwarded within 30 ms of the car frame that carries it",
       fuel and arrive and arrive[0] <= fuel[0][0] <= arrive[0] + 30, (arrive[:1], fuel[:1]))
tt = [t for t, f, n, x in byid.get(0x527, [])]
gaps = [b2 - a2 for a2, b2 in zip(tt, tt[1:])]
expect("an unchanged frame (0x527) goes out again about once a second", len(gaps) >= 2 and all(950 <= g <= 1060 for g in gaps), gaps)
stale = [(t, f) for t, f, n, x in byid.get(0x629, []) if f & 2]
expect("0x629 stops: about 1 s later it is sent once marked stale (flag 2)",
       stale and T_STOP + 900 <= stale[0][0] <= T_STOP + 1300, (stale[:2], [(t, f) for t, f, n, x in byid.get(0x629, [])]))
ts = sorted(t for t, d in cf)
expect("at most one car frame per 10 ms tick", all(b2 - a2 >= 9 for a2, b2 in zip(ts, ts[1:])), ts[:12])

# ---- M3: the raw RDS bitstream (0x72F4 / 0x73F4) ---------------------------------------------------------------
expect("the production image has no RDS test pump and never calls the stock RDS service itself",
       "bridge_test_rds_pump" not in syms and struct.pack("<I", 0x00435EE9) not in img[len(stock):], sorted(syms))
G, OFFW = 0x5B9, {"A": 0x0FC, "B": 0x198, "C": 0x168, "D": 0x1B4}
def rds_check(info):
    r = info << 10
    for i in range(25, 9, -1):
        if r & (1 << i): r ^= G << (i - 10)
    return r & 0x3FF
def rds_block(info, off):
    return [(info >> (15 - i)) & 1 for i in range(16)] + [((rds_check(info) ^ OFFW[off]) >> (9 - i)) & 1 for i in range(10)]
def rds_0a(pi, seg, ps):
    return (rds_block(pi, "A") + rds_block(0x0400 | (10 << 5) | 0x08 | seg, "B") + rds_block(0xE0CD, "C")
            + rds_block(ord(ps[2 * seg]) << 8 | ord(ps[2 * seg + 1]), "D"))
# The tuner's reads carry the data bits (it undoes the on-air differential coding itself).
air = [b for rep in range(12) for seg in range(4) for b in rds_0a(0xC201, seg, "TESTFM  ")]
HAVE_CLANG = bool(shutil.which("clang"))
if HAVE_CLANG:
    timg, tlog, tsyms = ext_build.build(stock, defines=["TEST_RDS_PUMP"], audio_source=None, rebuild=True)
else:
    print("skip  the RDS checks: the test variant (TEST_RDS_PUMP) is built from source and needs clang")
def rds_run(script, ms):
    m = M.Mcu(M.Board(timg), ms=ms, script=M.NORMAL_SOC + [(100, 0x7240, b"")] + script)
    m.car.every(100, 0, 0x575, bytes([0x03, 0, 0, 0]), start=600)
    m.car.every(100, 0, 0x655, bytes([0, 0, 0x10, 0, 0, 0, 0, 0]), start=900)
    tef = P.Tef668x()
    next(p for p in m.periph if isinstance(p, P.I2c)).devices[0x64] = tef
    for k in range(0, len(air), 32):               # real speed: 32 bits every ~27 ms
        m.at(1200 + (k // 32) * 27, lambda mcu, c=air[k:k + 32]: tef.feed_bits(c))
    fed = []
    m.uc.hook_add(UC_HOOK_CODE, lambda uc, a, n, d: fed.append(1 if uc.reg_read(UC_ARM_REG_R0) else 0), begin=0x434F7C, end=0x434F7C)
    def soc(mcu, cmd, data):
        if cmd == 0x5101 and data[:1] == b"\x02":
            mcu.link.send(mcu, 0x5401, bytes([1, data[1] if len(data) > 1 else 0]))
    m.link.on_frame = soc
    m.run()
    return m, tef, fed
def rds_checks():
    m, tef, fed = rds_run([(1500, 0x72F4, b"\x01"), (2200, 0x72F2, b""), (3000, 0x72F4, b"\x00"), (3100, 0x72F2, b"")], 4400)
    batches = [(t, bytes(d)) for t, c, d in m.link.received if c == 0x73F4]
    got = b"".join(d[1:] for t, d in batches)
    served = b"".join(tef.served)
    expect("RDS: the stock poll reads the tuner through the hook (%d reads), nothing forwarded before 0x72F4 on"
           % len(tef.served), len(tef.served) > 60 and batches and batches[0][0] > 1500, (len(tef.served), batches[:1]))
    expect("RDS: batches of 8 reads (status + 32 raw bits each), the same bytes and order the tuner served",
           {d[0] for t, d in batches} == {8} and all(len(d) == 1 + 48 for t, d in batches) and got and got in served,
           (len(batches), got[:12].hex(), served[:12].hex()))
    want_bits = [(x[2 + i // 8] >> (7 - i % 8)) & 1 for x in tef.served for i in range(32)]
    expect("RDS: the stock decoder still gets exactly the bits the tuner served (%d bits)" % len(fed), fed == want_bits,
           (len(fed), len(want_bits)))
    st = from_mcu(m, 0x73F2)
    late = [t for t, d in batches if t > 3300]
    expect("RDS: status says on (byte 12 = 1) while forwarding, 0 after 0x72F4 off; nothing forwarded after it",
           len(st) == 2 and st[0][12] == 1 and st[1][12] == 0 and not late, (st, late))
    m, tef, fed = rds_run([(50, 0x72F4, b"\x01"), (60, 0x72F2, b"")], 1100)
    st = from_mcu(m, 0x73F2)
    expect("RDS: 0x72F4 works before the BAP stack has started (not refused with 4; status: inactive, RDS on)",
           not [d for d in from_mcu(m, 0x73F1) if d[0] == 4] and st and st[0][1] == 0 and st[0][12] == 1,
           (from_mcu(m, 0x73F1), st))


if HAVE_CLANG:
    rds_checks()

# ---- M4: the AudioSD source byte, in the same image --------------------------------------------------------------
expect("the release image carries audiosd_patch's 12 bytes exactly", all(img[a - 0x400000:a - 0x400000 + len(new)] == new
       for a, old, new, why in __import__("audiosd_patch").sites(0x10)))
steps = [(1400, 4, "Daft Punk", "Get Lucky"), (1900, 2, "Mum", "+44 7700 900123"), (2400, 4, "Jungle", "The Wave")]
m = car_awake(img, script=[(t, A.CMD, A.payload(a, b, mode)) for t, mode, a, b in steps], ms=3600)
rx, msgs = bap.Reassembler(), []
for t, c, i, d in m.can.sent:
    if i == 0x66C:
        x = rx.feed(d)
        if x and x[1] == A.LSG and x[0] in (3, 4) and x[2] == A.FCT_SOURCE:
            msgs.append((t, x[3][0]))
seq = []
for t, src in msgs:
    if not seq or seq[-1] != src:
        seq.append(src)
expect("with the bridge in, 0x72DF mode 4 publishes ActiveSource 0x10 (player), mode 2 stays 0x11 (PHONE)",
       [x for x in seq if x in (0x10, 0x11)][-3:] == [0x10, 0x11, 0x10], (seq, msgs[-6:]))
expect("... and the MCU took no CPU fault", not m.faults, m.faults)

# ---- a whole protocol behind the bridge -------------------------------------------------------------------
nav = NavSd()
asks = cluster_msgs([(bap.GET, 0x32, 2, b""), (bap.GET, 0x32, 3, b""), (bap.GET, 0x32, 1, b"")], at=1900, gap=200)
m = car_awake(img, script=[(1300, 0x72F1, bytes([1, 0x06, 0x7C]))], cluster=asks, navsd=nav, ms=3200)
got, ra = [], bap.Reassembler()
for d in sent(m, 0x67D):
    x = ra.feed(d)
    if x:
        got.append(x)
expect("NavSD over the bridge: the SoC server saw Get BAP_Config, FunctionList, GetAll",
       [(op, fct) for t, op, fct, b in nav.requests] == [(bap.GET, 2), (bap.GET, 3), (bap.GET, 1)], nav.requests)
expect("the cluster gets Status BAP_Config, FunctionList and a segmented StatusAll on 0x67D, in order",
       [(op, lsg, fct) for op, lsg, fct, b in got] == [(bap.STATUS, 0x32, 2), (bap.STATUS, 0x32, 3), (bap.STATUS, 0x32, 1)]
       and got[2][3] == NavSd.CONFIG + NavSd.FLIST + bytes([0x0A, 0]), [bap.describe(*g) for g in got])
expect("meanwhile AudioSD (stock) keeps its heartbeat on 0x66C", any(d[:2] == bytes([0x3C, 0x42]) for d in sent(m, 0x66C)))

# ---- the guard still covers a crash -----------------------------------------------------------------------
d = bytearray(img)
d[0x12A3C:0x12A3E] = b"\x00\xde"
boots = M.run_boots(M.Board(bytes(d)), [M.NORMAL_SOC] * 4, ms=1500)
expect("with the extension, a crash loop still trips the guard at boot 3",
       [n for n, b_ in enumerate(boots, 1) if any(a[1] == "request-update" for a in b_.api_calls)][:1] == [3], [b_.end for b_ in boots])

print("\n%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
