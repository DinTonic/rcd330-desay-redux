#!/usr/bin/env python3
"""Android Auto's wireless setup as a phone runs it over RFCOMM channel 8, for the emulator test
(emulator/wcp-test.sh), on wcpd's test socket (WCP_TEST_AA_SOCKET). usage: fake_android.py SOCKET_PATH [--hold SECS]

--hold keeps the link open after the setup, as a phone does during its session, until the car closes it (printed as
"closed by the car") or SECS pass.

Frames are [u16 body length][u16 id][protobuf]: the car sends WifiStartRequest (1), the phone asks with
WifiInfoRequest (2), the car answers WifiInfoResponse (3), the phone reports WifiStartResponse (7) and
WifiConnectStatus (6) and pings (8, echoed as 9)."""
import socket, struct, sys

def varint(b, i):
    v = s = 0
    while True:
        x = b[i]; i += 1; v |= (x & 0x7f) << s; s += 7
        if not x & 0x80: return v, i
def fields(b):
    out, i = {}, 0
    while i < len(b):
        k, i = varint(b, i)
        if k & 7 == 0: v, i = varint(b, i)
        elif k & 7 == 2: n, i = varint(b, i); v = b[i:i + n]; i += n
        else: raise SystemExit("FAIL wire type %d" % (k & 7))
        out[k >> 3] = v
    return out
def enc(num, v):
    def vi(x):
        o = b""
        while True:
            if x < 0x80: return o + bytes([x])
            o += bytes([x & 0x7f | 0x80]); x >>= 7
    if isinstance(v, int): return vi(num << 3) + vi(v)
    return vi(num << 3 | 2) + vi(len(v)) + v
def ok(m): print("ok   " + m, flush=True)

hold = int(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[2] == "--hold" else 0
s = socket.socket(socket.AF_UNIX); s.settimeout(20); s.connect(sys.argv[1])
rx = b""
def frame():
    global rx
    while True:
        if len(rx) >= 4:
            n, mid = struct.unpack(">HH", rx[:4])
            if len(rx) >= 4 + n:
                body, rx = rx[4:4 + n], rx[4 + n:]
                return mid, body
        d = s.recv(4096)
        if not d: raise SystemExit("FAIL the car closed the link")
        rx += d
def send(mid, body=b""): s.sendall(struct.pack(">HH", len(body), mid) + body)

mid, body = frame()
if mid != 1: raise SystemExit("FAIL expected WifiStartRequest (1), got %d" % mid)
f = fields(body)
if f.get(1) != b"192.168.43.1" or f.get(2) != 5288: raise SystemExit("FAIL endpoint %r" % f)
ok("WifiStartRequest: 192.168.43.1:5288")
send(2)
mid, body = frame()
if mid != 3: raise SystemExit("FAIL expected WifiInfoResponse (3), got %d" % mid)
f = fields(body)
if not f.get(1, b"").startswith(b"RCD330-") or len(f.get(2, b"")) < 8: raise SystemExit("FAIL network %r" % f)
if f.get(4) != 8 or f.get(5) != 0: raise SystemExit("FAIL security %r / type %r" % (f.get(4), f.get(5)))
if len(f.get(3, b"")) != 17: raise SystemExit("FAIL BSSID %r" % f.get(3))
ok("WifiInfoResponse: network %s, BSSID %s, WPA2 personal" % (f[1].decode(), f[3].decode()))
send(7, enc(1, b"192.168.43.1") + enc(2, 5288) + enc(3, 0))
send(8, enc(1, 1234567))
mid, body = frame()
if mid != 9 or fields(body).get(1) != 1234567: raise SystemExit("FAIL ping answer %d %r" % (mid, body))
ok("ping echoed")
send(6, enc(1, 0))
if hold:
    s.settimeout(hold)
    try:
        while s.recv(4096): pass
        ok("closed by the car")
    except socket.timeout:
        raise SystemExit("FAIL the car kept the link for %d s" % hold)
s.close()
print("RESULT PASS")
