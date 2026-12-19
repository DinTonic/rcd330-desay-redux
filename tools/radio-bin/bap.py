# SPDX-License-Identifier: GPL-3.0-or-later
"""bap.py: VW BAP over CAN, enough to talk to (and model) BAP servers and clients in the emulator.

Header, big-endian in the first two bytes of a message: opcode (3 bits), LSG (6 bits), function (6 bits).
  single frame        [hdr_hi, hdr_lo, data 0..6]                       (bit 7 of byte 0 clear)
  segmented, start    [0x80 | ch << 4 | len >> 8, len & 0xFF, hdr_hi, hdr_lo, data 0..4]
  segmented, next     [0xC0 | ch << 4 | seq & 0xF, data 0..7]
len is the number of data bytes after the 2-byte header (the header is not counted). That is what the stock
MCU transmits: its 24-byte AudioSD CurrentStationInfo goes out as 80 18 4c 55 ... (test_audiosd.py).
"""

OP = {0: "Set/Reset", 1: "Get", 2: "SetGet", 3: "HeartbeatStatus", 4: "Status", 5: "StatusAck", 6: "Ack", 7: "Error"}
SET, GET, SETGET, HEARTBEAT, STATUS, STATUSACK, ACK, ERROR = range(8)
RESET = 0
FCT = {1: "GetAll", 2: "BAP_Config", 3: "FunctionList", 4: "HeartBeat", 14: "FSG_Setup", 15: "FSG_OperationState"}


def header(op, lsg, fct):
    return bytes([(op & 7) << 4 | (lsg >> 2) & 0xF, (lsg & 3) << 6 | fct & 0x3F])


def parse_header(b0, b1):
    return (b0 >> 4) & 7, (b0 & 0xF) << 2 | b1 >> 6, b1 & 0x3F


def encode(op, lsg, fct, data=b"", channel=0, segmented=None):
    """One BAP message as a list of CAN payloads. Segmentation is a fixed property of each function, not of the
    length: byte sequences, strings and arrays always go segmented, fixed-size values as single frames, and a
    receiver drops the wrong form (MIGINC/BAP_RE, and the RNS 315's TX descriptors). segmented=None decides by length
    (more than 6 bytes), True forces a segmented message even for a short payload."""
    data = bytes(data)
    h = header(op, lsg, fct)
    if not segmented and len(data) <= 6:
        return [h + data]
    n = len(data)
    frames = [bytes([0x80 | (channel & 3) << 4 | (n >> 8) & 0xF, n & 0xFF]) + h + data[:4]]
    rest, seq = data[4:], 0
    while rest:
        frames.append(bytes([0xC0 | (channel & 3) << 4 | seq & 0xF]) + rest[:7])
        rest, seq = rest[7:], seq + 1
    return frames


class Reassembler:
    """Feed CAN payloads of one CAN ID; get (op, lsg, fct, data) for each complete message."""

    def __init__(self):
        self.part = {}                    # channel -> [need, bytes, next seq]

    def feed(self, p):
        p = bytes(p)
        if not p:
            return None
        if not p[0] & 0x80:
            if len(p) < 2:
                return None
            op, lsg, fct = parse_header(p[0], p[1])
            return op, lsg, fct, p[2:]
        ch = (p[0] >> 4) & 3
        if not p[0] & 0x40:
            n = (p[0] & 0xF) << 8 | p[1]
            self.part[ch] = [n + 2, bytearray(p[2:]), 0]     # + the header, which the buffer holds
        else:
            st = self.part.get(ch)
            if st is None or (p[0] & 0xF) != st[2] & 0xF:
                self.part.pop(ch, None)
                return None
            st[1] += p[1:]
            st[2] += 1
        st = self.part[ch]
        if len(st[1]) >= st[0]:
            body = bytes(st[1][:st[0]])
            del self.part[ch]
            op, lsg, fct = parse_header(body[0], body[1])
            return op, lsg, fct, body[2:]
        return None


def describe(op, lsg, fct, data):
    return "%s LSG 0x%02x fct %d%s [%s]" % (OP.get(op, op), lsg, fct, " (%s)" % FCT[fct] if fct in FCT else "", data.hex(" "))
