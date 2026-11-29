#!/usr/bin/env python3
"""Scripted iAP2 peer for the emulator test. usage: fake_iphone.py SOCKET_PATH"""
import socket, struct, sys

def cks(b): return (-sum(b)) & 0xff
def tlvs(b):
    out = {}
    while len(b) >= 4:
        n, pid = struct.unpack(">HH", b[:4])
        if n < 4 or n > len(b): raise ValueError("bad TLV")
        out.setdefault(pid, []).append(b[4:n]); b = b[n:]
    return out
def tlv(pid, v=b""): return struct.pack(">HH", 4 + len(v), pid) + v

class Peer:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX); self.s.settimeout(45); self.s.connect(path)
        self.rx = b""; self.seq = 0x40; self.peer = 0
    def frame(self):
        while True:
            i = self.rx.find(b"\xff\x5a")
            if i >= 0:
                self.rx = self.rx[i:]
                if len(self.rx) >= 9:
                    n = struct.unpack(">H", self.rx[2:4])[0]
                    if cks(self.rx[:8]) != self.rx[8] or n < 9: self.rx = self.rx[1:]; continue
                    if len(self.rx) >= n:
                        f, self.rx = self.rx[:n], self.rx[n:]; return f
            d = self.s.recv(8192)
            if not d: raise EOFError("accessory closed")
            self.rx += d
    def packet(self, ctl, payload=b"", sess=0):
        total = 9 + len(payload) + (1 if payload else 0)
        h = bytes([0xff, 0x5a, total >> 8, total & 255, ctl, self.seq, self.peer, sess])
        p = h + bytes([cks(h)])
        if payload: p += payload + bytes([cks(payload)])
        self.s.sendall(p)
    def ack(self):
        self.packet(0x40)
    def send(self, msg, body=b""):
        self.seq = (self.seq + 1) & 255
        self.packet(0x40, b"\x40\x40" + struct.pack(">HH", 6 + len(body), msg) + body, 1)
    def recv(self):
        while True:
            f = self.frame(); self.peer = f[5]
            if len(f) <= 9: continue
            self.ack(); p = f[9:-1]
            return struct.unpack(">H", p[4:6])[0], p[6:]
    def expect(self, want):
        got, body = self.recv()
        if got != want: raise SystemExit("FAIL expected 0x%04X got 0x%04X" % (want, got))
        print("ok   received 0x%04X" % want, flush=True)
        return tlvs(body)

p = Peer(sys.argv[1])
syn = p.frame()
if syn[4] != 0x80: raise SystemExit("FAIL no SYN")
p.peer = syn[5]; p.packet(0xC0); print("ok   link up", flush=True)
p.send(0xAA00); t = p.expect(0xAA01)
assert len(t[0][0]) == 908, "certificate came from the wrong source"
p.send(0xAA02, tlv(0, bytes(range(20)))); t = p.expect(0xAA03)
assert len(t[0][0]) == 128
p.send(0xAA05); p.send(0x1D00); t = p.expect(0x1D01)
assert t[6][0] == bytes.fromhex("43015703") and 24 in t and 17 in t
p.send(0x1D02); p.send(0x5702); t = p.expect(0x5703)
ssid = t[1][0]; assert ssid.startswith(b"RCD330-") and t[4][0] == b"\x24"
p.send(0x4300); t = p.expect(0x4301)
w = tlvs(t[1][0]); port = struct.unpack(">I", t[2][0])[0]
assert w[0][0] == ssid and port > 0 and len(t[3][0]) > 1
assert len(t[4][0]) == 65 and all(c in b"0123456789abcdef" for c in t[4][0][:-1]), "public key is not 32 bytes of hex"
print("ok   AirPlay port %d, device id %s" % (port, t[3][0].rstrip(b"\0").decode()))
p.send(0x4E0E); p.expect(0x5703)
print("RESULT PASS")
