# SPDX-License-Identifier: GPL-3.0-or-later
"""mcu_periph.py: small models of the SAM V70 peripherals the radio MCU's app needs to get going.

Each model covers some address ranges, and answers reads (return a value, or None to leave RAM alone), sees
writes, and is ticked once per emulated millisecond. They are just enough for the firmware's own drivers;
nothing is modelled to the datasheet's full detail. Used by mcu_emu.py.
"""
import struct

MCK = 150_000                       # master clock, kHz (the app's PLL setting is not modelled)


class Model:
    ranges = ()

    def covers(self, a):
        return any(lo <= a < hi for lo, hi in self.ranges)

    def read(self, mcu, a):
        return None

    def write(self, mcu, a, size, v):
        pass

    def tick(self, mcu):
        pass


class Timers(Model):
    """TC0-TC3, three 16-bit channels each: a counter that runs with time, RC compare, interrupts."""
    BLOCKS = {0x4000C000: 23, 0x40010000: 26, 0x40014000: 47, 0x40054000: 50}   # IRQ of channel 0

    def __init__(self):
        self.ranges = [(b, b + 0xC0) for b in self.BLOCKS]
        self.ch = {}

    def chan(self, a):
        for b, irq in self.BLOCKS.items():
            if b <= a < b + 0xC0:
                n = (a - b) // 0x40
                key = (b, n)
                if key not in self.ch:
                    self.ch[key] = {"en": False, "cv": 0, "cmr": 0, "rc": 0, "sr": 0, "imr": 0, "irq": irq + n, "acc": 0}
                return self.ch[key], (a - b) % 0x40
        return None, None

    def cpm(self, c):
        sel = c["cmr"] & 7
        return {0: MCK // 2, 1: MCK // 8, 2: MCK // 32, 3: MCK // 128}.get(sel, 33)

    def read(self, mcu, a):
        c, r = self.chan(a)
        if r == 0x10:
            if c["en"]:
                self.advance(mcu, c, max(1, self.cpm(c) // 200))
            return c["cv"]
        if r == 0x20:
            v = c["sr"] | (0x10000 if c["en"] else 0)
            c["sr"] = 0
            return v
        if r == 0x2C:
            return c["imr"]
        return None

    def write(self, mcu, a, size, v):
        c, r = self.chan(a)
        if r == 0x00:
            if v & 1: c["en"] = True
            if v & 2: c["en"] = False
            if v & 4: c["cv"] = 0
        elif r == 0x04: c["cmr"] = v
        elif r == 0x1C: c["rc"] = v & 0xFFFF
        elif r == 0x24: c["imr"] |= v
        elif r == 0x28: c["imr"] &= ~v

    def advance(self, mcu, c, n):
        wave_rc = (c["cmr"] >> 15) & 1 and ((c["cmr"] >> 13) & 3) == 2 and c["rc"]
        top = c["rc"] if wave_rc else 0x10000
        c["cv"] += n
        if c["cv"] >= top:
            c["cv"] %= top
            c["sr"] |= 0x10 if wave_rc else 0x1          # CPCS, or COVFS
            if c["imr"] & c["sr"]:
                mcu.pend_irq(c["irq"])

    def tick(self, mcu):
        for c in self.ch.values():
            if c["en"]:
                self.advance(mcu, c, self.cpm(c))


class Uarts(Model):
    """UART0-4 and USART0-2: always ready to send, text captured line by line, TX-ready interrupts."""
    PORTS = {0x400E0800: ("UART0", 7), 0x400E0A00: ("UART1", 8), 0x400E1A00: ("UART2", 44),
             0x400E1C00: ("UART3", 45), 0x400E1E00: ("UART4", 46), 0x40024000: ("USART0", 13),
             0x40028000: ("USART1", 14), 0x4002C000: ("USART2", 15)}

    def __init__(self):
        self.ranges = [(b, b + 0x100) for b in self.PORTS]
        self.imr = {b: 0 for b in self.PORTS}
        self.buf = {b: bytearray() for b in self.PORTS}
        self.lines = []

    def port(self, a):
        for b in self.PORTS:
            if b <= a < b + 0x100:
                return b, a - b
        return None, None

    SR = 0x2 | 0x200                    # TXRDY, TXEMPTY

    def read(self, mcu, a):
        b, r = self.port(a)
        if r == 0x14:
            return self.SR
        if r == 0x10:
            return self.imr[b]
        return None

    def write(self, mcu, a, size, v):
        b, r = self.port(a)
        if r == 0x08:
            self.imr[b] |= v
            self.irq(mcu, b)
        elif r == 0x0C:
            self.imr[b] &= ~v
        elif r == 0x1C:
            ch = v & 0xFF
            if ch == 0x0A:
                line = self.buf[b].decode("latin-1").rstrip("\r")
                self.lines.append((mcu.ms, self.PORTS[b][0], line))
                mcu.log("%s: %s" % (self.PORTS[b][0], line), quiet=True)
                self.buf[b].clear()
            else:
                self.buf[b].append(ch)
            self.irq(mcu, b)

    def irq(self, mcu, b):
        if self.imr[b] & self.SR:
            mcu.pend_irq(self.PORTS[b][1])

    def tick(self, mcu):
        for b in self.PORTS:
            self.irq(mcu, b)


class Pio(Model):
    """PIOA-E: outputs latched from SODR/CODR, inputs set by the harness, edge interrupts on inputs."""
    PORTS = {0x400E0E00: ("A", 10), 0x400E1000: ("B", 11), 0x400E1200: ("C", 12), 0x400E1400: ("D", 16), 0x400E1600: ("E", 17)}
    WATCH = {("C", 5): "SoC power (PC5)", ("C", 4): "PC4", ("C", 29): "request line to the SoC (PC29)"}

    def __init__(self, inputs=None):
        self.ranges = [(b, b + 0x200) for b in self.PORTS]
        self.out = {p: 0 for p, _ in self.PORTS.values()}
        self.oe = {p: 0 for p, _ in self.PORTS.values()}
        self.inp = {p: 0 for p, _ in self.PORTS.values()}
        self.imr = {p: 0 for p, _ in self.PORTS.values()}
        self.isr = {p: 0 for p, _ in self.PORTS.values()}
        for (p, n), v in (inputs or {}).items():
            self.inp[p] = (self.inp[p] & ~(1 << n)) | (v << n)
        self.history = []                # (ms, pin, level)

    def port(self, a):
        for b, (p, irq) in self.PORTS.items():
            if b <= a < b + 0x200:
                return p, irq, a - b
        return None, None, None

    def level(self, p):
        return (self.out[p] & self.oe[p]) | (self.inp[p] & ~self.oe[p])

    def read(self, mcu, a):
        p, irq, r = self.port(a)
        if r == 0x3C:
            return self.level(p)
        if r == 0x38:
            return self.out[p]
        if r == 0x18:
            return self.oe[p]
        if r == 0x48:
            return self.imr[p]
        if r == 0x4C:
            v, self.isr[p] = self.isr[p], 0
            return v
        return None

    def write(self, mcu, a, size, v):
        p, irq, r = self.port(a)
        before = self.level(p)
        if r == 0x10: self.oe[p] |= v
        elif r == 0x14: self.oe[p] &= ~v
        elif r == 0x30: self.out[p] |= v
        elif r == 0x34: self.out[p] &= ~v
        elif r == 0x38: self.out[p] = v
        elif r == 0x40: self.imr[p] |= v
        elif r == 0x44: self.imr[p] &= ~v
        self.changed(mcu, p, before)

    def changed(self, mcu, p, before):
        after = self.level(p)
        for (q, n), name in self.WATCH.items():
            if q == p and (before ^ after) >> n & 1:
                self.history.append((mcu.ms, "P%s%d" % (p, n), after >> n & 1))
                mcu.log("%s -> %d" % (name, after >> n & 1))

    def set_input(self, mcu, pin, v):
        """pin like 'C25'. An edge on a pin with its interrupt enabled pends the port's interrupt."""
        p, n = pin[0], int(pin[1:])
        before = self.level(p)
        self.inp[p] = (self.inp[p] & ~(1 << n)) | ((v & 1) << n)
        after = self.level(p)
        if (before ^ after) >> n & 1 and self.imr[p] >> n & 1:
            self.isr[p] |= 1 << n
            mcu.pend_irq(dict((q, i) for q, i in self.PORTS.values())[p])


class Tef668x:
    """The NXP TEF668x ("Lithio") tuner at I2C 0x64, as far as the MCU's RDS path uses it. A command is the bytes
    [module, cmd, index, args...]; a read answers the last command. Module 0x20 (FM):
      0x80 Get_Quality_Status  status: bits 9-0 = the quality time stamp (>= 320: quality valid)
      0x81 Get_Quality_Data    status, level, usn, wam, offset, bandwidth, modulation (u16 BE each)
      0x82 Get_RDS_Status      status: bit 15 = RDS data available
      0x83 Get_RDS_Data        the MCU reads 6 bytes: status, then 32 raw RDS bits, MSB first (its decoder syncs
                               the blocks itself, 0x434f7c)
    Anything else answers zeros. feed_bits() queues the RDS bitstream; served keeps every chunk read."""

    def __init__(self):
        self.last = b""
        self.bits = []
        self.served = []                 # (status, 4 data bytes) per Get_RDS_Data read
        self.writes = []

    def feed_bits(self, bits):
        self.bits.extend(int(b) & 1 for b in bits)

    def write(self, data):
        self.last = bytes(data[:3])
        self.writes.append(bytes(data))

    def respond(self, cmd, n):
        cmd = bytes(cmd[:3]) or self.last
        mod, c = (cmd[0], cmd[1]) if len(cmd) >= 2 else (0, 0)
        out = b""
        if mod == 0x20 and c == 0x80:
            out = bytes([0x01, 0x40, 0x01, 0x00])                      # quality valid; level 256 (25.6 dBuV)
        elif mod == 0x20 and c == 0x81:
            out = bytes([0x01, 0x40, 0x01, 0x00, 0, 20, 0, 10, 0, 0, 0x05, 0xDC, 0, 50])
        elif mod == 0x20 and c == 0x82:
            out = bytes([0x80 if len(self.bits) >= 32 else 0x00, 0x00])
        elif mod == 0x20 and c == 0x83:
            if len(self.bits) >= 32:
                chunk, self.bits = self.bits[:32], self.bits[32:]
                data = bytes(int("".join(map(str, chunk[8 * i:8 * i + 8])), 2) for i in range(4))
                out = bytes([0x80, 0x00]) + data
                self.served.append(out)
            else:
                out = bytes(6)
        return (out + bytes(n))[:n]


class I2c(Model):
    """TWIHS0-2 as masters. Devices: a blank 24Cxx EEPROM at 0x57 (16-bit addresses); more devices can be added to
    `devices` ({address: object with write(bytes) and respond(command, n)}, e.g. Tef668x at 0x64); everything else
    NACKs."""
    PORTS = {0x40018000: ("TWIHS0", 19), 0x4001C000: ("TWIHS1", 20), 0x40060000: ("TWIHS2", 41)}

    def __init__(self, eeprom=None):
        self.ranges = [(b, b + 0x100) for b in self.PORTS]
        self.eeprom = eeprom if eeprom is not None else bytearray(b"\xFF" * 0x10000)   # shared: survives resets
        self.st = {b: {"state": "idle", "mmr": 0, "iadr": 0, "imr": 0, "ptr": 0, "stop": False, "nack": False, "wr": bytearray(),
                       "resp": b"", "rptr": 0} for b in self.PORTS}
        self.transfers = []              # (ms, port, dev, read/write, addr, n)
        self.devices = {}                # address -> device (write(bytes), respond(command, n))

    def port(self, a):
        for b in self.PORTS:
            if b <= a < b + 0x100:
                return b, a - b
        return None, None

    def sr(self, s):
        v = 0x4                                            # TXRDY
        if s["state"] == "idle":
            v |= 0x1                                       # TXCOMP
        if s["state"] == "read":
            v |= 0x2                                       # RXRDY
        if s["nack"]:
            v |= 0x100
        return v

    def read(self, mcu, a):
        b, r = self.port(a)
        s = self.st[b]
        if r == 0x20:
            v = self.sr(s)
            s["nack"] = False
            return v
        if r == 0x2C:
            return s["imr"]
        if r == 0x30 and s["state"] == "read":
            if self.dev(s) in self.devices:
                v = s["resp"][s["rptr"]] if s["rptr"] < len(s["resp"]) else 0
                s["rptr"] += 1
            else:
                v = self.eeprom[s["ptr"] & 0xFFFF]
                s["ptr"] += 1
            if s["stop"]:
                s["state"] = "idle"
            self.irq(mcu, b)
            return v
        return None

    def dev(self, s):
        return (s["mmr"] >> 16) & 0x7F

    def write(self, mcu, a, size, v):
        b, r = self.port(a)
        s = self.st[b]
        if r == 0x04: s["mmr"] = v
        elif r == 0x0C: s["iadr"] = v
        elif r == 0x24: s["imr"] |= v
        elif r == 0x28: s["imr"] &= ~v
        elif r == 0x00:
            if v & 1:                                      # START
                d = self.devices.get(self.dev(s))
                if d is not None and s["state"] == "read" and s["rptr"] > 0:
                    s["stop"] = s["stop"] or bool(v & 2)    # START|STOP during a read (the driver's last byte): stop only
                elif d is not None:
                    if s["mmr"] & 0x1000:                   # MREAD: the command is the internal address, or the last write
                        iasz = (s["mmr"] >> 8) & 3
                        cmd = (s["iadr"] & ((1 << (8 * iasz)) - 1)).to_bytes(iasz, "big") if iasz else b""
                        s["resp"], s["rptr"] = d.respond(cmd, 64), 0
                        s["state"], s["stop"] = "read", bool(v & 2)
                        self.transfers.append((mcu.ms, self.PORTS[b][0], self.dev(s), "read", cmd.hex()))
                elif self.dev(s) != 0x57:
                    s["nack"], s["state"] = True, "idle"
                elif s["mmr"] & 0x1000:                     # MREAD
                    s["state"], s["ptr"], s["stop"] = "read", s["iadr"] if (s["mmr"] >> 8) & 3 else s["ptr"], bool(v & 2)
                    self.transfers.append((mcu.ms, self.PORTS[b][0], self.dev(s), "read", s["ptr"]))
            elif v & 2:                                    # STOP
                if s["state"] == "read":
                    s["stop"] = True
                elif s["state"] == "write":
                    self.commit(mcu, b, s)
        elif r == 0x34:                                    # THR: a write starts on the first byte
            if self.dev(s) in self.devices:
                if s["state"] != "write":
                    s["state"], s["wr"] = "write", bytearray()
                s["wr"].append(v & 0xFF)
            elif self.dev(s) != 0x57:
                s["nack"], s["state"] = True, "idle"
            else:
                if s["state"] != "write":
                    s["state"], s["wr"] = "write", bytearray()
                s["wr"].append(v & 0xFF)
        self.irq(mcu, b)

    def commit(self, mcu, b, s):
        d = self.devices.get(self.dev(s))
        if d is not None:
            iasz = (s["mmr"] >> 8) & 3
            pre = (s["iadr"] & ((1 << (8 * iasz)) - 1)).to_bytes(iasz, "big") if iasz else b""
            d.write(pre + bytes(s["wr"]))
            self.transfers.append((mcu.ms, self.PORTS[b][0], self.dev(s), "write", (pre + bytes(s["wr"]))[:3].hex(), len(s["wr"])))
            s["state"] = "idle"
            return
        iasz = (s["mmr"] >> 8) & 3
        data = bytes(s["wr"])
        if iasz:
            addr = s["iadr"] & ((1 << (8 * iasz)) - 1)
        else:
            addr, data = (data[0] << 8 | data[1]) if len(data) >= 2 else 0, data[2:]
        for i, x in enumerate(data):
            self.eeprom[(addr + i) & 0xFFFF] = x
        s["ptr"] = addr + len(data)
        self.transfers.append((mcu.ms, self.PORTS[b][0], self.dev(s), "write", addr, len(data)))
        s["state"] = "idle"

    def irq(self, mcu, b):
        s = self.st[b]
        if s["imr"] & self.sr(s):
            mcu.pend_irq(self.PORTS[b][1])

    def tick(self, mcu):
        for b in self.PORTS:
            self.irq(mcu, b)




class Xdmac(Model):
    """XDMAC: channel enable/status and interrupts. Transfers are done by whoever drives the peripheral
    (SocLink for SPI1), using the channel's own CSA/CDA/CUBC/CC from RAM."""
    BASE, IRQ = 0x40078000, 58

    def __init__(self):
        self.ranges = [(self.BASE, self.BASE + 0x50 + 24 * 0x40)]
        self.gim, self.gs = 0, 0
        self.cim = [0] * 24
        self.cis = [0] * 24
        self.armed = []                  # (ms, channel, perid)

    def chan(self, a):
        off = a - self.BASE - 0x50
        return (off // 0x40, off % 0x40) if off >= 0 else (None, None)

    def read(self, mcu, a):
        r = a - self.BASE
        if r == 0x14: return self.gim
        if r == 0x18: return sum(1 << n for n in range(24) if self.cis[n] & self.cim[n])
        if r == 0x24: return self.gs
        n, c = self.chan(a)
        if n is None: return None
        if c == 0x08: return self.cim[n]
        if c == 0x0C:
            v, self.cis[n] = self.cis[n], 0
            return v
        return None

    def write(self, mcu, a, size, v):
        r = a - self.BASE
        if r == 0x0C: self.gim |= v
        elif r == 0x10: self.gim &= ~v
        elif r == 0x1C:
            self.gs |= v
            for n in range(24):
                if v >> n & 1:
                    self.armed.append((mcu.ms, n, self.cfg(mcu, n)["perid"]))
        elif r == 0x20: self.gs &= ~v
        else:
            n, c = self.chan(a)
            if n is None: return
            if c == 0x00: self.cim[n] |= v
            elif c == 0x04: self.cim[n] &= ~v

    def cfg(self, mcu, n):
        b = self.BASE + 0x50 + 0x40 * n
        cc = mcu.word(b + 0x28)
        return {"csa": mcu.word(b + 0x10), "cda": mcu.word(b + 0x14), "ubc": mcu.word(b + 0x20) & 0xFFFFFF,
                "cc": cc, "perid": (cc >> 24) & 0x7F, "width": 1 << ((cc >> 11) & 3)}

    def find(self, mcu, perid):
        for n in range(24):
            if self.gs >> n & 1 and self.cfg(mcu, n)["perid"] == perid:
                return n
        return None

    def complete(self, mcu, n):
        self.gs &= ~(1 << n)
        self.cis[n] |= 0x1                                   # BIS: end of block
        if self.cis[n] & self.cim[n] and self.gim >> n & 1:
            mcu.pend_irq(self.IRQ)


class SocLink(Model):
    """The SoC end of the SPI link (McSPI2 master, 500 kHz), at the packet level of the SoC's kernel driver.

    Packets are 8 bytes, full duplex: [id (|0x20 on a frame's first packet), 6 bytes of frame stream, xor].
    Frames: FF A5 5A id len X cmd_hi cmd_lo n+1 00 data xor  (len = n+5, xor over id..data).
    The SoC clocks one packet per millisecond while it has something to send, owes an ACK, or the MCU holds
    the request line (PC29) low. Nothing is clocked while PC25 (link enable) is high.
    """
    TX_PERID, RX_PERID = 3, 4

    def __init__(self, xdmac, pio):
        self.xdmac, self.pio = xdmac, pio
        self.out = []                    # packets queued towards the MCU
        self.seq = 0
        self.rx = bytearray()
        self.received = []               # (ms, cmd, data) frames from the MCU
        self.sent = []                   # (ms, cmd, data)
        self.acks = []                   # (ms, id) ACKs from the MCU
        self.exchanges = 0
        self.on_frame = None             # callback(mcu, cmd, data) for a scripted SoC

    def enabled(self):
        return not (self.pio.level("C") >> 25 & 1)

    def send(self, mcu, cmd, data=b""):
        self.seq = self.seq % 31 + 1
        fid = 0x80 | self.seq
        body = bytes([(cmd >> 8) & 7, cmd >> 8, cmd & 0xFF, len(data) + 1, 0]) + bytes(data)
        frame = bytes([0xFF, 0xA5, 0x5A, fid, len(body)]) + body
        x = 0
        for b in frame[3:]:
            x ^= b
        stream = frame + bytes([x])
        for i in range(0, len(stream), 6):
            chunk = stream[i:i + 6].ljust(6, b"\0")
            p = 0
            for b in chunk:
                p ^= b
            self.out.append(bytes([fid | (0x20 if i == 0 else 0)]) + chunk + bytes([p]))
        self.sent.append((mcu.ms, cmd, bytes(data)))
        mcu.log("SoC>MCU 0x%04x %s" % (cmd, bytes(data).hex(" ")))

    def tick(self, mcu):
        if not self.enabled():
            return
        want = self.out or not (self.pio.level("C") >> 29 & 1)
        if not want:
            return
        rxn = self.xdmac.find(mcu, self.RX_PERID)
        if rxn is None:
            return                       # the MCU has not armed its receive buffer
        txn = self.xdmac.find(mcu, self.TX_PERID)
        mine = self.out.pop(0) if self.out else bytes(8)
        rx = self.xdmac.cfg(mcu, rxn)
        mcu.uc.mem_write(rx["cda"], mine[:rx["ubc"]])
        if txn is not None:
            tx = self.xdmac.cfg(mcu, txn)
            theirs = bytes(mcu.uc.mem_read(tx["csa"], min(tx["ubc"], 8))).ljust(8, b"\0")
            self.xdmac.complete(mcu, txn)
        else:
            theirs = bytes(8)
        self.xdmac.complete(mcu, rxn)
        self.exchanges += 1
        self.take(mcu, theirs)

    def take(self, mcu, p):
        if not any(p) or p == b"\xFF" * 8:
            return
        pid = p[0]
        if not pid & 0x40:                  # not sent as the MCU's own frame: an ACK of one of ours
            self.acks.append((mcu.ms, pid))
            return
        x = 0
        for b in p[1:7]:
            x ^= b
        if x != p[7]:
            mcu.log("MCU>SoC bad packet checksum %s" % p.hex(" "))
            return
        if pid & 0x20:
            self.rx = bytearray()
        self.rx += p[1:7]
        if len(self.rx) >= 5 and self.rx[:3] == b"\xFF\xA5\x5A":
            n = self.rx[4]
            if len(self.rx) >= 6 + n:
                body = bytes(self.rx[5:5 + n])
                cmd = body[1] << 8 | body[2]
                data = body[5:]
                self.received.append((mcu.ms, cmd, data))
                mcu.log("MCU>SoC 0x%04x %s" % (cmd, data.hex(" ")))
                if self.rx[3] & 0x80:
                    self.out.insert(0, bytes([self.rx[3]]) + bytes(7))       # ACK
                self.rx = bytearray()
                if self.on_frame:
                    self.on_frame(mcu, cmd, data)



class Wdt(Model):
    """The watchdog: enabled at reset (WDV 0xFFF = 16 s at SLCK/128), kicked with WDT_CR, set once by WDT_MR.
    scale shortens every period (for tests that want a hang to end quickly); 1.0 is the chip's timing."""
    CR, MR = 0x400E1850, 0x400E1854

    def __init__(self, scale=1.0):
        self.ranges = [(self.CR, self.CR + 0x10)]
        self.scale = scale
        self.mr, self.locked, self.kicked = 0x3FFF2FFF, False, 0

    def period_ms(self):
        return ((self.mr & 0xFFF) + 1) * 1000 / 256 * self.scale

    def write(self, mcu, a, size, v):
        if a == self.CR and (v >> 24) == 0xA5 and v & 1:
            self.kicked = mcu.ms
        elif a == self.MR and not self.locked:
            self.mr, self.locked = v, True
            mcu.log("watchdog %s" % ("disabled" if v & 0x8000 else "set to %.1f s" % (self.period_ms() / 1000)))

    def tick(self, mcu):
        if not (self.mr & 0x8000) and mcu.ms - self.kicked >= self.period_ms():
            mcu.finish("watchdog", "watchdog reset: not kicked for %.1f s (pc 0x%08x)" % (self.period_ms() / 1000, mcu.pc_now()))


class Soc(Model):
    """A scripted SoC: it boots when the MCU powers it (PC5 high), opens the link (PC25 low) open_ms later,
    then sends the script's frames, each `delay` ms after the link opened. Losing power closes the link."""

    def __init__(self, link, pio, script=(), open_ms=200):
        self.link, self.pio, self.script, self.open_ms = link, pio, list(script), open_ms
        self.powered_at, self.opened_at, self.next = None, None, 0
        self.power_ons = []

    def tick(self, mcu):
        on = bool(self.pio.level("C") >> 5 & 1)
        if on and self.powered_at is None:
            self.powered_at, self.opened_at, self.next = mcu.ms, None, 0
            self.power_ons.append(mcu.ms)
        elif not on and self.powered_at is not None:
            self.powered_at = None
            if self.opened_at is not None:
                self.opened_at = None
                self.link.out.clear()
                self.pio.set_input(mcu, "C25", 1)
                mcu.log("SoC lost power: link closed")
        if self.powered_at is not None and self.opened_at is None and mcu.ms >= self.powered_at + self.open_ms:
            self.opened_at = mcu.ms
            self.pio.set_input(mcu, "C25", 0)
            mcu.log("SoC opens the link (PC25 low)")
        while self.opened_at is not None and self.next < len(self.script) and mcu.ms >= self.opened_at + self.script[self.next][0]:
            _, cmd, data = self.script[self.next]
            self.next += 1
            self.link.send(mcu, cmd, data)



class Mcan(Model):
    """MCAN0/1 (Bosch M_CAN in the SAM V70) at the level the app's driver uses it: standard-ID filters,
    RX FIFO0/1 and dedicated RX buffers in message RAM, dedicated TX buffers, IR/IE/ILS/ILE interrupts.
    inject() puts a frame on the bus towards the MCU; every frame the MCU transmits is in .sent and goes to
    on_tx(mcu, ctrl, id, data) when set (a scripted car or cluster)."""
    CTRL = {0x40030000: (0, 35, 36, 0x40088110), 0x40034000: (1, 37, 38, 0x40088114)}

    def __init__(self):
        self.ranges = [(b, b + 0x100) for b in self.CTRL]
        self.st = {b: {"ir": 0, "get0": 0, "put0": 0, "fill0": 0, "get1": 0, "put1": 0, "fill1": 0,
                       "txbto": 0, "txbrp": 0, "ndat": [0, 0], "txbcf": 0} for b in self.CTRL}
        self.sent, self.received, self.dropped = [], [], []
        self.on_tx = None

    def reg(self, a):
        for b in self.CTRL:
            if b <= a < b + 0x100:
                return b, a - b
        return None, None

    def ram(self, mcu, b):
        hi = mcu.word(self.CTRL[b][3]) >> 16
        return (hi or 0x2040) << 16

    def read(self, mcu, a):
        b, r = self.reg(a)
        s = self.st[b]
        if r == 0x50: return s["ir"]
        if r == 0x44: return 0x0F                        # PSR: LEC unchanged, idle, error active
        if r == 0x40: return 0                           # ECR
        if r == 0xA4: return s["fill0"] | s["get0"] << 8 | s["put0"] << 16
        if r == 0xB4: return s["fill1"] | s["get1"] << 8 | s["put1"] << 16
        if r == 0x98: return s["ndat"][0]
        if r == 0x9C: return s["ndat"][1]
        if r == 0xCC: return s["txbrp"]                  # TXBRP: pending until the next millisecond (a frame at 100 kbit/s)
        if r == 0xD0: return 0                           # TXBAR: requests move to TXBRP at once (the driver read-modify-writes it)
        if r == 0xD8: return s["txbto"]
        if r == 0xDC: return s["txbcf"]
        if r == 0xC4: return 0
        return None

    def write(self, mcu, a, size, v):
        b, r = self.reg(a)
        s = self.st[b]
        if r == 0x50: s["ir"] &= ~v
        elif r == 0x98: s["ndat"][0] &= ~v
        elif r == 0x9C: s["ndat"][1] &= ~v
        elif r in (0xA8, 0xB8):
            n = "0" if r == 0xA8 else "1"
            size_ = (mcu.word(b + (0xA0 if n == "0" else 0xB0)) >> 16) & 0x7F or 1
            done = (v - s["get" + n]) % size_ + 1
            s["get" + n] = (v + 1) % size_
            s["fill" + n] = max(0, s["fill" + n] - done)
        elif r == 0xD0: self.transmit(mcu, b, v)
        elif r == 0xD4:
            s["txbcf"] |= v
        elif r == 0x18 and v & 1:                        # CCCR.INIT: the controller restarts
            s.update(get0=0, put0=0, fill0=0, get1=0, put1=0, fill1=0, txbto=0, txbrp=0)
        self.irq(mcu, b)

    def transmit(self, mcu, b, mask):
        s = self.st[b]
        ctrl = self.CTRL[b][0]
        txbc = mcu.word(b + 0xC0)
        base = self.ram(mcu, b) + (txbc & 0xFFFC)
        for i in range(32):
            if not mask >> i & 1:
                continue
            t0, t1 = mcu.word(base + 16 * i), mcu.word(base + 16 * i + 4)
            ext = bool(t0 >> 30 & 1)
            cid = t0 & 0x1FFFFFFF if ext else (t0 >> 18) & 0x7FF
            dlc = (t1 >> 16) & 0xF
            data = bytes(mcu.uc.mem_read(base + 16 * i + 8, 8))[:min(dlc, 8)]
            self.sent.append((mcu.ms, ctrl, cid, data))
            mcu.log("CAN%d TX 0x%03x %s" % (ctrl, cid, data.hex(" ")), quiet=True)
            s["txbrp"] |= 1 << i                          # on the bus; done at the next tick
            s["txbto"] &= ~(1 << i)
            if self.on_tx:
                self.on_tx(mcu, ctrl, cid, data)

    def inject(self, mcu, ctrl, cid, data, ext=False):
        """A frame from the bus. Returns where it went: 'fifo0', 'fifo1', 'buffer N' or 'rejected'."""
        b = next(k for k, v in self.CTRL.items() if v[0] == ctrl)
        s = self.st[b]
        base = self.ram(mcu, b)
        sidfc, gfc = mcu.word(b + 0x84), mcu.word(b + 0x80)
        dest = None
        if not ext:
            for k in range(sidfc >> 16 & 0xFF):
                f = mcu.word(base + (sidfc & 0xFFFC) + 4 * k)
                sft, sfec, id1, id2 = f >> 30, f >> 27 & 7, f >> 16 & 0x7FF, f & 0x7FF
                if sfec == 7:
                    if cid == id1:
                        dest = ("buffer", id2 & 0x3F)
                        break
                    continue
                hit = (sft == 0 and id1 <= cid <= id2) or (sft == 1 and cid in (id1, id2)) or \
                      (sft == 2 and (cid & id2) == (id1 & id2))
                if hit and sfec in (1, 5):
                    dest = ("fifo0", k)
                    break
                if hit and sfec in (2, 6):
                    dest = ("fifo1", k)
                    break
                if hit and sfec == 3:
                    dest = ("rejected", k)
                    break
            if dest is None:
                anfs = gfc >> 4 & 3
                dest = {0: ("fifo0", 0x7F), 1: ("fifo1", 0x7F)}.get(anfs, ("rejected", None))
        else:
            dest = ("rejected", None)                   # extended filters are not modelled
        r0 = (1 << 30 | cid) if ext else cid << 18
        r1 = len(data) << 16
        elem = struct.pack("<II", r0, r1) + bytes(data).ljust(8, b"\0")
        kind = dest[0]
        if kind == "buffer":
            rbsa = mcu.word(b + 0xAC) & 0xFFFC
            mcu.uc.mem_write(base + rbsa + 16 * dest[1], elem)
            s["ndat"][dest[1] // 32] |= 1 << (dest[1] % 32)
            s["ir"] |= 1 << 19                            # DRX
            where = "buffer %d" % dest[1]
        elif kind in ("fifo0", "fifo1"):
            n = kind[-1]
            cfg = mcu.word(b + (0xA0 if n == "0" else 0xB0))
            size_ = cfg >> 16 & 0x7F
            if not size_ or s["fill" + n] >= size_:
                s["ir"] |= 1 << (3 if n == "0" else 7)    # message lost
                self.dropped.append((mcu.ms, ctrl, cid, kind))
                return kind + " full"
            mcu.uc.mem_write(base + (cfg & 0xFFFC) + 16 * s["put" + n], elem)
            s["put" + n] = (s["put" + n] + 1) % size_
            s["fill" + n] += 1
            s["ir"] |= 1 << (0 if n == "0" else 4)        # RF0N / RF1N
            where = kind
        else:
            where = "rejected"
        self.received.append((mcu.ms, ctrl, cid, bytes(data), where))
        mcu.log("CAN%d RX 0x%03x %s -> %s" % (ctrl, cid, bytes(data).hex(" "), where), quiet=True)
        self.irq(mcu, b)
        return where

    def irq(self, mcu, b):
        s = self.st[b]
        live = s["ir"] & mcu.word(b + 0x54)
        if not live:
            return
        ils, ile = mcu.word(b + 0x58), mcu.word(b + 0x5C)
        for line, irq in ((0, self.CTRL[b][1]), (1, self.CTRL[b][2])):
            if ile >> line & 1 and any((live >> i & 1) and ((ils >> i & 1) == line) for i in range(32)):
                mcu.pend_irq(irq)

    def tick(self, mcu):
        for b in self.CTRL:
            s = self.st[b]
            if s["txbrp"]:
                done, s["txbrp"] = s["txbrp"], 0
                s["txbto"] |= done
                if mcu.word(b + 0xE0) & done:
                    s["ir"] |= 1 << 9                     # TC
            self.irq(mcu, b)


class Car(Model):
    """Scripted bus traffic: frames sent towards the MCU at given times, optionally periodic."""

    def __init__(self, mcan, frames=()):
        self.mcan, self.frames = mcan, sorted(frames, key=lambda f: f[0])
        self.i = 0
        self.periodic = []               # (period_ms, next_ms, ctrl, id, data)

    def every(self, period, ctrl, cid, data, start=0):
        self.periodic.append([period, start, ctrl, cid, data])

    def tick(self, mcu):
        while self.i < len(self.frames) and mcu.ms >= self.frames[self.i][0]:
            t, ctrl, cid, data = self.frames[self.i][:4]
            self.i += 1
            self.mcan.inject(mcu, ctrl, cid, data)
        for p in self.periodic:
            if mcu.ms >= p[1]:
                p[1] = mcu.ms + p[0]
                self.mcan.inject(mcu, p[2], p[3], p[4])


def default_models(inputs=None, eeprom=None, script=(), wdt_scale=1.0):
    pio = Pio(inputs)
    x = Xdmac()
    link = SocLink(x, pio)
    can = Mcan()
    return [Timers(), Uarts(), pio, I2c(eeprom), x, link, Soc(link, pio, script), Wdt(wdt_scale), can, Car(can)]
