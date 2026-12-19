#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Cluster audio text (BAP AudioSD, LSG 0x31) from the SoC through stock command 0x72DF, in mcu_emu.py with the
real SW0317 bootloader and app. Runs 1 and 2 pin down what the stock app does with 0x72DF; run 3 compares the
stock app with audiosd_patch.py's (guarded, as it would be flashed), mode by mode.

usage: python3 -I tests/radio-bin/test_audiosd.py [PQ0317_radio.bin]     (about 5 minutes; needs unicorn)
The image: the argument, $RADIO_BIN, or firmware/extracted/radio.bin.
The car is scripted: KL15 on (0x575 = 03), the BAP start trigger (0x655), a cluster asking on 0x67C.
The SoC acknowledges power-on and sends 0x72DF at fixed times.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "radio-bin"))
import audiosd as A  # noqa: E402
import audiosd_patch  # noqa: E402
import bap  # noqa: E402
import mcu_emu as M  # noqa: E402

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


def run(image, socs=(), cluster=(), ms=5000, kl15=((600, 3),)):
    """Boot with the BAP stack started. socs: (ms, payload) 0x72DF sends at absolute times; cluster:
    (ms, op, fct) AudioSD requests on 0x67C; kl15: (ms, 0x575 byte 0) changes."""
    m = M.Mcu(M.Board(image), ms=ms, script=M.NORMAL_SOC + [(100, 0x7240, b"")])
    term = m.car.every(100, 0, 0x575, bytes([0, 0, 0, 0]), start=600) or m.car.periodic[-1]
    m.car.every(100, 0, 0x655, bytes([0, 0, 0x10, 0, 0, 0, 0, 0]), start=900)
    for t, v in kl15:
        m.at(t, lambda mcu, v=v: term.__setitem__(4, bytes([v, 0, 0, 0])))
    for t, data in socs:
        m.at(t, lambda mcu, data=data: mcu.link.send(mcu, A.CMD, data))
    for t, op, fct in cluster:
        for p in bap.encode(op, A.LSG, fct, b""):
            m.car.frames.append((t, 0, 0x67C, p))
            t += 10
    m.car.frames.sort(key=lambda f: f[0])

    def soc(mcu, cmd, data):
        if cmd == 0x5101 and data[:1] == b"\x02":
            mcu.link.send(mcu, 0x5401, bytes([1, data[1] if len(data) > 1 else 0]))
    m.link.on_frame = soc
    m.run()
    rx, msgs = bap.Reassembler(), []
    for t, c, i, d in m.can.sent:
        if i == 0x66C:
            msg = rx.feed(d)
            if msg and msg[1] == A.LSG:
                msgs.append((t, msg))
    return m, msgs


def view(msgs, until=None, since=0):
    v = A.ClusterView()
    for t, msg in msgs:
        if since <= t and (until is None or t < until):
            v.feed(msg)
    return v


def statuses(msgs, fct, since=0, until=None):
    return [(t, msg[3]) for t, msg in msgs if msg[2] == fct and msg[0] in (3, 4) and since <= t and (until is None or t < until)]


def station_texts(msgs, since=0, until=None):
    return [(t, A.decode_station_info(b)["texts"]) for t, b in statuses(msgs, A.FCT_STATION_INFO, since, until)]


if not os.path.exists(PQ):
    sys.exit("no stock SW0317 radio.bin at %r: pass its path, set RADIO_BIN, or run scripts/unpack_firmware.sh" % PQ)
stock = open(PQ, "rb").read()

# --- payloads -------------------------------------------------------------------------------------------------
p = A.payload("Daft Punk", "Get Lucky")
expect("payload: 99 bytes, texts padded to 48, lengths and mode at 96..98",
       len(p) == 99 and p[:9] == b"Daft Punk" and p[48:57] == b"Get Lucky" and p[96:] == bytes([9, 9, 2]))
expect("fit: cuts UTF-8 on a character boundary at 48 bytes", A.fit("é" * 30) == "é".encode() * 24)
expect("fit: control characters become spaces, ends trimmed", A.fit("\tA\nB ") == b"A B")
expect("rmt frame: [cmd>>8 & 7, 0x72, 0xDF, len+1, 0, data]", A.rmt_frame(p)[:5] == bytes([2, 0x72, 0xDF, 100, 0]))

