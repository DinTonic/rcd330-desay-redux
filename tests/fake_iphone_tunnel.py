#!/usr/bin/env python3
"""The iAP2 session inside AirPlay, for the emulator test (emulator/wcp-test.sh), with the cluster listening.

Stands in for three parties around a real wcpd:
- libwcp-carplay's control socket: answers the Apple chip's requests and says the AirPlay server wants iAP over
  Wi-Fi ("event iap 1"), then that it is over ("event iap 0");
- the iPhone, on the two FIFOs the stock AirPlay server would use;
- the car's cluster program, on CLUSTER_SOCK under SYSROOT (default /tmp/run/wcp/cluster.sock, wcp-car's; the
  add-on's is /tmp/run/aa/cpnav.sock; docs/how-it-works.md, "The car's cluster"). CLUSTER_SOCK empty: none here, for
  a run where wcp-car itself listens; the test then reads car.log.

usage: fake_iphone_tunnel.py SYSROOT LOG WCPD_COMMAND...  (the command runs wcpd once the fake socket is up; its
output goes to LOG)
"""
import os, select, socket, struct, subprocess, sys, threading, time

S = sys.argv[1]
CTL = S + "/tmp/run/wcp/carplay.sock"
TO_IAP, FROM_IAP = S + "/storage/data/pipe_wifiToiap", S + "/storage/data/pipe_iapTowifi"
CLUSTER_SOCK = os.environ.get("CLUSTER_SOCK", "/tmp/run/wcp/cluster.sock")
CLUSTER = S + CLUSTER_SOCK if CLUSTER_SOCK else None
LINK = 64

def cks(b): return (-sum(b)) & 0xff
def tlvs(b):
    out = {}
    while len(b) >= 4:
        n, pid = struct.unpack(">HH", b[:4])
        if n < 4 or n > len(b): raise ValueError("bad TLV")
        out.setdefault(pid, []).append(b[4:n]); b = b[n:]
    return out
def tlv(pid, v=b""): return struct.pack(">HH", 4 + len(v), pid) + v
def ids(b): return [struct.unpack(">H", b[i:i + 2])[0] for i in range(0, len(b), 2)]
def ok(m): print("ok   " + m, flush=True)
def fail(m): raise SystemExit("FAIL " + m)

class Peer:
    """The iPhone's end of the link, on the FIFOs (wcpd reads TO_IAP and writes FROM_IAP)."""
    def __init__(self):
        self.w = os.open(TO_IAP, os.O_RDWR); self.r = os.open(FROM_IAP, os.O_RDWR)
        self.rx = b""; self.seq = 0x40; self.peer = 0
    def read(self, timeout=30):
        end = time.time() + timeout
        while time.time() < end:
            if select.select([self.r], [], [], 0.5)[0]:
                return os.read(self.r, 8192)
        fail("nothing from wcpd for %d s" % timeout)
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
            self.rx += self.read()
    def packet(self, ctl, payload=b"", sess=0):
        total = 9 + len(payload) + (1 if payload else 0)
        h = bytes([0xff, 0x5a, total >> 8, total & 255, ctl, self.seq, self.peer, sess])
        p = h + bytes([cks(h)])
        if payload: p += payload + bytes([cks(payload)])
        os.write(self.w, p)
        time.sleep(0.05)  # the stock bridge hands over one AirPlay message per write
    def send(self, msg, body=b""):
        self.seq = (self.seq + 1) & 255
        self.packet(0x40, b"\x40\x40" + struct.pack(">HH", 6 + len(body), msg) + body, 1)
    def recv(self):
        while True:
            f = self.frame(); self.peer = f[5]
            if len(f) <= 9: continue
            self.packet(0x40); p = f[9:-1]
            return struct.unpack(">H", p[4:6])[0], p[6:]
    def expect(self, want):
        got, body = self.recv()
        if got != want: fail("expected 0x%04X got 0x%04X" % (want, got))
        ok("received 0x%04X" % want)
        return body

