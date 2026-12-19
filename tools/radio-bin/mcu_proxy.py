#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""mcu_proxy.py: stand between the radio's SoC and an MCU (simulated), log every frame, inject or answer some.

The harness for working on the radio MCU without a radio MCU. The emulated SoC (vw-rcd330-desay-b-version-qemu,
or the Docker emulator) reaches its MCU through /dev/mcu_spi, which the emulator's shim turns into TCP: one
connection per program, each packet sent as a 16-bit big-endian length plus the frame. This proxy takes those
connections, opens one to the real simulator (mcu-sim.py behind its bridge) per connection, and passes frames
both ways, so:
  - every SoC<->MCU frame is decoded and logged (command id, payload, which program);
  - frames can be injected as if from the MCU (CAN-derived data, RDS, keys, coding) from a control socket;
  - plug-ins can answer frames themselves instead of the simulator: update_sink answers the radio.bin update
    stream (0x54xx) and keeps the image the SoC would have flashed, for radio_bin.py and boot_emu.py.

Frame (both directions, SVPRmtAdapter::SendCommand): [cmd_hi & 7, cmd_hi, cmd_lo, n + 1, 0, data[n]].
devicemgr routes MCU->SoC frames to services by 1 << (cmd_hi >> 3).

usage: mcu_proxy.py [--listen 127.0.0.1:7101] [--upstream 127.0.0.1:7121] [--log FILE] [--ctl 127.0.0.1:7131]
                    [--names FILE.csv] [--plugin update_sink] [--plugin bridge_sim]
--names: a CSV with "id" (hex) and "meaning" columns, to name the commands in the log (optional).
Control socket (one command per line, e.g. with nc):
  inject 73c6 00 0c 22 00     send an MCU->SoC frame (id, then payload bytes in hex) to every SoC connection
  quiet 7342                  stop logging an id (noisy periodic ones); "loud 7342" undoes it
  stats                       frames per id so far
