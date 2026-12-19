# SPDX-License-Identifier: GPL-3.0-or-later
"""rds_gen.py: RDS groups as a station sends them, as the raw bits the radio MCU forwards (0x73F4).

For the emulator (bridge_sim.py) and tests of an RDS decoder on the SoC. EN 50067:
a group is four 26-bit blocks (16 data bits and a 10-bit check word with the block's offset word). On air the
bits are differentially encoded; the TEF668x undoes that, and the MCU's reads carry the data bits themselves
(seen on a real tuner), so the bits here are data bits too. Groups:
  0A  PS (4 segments), TP/TA, music, an AF pair
  2A  RadioText (16 segments of 4 characters, ended by 0x0D), with the A/B flag
  3A  the ODA announcement of RadioText+ (AID 0x4BD7) in group 11A
  11A RT+ tags (item toggle and running bits): content type 4 ITEM.ARTIST and 1 ITEM.TITLE
  4A  clock time (MJD, UTC hour and minute, local offset)

  python3 -I rds_gen.py    prints a station's first second as 0x73F4 payloads
"""
import datetime

G = 0x5B9
OFFSETS = {"A": 0x0FC, "B": 0x198, "C": 0x168, "C'": 0x350, "D": 0x1B4}
RTPLUS_AID = 0x4BD7
RTPLUS_GROUP = 22          # group 11A: (11 << 1) | version A


def check(info):
    r = info << 10
    for i in range(25, 9, -1):
        if r & (1 << i):
            r ^= G << (i - 10)
    return r & 0x3FF


def block(info, off):
    w = (info & 0xFFFF) << 10 | (check(info & 0xFFFF) ^ OFFSETS[off])
    return [(w >> i) & 1 for i in range(25, -1, -1)]


def group(pi, b, c, d):
    return block(pi, "A") + block(b, "B") + block(c, "C") + block(d, "D")


class Station:
    def __init__(self, pi=0xC201, ps="TESTFM", pty=10, tp=True):
        self.pi, self.pty, self.tp = pi, pty, tp
        self.ps = ps
        self.rt, self.ab = "", False
        self.artist = self.title = None
        self.toggle = False

    def b(self, gtype, low):
        return (gtype << 12) | (int(self.tp) << 10) | (self.pty << 5) | low

    def ps_groups(self, ta=False):
        p = (self.ps + " " * 8)[:8].encode("latin-1")
        return [group(self.pi, self.b(0, (int(ta) << 4) | 0x08 | s), 0xE0CD, p[2 * s] << 8 | p[2 * s + 1]) for s in range(4)]

    def set_rt(self, text, artist=None, title=None):
        """A new radiotext (the A/B flag flips); artist and title must be substrings of it for RT+."""
        self.rt, self.ab = text, not self.ab
        self.artist, self.title = artist, title
        self.toggle = not self.toggle

    def rt_groups(self):
        t = (self.rt + "\r").encode("latin-1")
        t += b" " * (-len(t) % 4)
        return [group(self.pi, self.b(2, (int(self.ab) << 4) | s), t[4 * s] << 8 | t[4 * s + 1], t[4 * s + 2] << 8 | t[4 * s + 3])
                for s in range(len(t) // 4)]

    def rtplus_groups(self, running=True):
        oda = group(self.pi, self.b(3, RTPLUS_GROUP), 0x0000, RTPLUS_AID)
        tags = 0
        if self.artist and self.title:
            a, t = self.rt.index(self.artist), self.rt.index(self.title)
            tags = (4 << 29) | (a << 23) | ((len(self.artist) - 1) << 17) | (1 << 11) | (t << 5) | (len(self.title) - 1)
        b = (11 << 12) | (int(self.tp) << 10) | (self.pty << 5) | (int(self.toggle) << 4) | \
            (int(running and tags != 0) << 3) | ((tags >> 32) & 7)
        return [oda, group(self.pi, b, (tags >> 16) & 0xFFFF, tags & 0xFFFF)]

    def ct_group(self, when=None, offset_half_hours=0):
        when = when or datetime.datetime.now(datetime.timezone.utc)
        mjd = (when.date() - datetime.date(1858, 11, 17)).days
        b = self.b(4, (mjd >> 15) & 3)
        c = ((mjd & 0x7FFF) << 1) | (when.hour >> 4)
        d = ((when.hour & 0xF) << 12) | (when.minute << 6) | (0x20 if offset_half_hours < 0 else 0) | abs(offset_half_hours)
        return group(self.pi, b, c, d)

    def cycle(self):
        """One round of what the station sends: PS, the radiotext, RT+, the clock."""
        gs = []
        gs += self.ps_groups()
        gs += self.rt_groups()
        gs += self.rtplus_groups()
        gs += self.ps_groups()
        gs.append(self.ct_group())
        return gs


class Air:
    """Data bits -> the MCU's 32-bit reads (the tuner has already undone the differential coding)."""

    def __init__(self):
        self.pending = []

    def reads(self, groups):
        for g in groups:
            self.pending.extend(g)
        out = []
        while len(self.pending) >= 32:
            bits, self.pending = self.pending[:32], self.pending[32:]
            out.append(bytes(sum(bits[8 * k + i] << (7 - i) for i in range(8)) for k in range(4)))
        return out


def batches(reads, status=0x8000):
    """0x73F4 payloads: {8, (status u16 BE, 4 raw-bit bytes) x 8}, as bridge.c sends them."""
    out = []
    for i in range(0, len(reads) - 7, 8):
        p = bytes([8])
        for r in reads[i:i + 8]:
            p += status.to_bytes(2, "big") + r
        out.append(p)
    return out


if __name__ == "__main__":
    s = Station()
    s.set_rt("Jungle - The Wave", "Jungle", "The Wave")
    air = Air()
    for p in batches(air.reads(s.cycle()))[:5]:
        print("73f4", p.hex(" "))