class Control:
    """libwcp-carplay's side of /tmp/run/wcp/carplay.sock."""
    def __init__(self):
        if os.path.exists(CTL): os.unlink(CTL)  # an earlier run's, in the same test
        self.l = socket.socket(socket.AF_UNIX); self.l.bind(CTL); self.l.listen(1); self.c = None
    def serve(self):
        self.c, _ = self.l.accept()
        f = self.c.makefile("rb")
        for line in f:
            cmd = line.decode().strip().split(" ")[0]
            reply = {"mfi-cert": "ok " + "ce" * 908, "mfi-sign": "ok " + "51" * 128}.get(cmd, "ok")
            self.c.sendall((reply + "\n").encode())
    def event(self, on):
        self.c.sendall(b"event iap %d\n" % on)

cluster = None
if CLUSTER:
    cluster = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    os.makedirs(os.path.dirname(CLUSTER), exist_ok=True)
    if os.path.exists(CLUSTER): os.unlink(CLUSTER)
    cluster.bind(CLUSTER); cluster.settimeout(20)
def datagram():
    try: return cluster.recv(4096)
    except socket.timeout: fail("no datagram on %s" % CLUSTER_SOCK)

ctl = Control()
threading.Thread(target=ctl.serve, daemon=True).start()
log = open(sys.argv[2], "ab")
wcpd = subprocess.Popen(sys.argv[3:], stdout=log, stderr=subprocess.STDOUT)
for _ in range(100):
    if ctl.c: break
    time.sleep(0.2)
else: fail("wcpd never connected to the control socket")
ok("wcpd connected to the control socket")
p = Peer()
ctl.event(1)
syn = p.frame()
if syn[4] != 0x80: fail("no SYN in the tunnel")
p.peer = syn[5]; p.packet(0xC0); ok("tunnel link up")
p.send(0xAA00); p.expect(0xAA01)
p.send(0xAA02, tlv(0, bytes(range(20)))); p.expect(0xAA03)
p.send(0xAA05); p.send(0x1D00)
t = tlvs(p.expect(0x1D01))
if 30 not in t: fail("no RouteGuidanceDisplayComponent (30) in the tunnel's identification")
if ids(t[6][0])[-4:] != [0x5200, 0x5203, 0x5000, 0x5002]: fail("messages sent: %s" % ids(t[6][0]))
if ids(t[7][0])[-4:] != [0x5201, 0x5202, 0x5204, 0x5001]: fail("messages received: %s" % ids(t[7][0]))
ok("identification declares route guidance and now playing")
p.send(0x1D02)
if p.expect(0x5200) != bytes.fromhex("00060000002c00040001000400020004000300040004"): fail("0x5200 body")
if p.expect(0x5000) != bytes.fromhex("0014" "0000" "00040000" "00040001" "00040006" "0004000c" "000c" "0001" "00040000" "00040007"):
    fail("0x5000 body")
if cluster:
    for kind in (2, 4, 6):
        d = datagram()
        if d != bytes([kind, LINK]): fail("datagram %s, expected kind %d" % (d.hex(), kind))
    ok("cluster told: identified (2), route guidance asked (4), now playing asked (6)")
rg = tlv(1, b"\x01") + tlv(7, struct.pack(">I", 12300))              # RouteGuidanceUpdate: state 1, 12300 m
np = tlv(0, tlv(1, b"Song\0"))                                       # NowPlayingUpdate: title "Song"
for msg, body in ((0x5201, rg), (0x5001, np)):
    p.send(msg, body)
    if not cluster: time.sleep(0.5); continue
    d = datagram()
    if d != bytes([1, LINK]) + struct.pack(">HH", 6 + len(body), msg) + body: fail("datagram for 0x%04X: %s" % (msg, d.hex()))
    ok("0x%04X passed to the cluster unchanged" % msg)
ctl.event(0)
if cluster:
    if datagram() != bytes([3, LINK]): fail("no link down after the session")
    ok("link down after the session")
else:
    time.sleep(1)
ctl.c.shutdown(socket.SHUT_RDWR)  # close() alone leaves the serving thread's reader holding it open
wcpd.wait(timeout=20)
ok("wcpd exits with the control socket gone, as with carplayservice")
print("RESULT PASS")
