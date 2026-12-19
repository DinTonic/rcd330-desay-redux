#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""AudioSD (BAP LSG 0x31): the radio's audio display in the instrument cluster, and the SoC command that feeds it.

The stock PQ MCU (SW0317) is AudioSD's server on CAN 0x66C. What it shows comes from SoC->MCU command 0x72DF,
which the stock Bluetooth app sends for phone calls. Payload, 99 bytes (MCU 0x430a24):

    [0..48)   text 1, zero-padded         -> CurrentStationInfo infotext_1
    [48..96)  text 2, zero-padded         -> CurrentStationInfo infotext_2
    [96]      length of text 1 (<= 48)
    [97]      length of text 2 (<= 48)
    [98]      mode: 0 = no source, 1 = incoming call, 2..5 = phone (see MODES). 4 is unused by stock (the
              Bluetooth app never sends it); audiosd_patch.py gives it a player source

The MCU then publishes (0x43e9f0): FSG_OperationState (fct 15), ActiveSource (fct 16), CurrentStationInfo
(fct 21 = [len1, text1, len2, text2, len3 = 0, switches = 0, fsgHandle u16 = 0]).
Function names and layouts are the MIB2 PQ catalogue's (de.vw.mib.bap.mqbpq.generated.audiosd); the
descriptor sizes in the MCU (49 per text, 150 for fct 21) match it.

Pure Python. `python3 -I audiosd.py "Artist" "Title" [mode]` prints the SoC frame for devicemgr.
"""
import struct
import sys

LSG = 0x31
CMD = 0x72DF
TEXT_MAX = 48
FCT_OPSTATE, FCT_SOURCE, FCT_SOURCE_NAME, FCT_STATION_INFO = 15, 16, 17, 21
# mode -> (FSG_OperationState, ActiveSource.audioSource) as 0x43e9f0 publishes them: 0x11 PHONE,
# 0x12 PHONE_INCOMING_CALL (MIB2 PQ's ActiveSource_Status list)
MODES = {0: (1, 0x00), 1: (0, 0x12), 2: (0, 0x11), 3: (0, 0x11), 4: (0, 0x11), 5: (0, 0x11)}
# the same with audiosd_patch.py (its default source)
PATCHED_MODES = {**MODES, 4: (0, 0x10)}
OFF, INCOMING_CALL, PHONE, TRACK = 0, 1, 2, 4


def fit(text, limit=TEXT_MAX):
    """UTF-8 bytes of `text`, cut to `limit` bytes on a character boundary, control characters as spaces
    (trimmed before and after the cut, so a cut leaves no space at the end)."""
    clean = "".join(" " if ord(c) < 0x20 or 0x7F <= ord(c) < 0xA0 else c for c in text).strip()
    out = b""
    for c in clean:
        b = c.encode("utf-8")
        if len(out) + len(b) > limit:
            break
        out += b
    return out.rstrip(b" ")


def payload(text1, text2, mode=PHONE):
    """The 99-byte 0x72DF payload. texts are str (encoded with fit) or bytes (used as given, cut to 48)."""
    t1 = fit(text1) if isinstance(text1, str) else bytes(text1)[:TEXT_MAX]
    t2 = fit(text2) if isinstance(text2, str) else bytes(text2)[:TEXT_MAX]
    return t1.ljust(TEXT_MAX, b"\0") + t2.ljust(TEXT_MAX, b"\0") + bytes([len(t1), len(t2), mode & 0xFF])


def rmt_frame(data, cmd=CMD):
    """The frame SVPRmtAdapter::SendCommand builds and devicemgr's SendMessage writes to /dev/mcu_spi."""
    return bytes([(cmd >> 8) & 7, cmd >> 8, cmd & 0xFF, len(data) + 1, 0]) + bytes(data)


def bap_string(body, i):
    """(bytes, next index) of a BAP string at body[i]: one length byte, then the bytes."""
    n = body[i]
    return bytes(body[i + 1:i + 1 + n]), i + 1 + n


def decode_station_info(body):
    """CurrentStationInfo status body -> dict(texts=[t1, t2, t3], switches, handle)."""
    texts, i = [], 0
    for _ in range(3):
        t, i = bap_string(body, i)
        texts.append(t)
    switches = body[i] if i < len(body) else None
    handle = struct.unpack_from(">H", body, i + 1)[0] if i + 3 <= len(body) else None
    return {"texts": texts, "switches": switches, "handle": handle}


class ClusterView:
    """What a cluster would show from AudioSD statuses on 0x66C: feed it reassembled BAP messages."""

    def __init__(self):
        self.opstate = self.source = None
        self.texts = None
        self.updates = 0

    def feed(self, msg):
        op, lsg, fct, body = msg
        if lsg != LSG or op not in (3, 4):     # HeartbeatStatus or Status
            return
        if fct == FCT_OPSTATE and body:
            self.opstate = body[0]
        elif fct == FCT_SOURCE and body:
            self.source = body[0]
        elif fct == FCT_STATION_INFO:
            self.texts = decode_station_info(body)["texts"]
            self.updates += 1

    def lines(self):
        return [t.decode("utf-8", "replace") for t in (self.texts or [])]


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    p = payload(sys.argv[1], sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else TRACK)
    print(rmt_frame(p).hex(" "))
