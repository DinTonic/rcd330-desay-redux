#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compares tests/cpnav/run.sh's runs of the radio's own libiAP2 (src/libwcp-cpnav, docs/how-it-works.md).

  python3 -I tests/cpnav/check.py OUT_DIR

Runs: base (stock, packets captured), cpnav (the library, listening on /tmp/run/wcp/cluster.sock), off
(WCP_CLUSTER=0), wiredoff (WCP_CLUSTER_WIRED=0), nolisten (nobody listening), nponly (WCP_CLUSTER_NOWPLAYING=0), addon
(listening on the add-on's /tmp/run/aa/cpnav.sock, with a stale cluster.sock). Exit 0 when every check passes.
"""
import os
import re
import sys

OUT = sys.argv[1]
RG_ID = 0x2C
START_RG = bytes.fromhex("4040001c5200" "000600" "00002c" "00040001000400020004000300040004")
START_NP = bytes.fromhex("4040" "0026" "5000" "0014" "0000" "00040000" "00040001" "00040006" "0004000c"
                         "000c" "0001" "00040000" "00040007")
WANT_RG = "0013" "5201" "0005000101" "000800070000300c"  # length 19, RouteGuidanceUpdate, state 1, 12300 m
WANT_NP = "0013" "5001" "000d0000" "00090001536f6e6700"  # NowPlayingUpdate, Title "Song"
failures, checks = [], []


def check(ok, what):
    print("%s %s" % ("PASS" if ok else "FAIL", what))
    checks.append(what)
    if not ok:
        failures.append(what)


def read(name):
    p = os.path.join(OUT, name)
    return open(p).read() if os.path.exists(p) else ""


def steps(name):
    """{step: [(msgid, bytes)]}: the messages captured after each step marker (before the next)."""
    out, cur = {"start": []}, "start"
    for line in read(name + ".cap").splitlines():
        w = line.split()
        if not w:
            continue
        if w[0] == "step":
            cur = " ".join(w[1:])
            out[cur] = []
        else:
            out[cur].append((int(w[0], 16), bytes.fromhex(w[1])))
    return out


def params(msg, start=6):
    """[(id, data)] of a message (from 40 40) or a group (start 4)."""
    out, i = [], start
    while i + 4 <= len(msg):
        n = msg[i] << 8 | msg[i + 1]
        if n < 4 or i + n > len(msg):
            raise ValueError("bad parameter at %d" % i)
        out.append((msg[i + 2] << 8 | msg[i + 3], msg[i + 4:i + n]))
        i += n
    if i != len(msg):
        raise ValueError("trailing bytes")
    return out


def ids(data):
    return [data[k] << 8 | data[k + 1] for k in range(0, len(data), 2)]


def one(st, step, msgid):
    m = [b for i, b in st.get(step, []) if i == msgid]
    return m[0] if len(m) == 1 else None


def datagrams(name):
    return re.findall(r"datagram kind (\d+) link (\d+) \[(\d+)\] ?([0-9a-f]*)", read(name + ".out"))


def table(name, what, link):
    m = re.search(r"^%s %d (.*)$" % (what, link), read(name + ".out"), re.M)
    return m.group(1).split() if m else None


runs = {n: steps(n) for n in ("base", "cpnav", "off", "wiredoff", "nolisten", "nponly", "addon")}
base, cp = runs["base"], runs["cpnav"]
check(all(re.search(r"^done$", read(n + ".out"), re.M) for n in runs), "every run reached its end")
log = read("cpnav.log")
check("[cpnav] on in" in log, "the library was on (the SW0317 libiAP2: code, tables and BuildID)")

# The CarPlay identification
b1, c1 = one(base, "identification 1", 0x1D01), one(cp, "identification 1", 0x1D01)
check(b1 is not None and c1 is not None, "one identification each for the CarPlay link")
if b1 and c1:
    check((c1[2] << 8 | c1[3]) == len(c1), "its length field is right (%d bytes, stock %d)" % (len(c1), len(b1)))
    pb, pc = params(b1), params(c1)
    check([p for p, _ in pc] == [p for p, _ in pb] + [30], "the stock parameters, in order, then parameter 30")
    check(all(x == y for x, y in zip(pb, pc) if x[0] not in (6, 7)), "every parameter but 6 and 7 byte-identical")
    db, dc = dict(pb), dict(pc)
    check(ids(dc[6]) == ids(db[6]) + [0x5200, 0x5203, 0x5000, 0x5002], "parameter 6 (sent): stock + 5200 5203 5000 5002")
    check(ids(dc[7]) == ids(db[7]) + [0x5201, 0x5202, 0x5204, 0x5001], "parameter 7 (received): stock + 5201 5202 5204 5001")
    gd = dict(params(dc[30], 0)) if 30 in dc else {}
    check(gd.get(0) == RG_ID.to_bytes(2, "big") and gd.get(1) == b"Volkswagen\x00"
          and [gd.get(k) for k in range(2, 9)] == [x.to_bytes(2, "big") for x in (128, 128, 128, 128, 50, 128, 50)],
          "parameter 30: component %#x, Volkswagen, LIVI's limits (as wcpd's)" % RG_ID)
    comps = {}
    for p, d in pb:
        try:
            inner = dict(params(d, 0))
        except ValueError:
            continue
        if 0 in inner and len(inner[0]) == 2 and p >= 14:
            comps[p] = inner[0][0] << 8 | inner[0][1]
    check(RG_ID not in comps.values(), "component id %#x is not a stock one (%s)" % (RG_ID, sorted(comps.values())))

# StartRouteGuidanceUpdates and StartNowPlayingUpdates once accepted and authenticated
s = one(cp, "authenticated 1", 0x5200)
check(s == START_RG, "0x5200 after authentication: %s" % (s.hex() if s else None))
check(one(cp, "accepted 1", 0x5200) is None and one(cp, "accepted 1", 0x5000) is None, "nothing before authentication")
check(all(i not in (0x5200, 0x5000) for st in base.values() for i, _ in st), "stock never sends 0x5200 or 0x5000")
check(one(cp, "authenticated 1", 0x5000) == START_NP, "0x5000 after authentication")
order = [i for i, _ in cp.get("authenticated 1", []) if i in (0x5200, 0x5000)]
check(order == [0x5200, 0x5000], "0x5200 first, then 0x5000: %s" % ["%04x" % i for i in order])
strip = lambda st, k: [(i, b) for i, b in st.get(k, []) if i not in (0x5200, 0x5000)]  # noqa: E731
check(strip(cp, "authenticated 1") == strip(base, "authenticated 1"), "the stock messages after authentication unchanged")

# The datagrams
dg = datagrams("cpnav")
kinds = [(int(k), int(l)) for k, l, _, _ in dg]
check((2, 1) in kinds and (4, 1) in kinds and (6, 1) in kinds, "link 1: identified (2), 0x5200 sent (4), 0x5000 sent (6)")
check([d for k, _, _, d in dg if k == "1"] == [WANT_RG, WANT_NP], "kind 1: 0x5201 and 0x5001, from their length field on")
check("deliver 5201 index -1" in read("base.out"), "stock has no handler for 0x5201")
check(re.search(r"link 1: received 0x5201 \[17\] " + WANT_RG, log) is not None, "the first 0x5201 logged in hex")

# A rejection naming parameter 30, with now playing declared: put on now playing
rb, rc = one(base, "rejected 2", 0x1D01), one(cp, "rejected 2", 0x1D01)
check(rb is not None and rb == rc, "after a rejection, the identification sent again is the stock one")
check(params(one(cp, "identification 2", 0x1D01))[-1][0] == 30, "the first identification on that link had parameter 30")
sent2 = table("cpnav", "sent", 2)
check(sent2 is not None and "5200" not in sent2 and "5000" not in sent2, "link 2's tables back to stock")
check(read("cpnav.np-rejected").startswith("wired: ") and not read("cpnav.nav-rejected"),
      "put on now playing: cluster-np.rejected written, cluster-nav.rejected not")
check("route guidance without now playing from the next connection" in log, "logged")
check((7, 2) in kinds and not any(k == 5 for k, _ in kinds), "kind 7 for link 2, no kind 5")
sent4, recv4 = table("cpnav", "sent", 4), table("cpnav", "recv", 4)
check(sent4 is not None and "5200" in sent4 and "5000" not in sent4 and recv4 is not None and "5201" in recv4
      and "5001" not in recv4, "the next CarPlay link: route guidance, no now playing")
p4 = params(one(cp, "identification 4", 0x1D01) or b"\x40\x40\x00\x06\x1d\x01")
check(p4 and p4[-1][0] == 30 and ids(dict(p4)[6])[-2:] == [0x5200, 0x5203], "its identification has parameter 30, 5200 5203")

# A rejection naming another parameter (16): this link back to stock, not put on route guidance
check(params(one(cp, "identification 5", 0x1D01))[-1][0] == 30, "link 5 declared route guidance")
check(one(base, "rejected 5", 0x1D01) == one(cp, "rejected 5", 0x1D01) is not None,
      "after its rejection, the stock identification again")
sent5 = table("cpnav", "sent", 5)
check(sent5 is not None and "5200" not in sent5, "link 5's tables back to stock")
check("link 5: the iPhone rejected the identification; back to the stock identification on this link (not put on route "
      "guidance)" in log and not any(k in (5, 7) and l == 5 for k, l in kinds), "logged, no flag and no kind 5 or 7 for it")

# An iPod link left alone
b3, c3 = one(base, "identification 3", 0x1D01), one(cp, "identification 3", 0x1D01)
check(b3 is not None and b3 == c3, "the iPod link's identification byte-identical")
check(table("cpnav", "sent", 3) == table("base", "sent", 3), "the iPod link's tables unchanged")

# Off, or nobody listening: stock throughout
check(runs["off"] == base, "WCP_CLUSTER=0: every message byte-identical to stock")
check(runs["wiredoff"] == base, "WCP_CLUSTER_WIRED=0: every message byte-identical to stock")
check("off (WCP_CLUSTER=0" in read("off.log") and "WCP_CLUSTER_WIRED=0)" in read("wiredoff.log"), "both logged as off")
check(runs["nolisten"] == base, "nobody listening on either socket: every message byte-identical to stock")
check("nobody listens on /tmp/run/wcp/cluster.sock or /tmp/run/aa/cpnav.sock" in read("nolisten.log"), "logged")
check(not read("nolisten.np-rejected") and not read("nolisten.nav-rejected"), "and no flag written")

# Now playing off: route guidance only; its rejection is put on route guidance, and the next link stays stock
np = runs["nponly"]
pn = dict(params(one(np, "identification 1", 0x1D01)))
check(ids(pn[6]) == ids(dict(params(b1))[6]) + [0x5200, 0x5203] and ids(pn[7]) == ids(dict(params(b1))[7]) + [0x5201, 0x5202, 0x5204],
      "WCP_CLUSTER_NOWPLAYING=0: route guidance declared, now playing not")
check(one(np, "authenticated 1", 0x5200) == START_RG and all(i != 0x5000 for st in np.values() for i, _ in st),
      "0x5200 sent, 0x5000 never")
check(read("nponly.nav-rejected").startswith("wired: ") and not read("nponly.np-rejected"),
      "its rejection: cluster-nav.rejected (no more tries)")
check(one(np, "identification 4", 0x1D01) == one(base, "identification 4", 0x1D01) and
      "link 4: CarPlay; /storage/data/wcp/cluster-nav.rejected, so its identification stays stock" in read("nponly.log"),
      "the next CarPlay link stays stock, without a restart of the service")

# The add-on's socket, with a stale cluster.sock: the same identification and datagrams, there
ad = runs["addon"]
check(one(ad, "identification 1", 0x1D01) == c1, "the add-on's socket alone: the same identification")
check([d for d in datagrams("addon") if d[0] != "7"] == [d for d in dg if d[0] != "7"] and ("7", "2", "0", "") in datagrams("addon"),
      "the same datagrams, on /tmp/run/aa/cpnav.sock")
check("to /tmp/run/aa/cpnav.sock" in read("addon.log") and "to /tmp/run/wcp/cluster.sock" in log, "each logged where to")

print("tests/cpnav: %d checks, %d failed" % (len(checks), len(failures)))
sys.exit(1 if failures else 0)