# --- run 1: the basic path, modes, bad input, bursts --------------------------------------------------------
burst = [(3600 + 20 * k, A.payload("Artist %d" % k, "Song %d" % k)) for k in range(10)]
bad_len = bytearray(A.payload("x" * 48, "y" * 48))
bad_len[96] = bad_len[97] = 60
m, msgs = run(stock, ms=5000, socs=[
    (700, A.payload("Before start", "Pre")),           # before the BAP stack starts (~956 ms)
    (2000, A.payload("Daft Punk", "Get Lucky")),
    (2700, A.payload("Radio 1", "", A.INCOMING_CALL)),
    (3000, A.payload("Bad", "Mode", 6)),
    (3300, A.payload("", "", A.OFF)),
] + burst + [(4200, bytes(bad_len))], cluster=[
    (1500, bap.GET, 1),                                   # GetAll after the start
    (2500, bap.GET, A.FCT_STATION_INFO),
    (4700, bap.GET, A.FCT_STATION_INFO),
])
st = station_texts(msgs)
expect("the radio runs and AudioSD starts (BAP_Config on 0x66C)", any(msg[2] == 2 for t, msg in msgs), msgs[:3])
pre = [x for x in st if x[0] < 1990]
getall = [b for t, b in statuses(msgs, 1, 1500, 1990)]
expect("0x72DF before the BAP stack starts is dropped, not replayed: GetAll after the start has no texts",
       not pre and getall and not any(b"Before start" in b for b in getall), (pre, getall))
v = view(msgs, 2700, 1990)
expect("mode 2: OperationState 0, ActiveSource 0x11, CurrentStationInfo [Daft Punk, Get Lucky, '']",
       (v.opstate, v.source, v.texts) == (0, 0x11, [b"Daft Punk", b"Get Lucky", b""]), (v.opstate, v.source, v.texts))
raw = [b for t, b in statuses(msgs, A.FCT_STATION_INFO, 1990, 2490)]
expect("CurrentStationInfo body: [9 Daft Punk][9 Get Lucky][0][switches 0][handle 0 0], start frame 80 18",
       raw and raw[-1] == b"\x09Daft Punk\x09Get Lucky\x00\x00\x00\x00"
       and any(d[:2] == b"\x80\x18" for t, c, i, d in m.can.sent if i == 0x66C and 1990 <= t < 2490), raw)
expect("a cluster Get of fct 21 is answered with the current texts",
       any(x[1][:2] == [b"Daft Punk", b"Get Lucky"] for x in station_texts(msgs, 2500, 2700)), station_texts(msgs, 2500, 2700))
v = view(msgs, 3000, 2700)
expect("mode 1: ActiveSource 0x12, text 1 only", (v.opstate, v.source, v.texts) == (0, 0x12, [b"Radio 1", b"", b""]),
       (v.opstate, v.source, v.texts))
expect("mode 6 (invalid): nothing published", not [x for x in msgs if 3000 <= x[0] < 3290 and x[1][2] in (15, 16, 21)],
       [x for x in msgs if 3000 <= x[0] < 3290])
v = view(msgs, 3600, 3290)
expect("mode 0: OperationState 1, ActiveSource 0, texts empty", (v.opstate, v.source, v.texts) == (1, 0, [b"", b"", b""]),
       (v.opstate, v.source, v.texts))
last = view(msgs, 4190, 3600)
expect("a burst of 10 in 200 ms: the cluster ends on the last one", last.texts and last.texts[:2] == [b"Artist 9", b"Song 9"],
       station_texts(msgs, 3600, 4190))
expect("lengths above 48 are cut to 48 by the MCU", any(x[1][:2] == [b"x" * 48, b"y" * 48] for x in station_texts(msgs, 4200)),
       station_texts(msgs, 4200))
expect("no CPU fault in the MCU", not m.faults, m.faults)
print("      (%d AudioSD messages; CurrentStationInfo at %s ms)" % (len(msgs), [t for t, x in st]))

# --- run 2: UTF-8, full length, an identical resend, KL15 off and on ------------------------------------------
long1 = "Ünïcödé 🎵 " + "x" * 40
want = A.fit(long1)
m, msgs = run(stock, ms=8500, socs=[(2000, A.payload(long1, "Title")), (2600, A.payload(long1, "Title")),
                                    (7300, A.payload(long1, "Title"))],
              kl15=[(600, 3), (3500, 0), (6000, 3)], cluster=[(7000, bap.GET, A.FCT_STATION_INFO), (8100, bap.GET, A.FCT_STATION_INFO)])