"""
import argparse
import csv
import os
import socket
import sys
import threading
import time
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))


def frame(cmd, payload=b""):
    hi, lo = cmd >> 8, cmd & 0xFF
    return bytes([hi & 7, hi, lo, len(payload) + 1, 0]) + payload


def parse(data):
    """(cmd, payload) or None for something that is not a frame."""
    if len(data) < 5 or data[0] != data[1] & 7:
        return None
    cmd = data[1] << 8 | data[2]
    n = data[3] - 1
    return cmd, data[5:5 + max(n, 0)]


def read_full(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise OSError("closed")
        buf += chunk
    return buf


def recv_packet(sock):
    n = int.from_bytes(read_full(sock, 2), "big")
    return read_full(sock, n)


def send_packet(sock, data, lock):
    with lock:
        sock.sendall(len(data).to_bytes(2, "big") + data)


class Proxy:
    def __init__(self, a):
        self.a = a
        self.names = {}
        if a.names and os.path.exists(a.names):
            for row in csv.DictReader(open(a.names)):
                try:
                    self.names[int(row["id"], 16)] = row.get("meaning", "")[:60]
                except (ValueError, KeyError):
                    pass
        self.log = open(a.log, "a", buffering=1) if a.log else sys.stdout
        self.quiet = set()
        self.stats = Counter()
        self.conns = []          # (soc_sock, soc_lock, id)
        self.lock = threading.Lock()
        self.plugins = []
        self.t0 = time.time()
        for name in a.plugin or []:
            mod = __import__(name)
            self.plugins.append(mod.Plugin(self))

    def note(self, conn_id, direction, data, tag=""):
        p = parse(data)
        if p is None:
            self.log.write("%9.3f c%-2d %s raw %s %s\n" % (time.time() - self.t0, conn_id, direction, data.hex(), tag))
            return
        cmd, payload = p
        self.stats[(direction, cmd)] += 1
        if cmd in self.quiet:
            return
        self.log.write("%9.3f c%-2d %s %04x [%3d] %-48s %s%s\n" % (
            time.time() - self.t0, conn_id, direction, cmd, len(payload), payload[:24].hex(" "),
            self.names.get(cmd, ""), " " + tag if tag else ""))

    def to_soc(self, data, only=None):
        """Send a frame to the SoC side (all connections, or one)."""
        with self.lock:
            targets = [c for c in self.conns if only is None or c[2] == only]
        for sock, lock, cid in targets:
            try:
                send_packet(sock, data, lock)
                self.note(cid, "M>S", data, "(proxy)")
            except OSError:
                pass

    def serve(self, soc):
        up = socket.create_connection(self.a.upstream)
        soc_lock, up_lock = threading.Lock(), threading.Lock()
        with self.lock:
            cid = len(self.conns) + 1
            self.conns.append((soc, soc_lock, cid))
        self.log.write("%9.3f c%-2d connected\n" % (time.time() - self.t0, cid))

        def soc_to_mcu():
            try:
                while True:
                    data = recv_packet(soc)
                    p = parse(data)
                    handled = False
                    for pl in self.plugins:
                        if p and pl.from_soc(cid, p[0], p[1], data):
                            handled = True
                    self.note(cid, "S>M", data, "(answered by proxy)" if handled else "")
                    if not handled:
                        send_packet(up, data, up_lock)
            except OSError:
                pass
            finally:
                for s in (soc, up):
                    try:
                        s.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass

        def mcu_to_soc():
            try:
                while True:
                    data = recv_packet(up)
                    p = parse(data)
                    drop = any(pl.from_mcu(cid, p[0], p[1], data) for pl in self.plugins) if p else False
                    self.note(cid, "M>S", data, "(dropped)" if drop else "")
                    if not drop:
                        send_packet(soc, data, soc_lock)
            except OSError:
                pass

        threading.Thread(target=mcu_to_soc, daemon=True).start()
        soc_to_mcu()
        with self.lock:
            self.conns = [c for c in self.conns if c[2] != cid]
        self.log.write("%9.3f c%-2d closed\n" % (time.time() - self.t0, cid))

    def control(self, conn):
        f = conn.makefile("rw", buffering=1)
        for line in f:
            w = line.split()
            if not w:
                continue
            try:
                if w[0] == "inject":
                    self.to_soc(frame(int(w[1], 16), bytes(int(x, 16) for x in w[2:])))
                    f.write("ok\n")
                elif w[0] in ("quiet", "loud"):
                    (self.quiet.add if w[0] == "quiet" else self.quiet.discard)(int(w[1], 16))
                    f.write("ok\n")
                elif w[0] == "stats":
                    for (d, cmd), n in sorted(self.stats.items()):
                        f.write("%s %04x %d %s\n" % (d, cmd, n, self.names.get(cmd, "")))
                    f.write("ok\n")
                else:
                    handled = any(pl.control(w, f) for pl in self.plugins)
                    f.write("ok\n" if handled else "unknown command\n")
            except (ValueError, IndexError) as e:
                f.write("error: %s\n" % e)

    def run(self):
        def listener(addr, handler):
            s = socket.socket()
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind(addr)
            s.listen(16)
            while True:
                c, _ = s.accept()
                threading.Thread(target=handler, args=(c,), daemon=True).start()
        threading.Thread(target=listener, args=(self.a.ctl, self.control), daemon=True).start()
        self.log.write("mcu_proxy: SoC side %s:%d, MCU side %s:%d, control %s:%d\n" % (self.a.listen + self.a.upstream + self.a.ctl))
        listener(self.a.listen, self.serve)


def hostport(s):
    h, p = s.rsplit(":", 1)
    return h, int(p)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--listen", type=hostport, default=("127.0.0.1", 7101))
    ap.add_argument("--upstream", type=hostport, default=("127.0.0.1", 7121))
    ap.add_argument("--ctl", type=hostport, default=("127.0.0.1", 7131))
    ap.add_argument("--log")
    ap.add_argument("--names")
    ap.add_argument("--plugin", action="append")
    a = ap.parse_args()
    sys.path.insert(0, HERE)
    Proxy(a).run()