expect("UTF-8 text goes out byte for byte, 48 bytes, segmented",
       any(x[1][0] == want for x in station_texts(msgs, 2000, 2590)) and len(want) == 48, station_texts(msgs, 2000, 2590))
same = station_texts(msgs, 2600, 3400)
expect("an identical resend is published again (same texts)", same and all(x[1][0] == want for x in same), same)
restart = [t for t, msg in msgs if t >= 6000 and msg[0] == 0 and msg[2] == 2]
expect("KL15 off and on restarts AudioSD (Reset BAP_Config)", bool(restart), [(t, msg[0], msg[2]) for t, msg in msgs if t >= 3400])
blank = station_texts(msgs, 7000, 7300)
expect("after the restart the texts are gone until the SoC sends again", blank and blank[-1][1] == [b"", b"", b""], blank)
back = station_texts(msgs, 7300)
expect("the SoC's next 0x72DF brings them back", back and back[-1][1][:2] == [want, b"Title"], back)
expect("no CPU fault in the MCU (run 2)", not m.faults, m.faults)

# --- run 3: audiosd_patch.py against stock, the same frames ---------------------------------------------------
patched, plog = audiosd_patch.patch(stock)                 # 0x10 for mode 4, with the guard
steps = [(2000, 4, "Jungle", "The Wave"), (2500, 2, "Mum", "+44 7700 900123"), (2900, 3, "Mum", "+44 7700 900123"),
         (3300, 5, "Mum", "+44 7700 900123"), (3700, 1, "Mum", ""), (4100, 6, "Bad", "Mode"), (4400, 0, "", ""),
         (4800, 4, "Daft Punk", "Get Lucky")]
ends = [t for t, *_ in steps[1:]] + [5400]
runs = {}
for name, img in (("stock", stock), ("patched", patched)):
    runs[name] = run(img, ms=5400, socs=[(t, A.payload(a, b, mode)) for t, mode, a, b in steps],
                     cluster=[(1500, bap.GET, 1), (2300, bap.GET, A.FCT_SOURCE)])
for name, table in (("stock", A.MODES), ("patched", A.PATCHED_MODES)):
    m, msgs = runs[name]
    seen, want = [], []
    for (t, mode, a, b), end in zip(steps, ends):
        if mode > 5:
            continue
        v = view(msgs, end - 10, t)
        texts = [b"", b"", b""] if mode == 0 else [A.fit(a), A.fit(b), b""]
        seen.append((mode, v.opstate, v.source, v.texts))
        want.append((mode,) + table[mode] + (texts,))
    expect("%s: modes 4, 2, 3, 5, 1, 0, 4 give the sources %s" % (name, [table[x[0]][1] for x in want]), seen == want,
           [(s, w) for s, w in zip(seen, want) if s != w])
    bad = [x for x in msgs if 4100 <= x[0] < 4390 and x[1][2] in (15, 16, 21)]
    expect("%s: mode 6 (invalid) publishes nothing" % name, not bad, bad)
    expect("%s: no CPU fault in the MCU" % name, not m.faults, m.faults)
get = [b for t, b in statuses(runs["patched"][1], A.FCT_SOURCE, 2300, 2490)]
expect("patched: a cluster's Get of ActiveSource during mode 4 is answered with 0x10", get and get[-1][:1] == b"\x10", get)


def body(msgs):
    return [(msg[0], msg[2], msg[3]) for t, msg in msgs]


def masked(msgs):
    """The messages with mode 4's ActiveSource (0x10 or 0x11) blanked, the only allowed difference."""
    return [(op, fct, b"\x00" + d[1:] if fct == A.FCT_SOURCE and d[:1] in (b"\x10", b"\x11") else d)
            for op, fct, d in body(msgs)]


same = masked(runs["stock"][1]) == masked(runs["patched"][1])
expect("patched == stock message for message, apart from mode 4's ActiveSource byte (%d messages)" % len(runs["stock"][1]),
       same, (body(runs["stock"][1])[:6], body(runs["patched"][1])[:6]))

print("\n%d passed, %d failed" % (passed, failed))
sys.exit(1 if failed else 0)
