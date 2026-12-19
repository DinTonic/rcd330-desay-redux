// SPDX-License-Identifier: GPL-3.0-or-later
//
// VW BAP over CAN, the part our servers and clients need: the Rust port of
// tools/radio-bin/bap.py (the reference, and where the test vectors come from).
//
// Header, big-endian in the first two bytes of a message: opcode (3 bits), LSG (6 bits), function
// (6 bits).
//   single frame       [hdr_hi, hdr_lo, data 0..6]                       (bit 7 of byte 0 clear)
//   segmented, start   [0x80 | ch << 4 | len >> 8, len & 0xFF, hdr_hi, hdr_lo, data 0..4]
//   segmented, next    [0xC0 | ch << 4 | seq & 0xF, data 0..7]
// `len` counts the data bytes after the 2-byte header, as the stock radio MCU sends it. Whether a
// function goes segmented is a fixed property of the function (strings, arrays and byte sequences
// always are), not of its length: a receiver drops the wrong form.

#![allow(dead_code)]

pub const SET: u8 = 0;
pub const RESET: u8 = 0;
pub const GET: u8 = 1;
pub const SETGET: u8 = 2;
pub const HEARTBEAT: u8 = 3;
pub const STATUS: u8 = 4;
pub const STATUSACK: u8 = 5;
pub const ACK: u8 = 6;
pub const ERROR: u8 = 7;

pub const FCT_GETALL: u8 = 1;
pub const FCT_BAP_CONFIG: u8 = 2;
pub const FCT_FUNCTION_LIST: u8 = 3;
pub const FCT_HEARTBEAT: u8 = 4;

/// One complete BAP message.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Msg {
    pub op: u8,
    pub lsg: u8,
    pub fct: u8,
    pub data: Vec<u8>,
}

pub fn header(op: u8, lsg: u8, fct: u8) -> [u8; 2] {
    [((op & 7) << 4) | ((lsg >> 2) & 0xF), ((lsg & 3) << 6) | (fct & 0x3F)]
}

pub fn parse_header(b0: u8, b1: u8) -> (u8, u8, u8) {
    ((b0 >> 4) & 7, ((b0 & 0xF) << 2) | (b1 >> 6), b1 & 0x3F)
}

/// One message as CAN payloads. `segmented`: the function's form (true for strings, arrays and byte
/// sequences); a payload of more than 6 bytes goes segmented regardless.
pub fn encode(op: u8, lsg: u8, fct: u8, data: &[u8], channel: u8, segmented: bool) -> Vec<Vec<u8>> {
    let h = header(op, lsg, fct);
    if !segmented && data.len() <= 6 {
        let mut f = h.to_vec();
        f.extend_from_slice(data);
        return vec![f];
    }
    let n = data.len();
    let mut first = vec![0x80 | ((channel & 3) << 4) | ((n >> 8) as u8 & 0xF), n as u8, h[0], h[1]];
    first.extend_from_slice(&data[..n.min(4)]);
    let mut frames = vec![first];
    let (mut rest, mut seq) = (&data[n.min(4)..], 0u8);
    while !rest.is_empty() {
        let k = rest.len().min(7);
        let mut f = vec![0xC0 | ((channel & 3) << 4) | (seq & 0xF)];
        f.extend_from_slice(&rest[..k]);
        frames.push(f);
        rest = &rest[k..];
        seq = seq.wrapping_add(1);
    }
    frames
}

/// Reassembles the messages of one CAN ID (one per BAP channel at a time).
#[derive(Default)]
pub struct Reassembler {
    part: [Option<(usize, Vec<u8>, u8)>; 4], // per channel: bytes needed (header included), so far, next seq
}

impl Reassembler {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn feed(&mut self, p: &[u8]) -> Option<Msg> {
        let b0 = *p.first()?;
        if b0 & 0x80 == 0 {
            if p.len() < 2 {
                return None;
            }
            let (op, lsg, fct) = parse_header(p[0], p[1]);
            return Some(Msg { op, lsg, fct, data: p[2..].to_vec() });
        }
        let ch = ((b0 >> 4) & 3) as usize;
        if b0 & 0x40 == 0 {
            if p.len() < 2 {
                return None;
            }
            let n = (((b0 & 0xF) as usize) << 8) | p[1] as usize;
            self.part[ch] = Some((n + 2, p[2..].to_vec(), 0));
        } else {
            match self.part[ch].as_mut() {
                Some(st) if (b0 & 0xF) == (st.2 & 0xF) => {
                    st.1.extend_from_slice(&p[1..]);
                    st.2 = st.2.wrapping_add(1);
                }
                _ => {
                    self.part[ch] = None;
                    return None;
                }
            }
        }
        let st = self.part[ch].as_ref()?;
        if st.1.len() >= st.0 && st.0 >= 2 {
            let body = st.1[..st.0].to_vec();
            self.part[ch] = None;
            let (op, lsg, fct) = parse_header(body[0], body[1]);
            return Some(Msg { op, lsg, fct, data: body[2..].to_vec() });
        }
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn unhex(s: &str) -> Vec<u8> {
        (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
    }

    // From tools/radio-bin/bap.py (encode): op, lsg, fct, data, segmented, channel, frames.
    type Vector = (u8, u8, u8, &'static str, bool, u8, &'static [&'static str]);
    const VECTORS: &[Vector] = &[
        (4, 0x32, 0x02, "030032000300", false, 0, &["4c82030032000300"]),
        (1, 0x31, 0x01, "", false, 0, &["1c41"]),
        (4, 0x31, 0x15, "000102030405060708090a0b0c0d0e0f1011121314151617", false, 0,
         &["80184c5500010203", "c00405060708090a", "c10b0c0d0e0f1011", "c2121314151617"]),
        (4, 0x32, 0x16, "000003", true, 1, &["90034c96000003"]),
        (0, 0x2b, 0x02, "03002b000301", false, 0, &["0ac203002b000301"]),
    ];

    #[test]
    fn encode_matches_the_python_reference() {
        for (op, lsg, fct, data, seg, ch, want) in VECTORS {
            let got = encode(*op, *lsg, *fct, &unhex(data), *ch, *seg);
            let want: Vec<Vec<u8>> = want.iter().map(|f| unhex(f)).collect();
            assert_eq!(got, want, "op {op} lsg {lsg:#x} fct {fct:#x}");
        }
    }

    #[test]
    fn reassembles_what_encode_makes() {
        for (op, lsg, fct, data, seg, ch, _) in VECTORS {
            let mut r = Reassembler::new();
            let mut out = None;
            for f in encode(*op, *lsg, *fct, &unhex(data), *ch, *seg) {
                out = r.feed(&f).or(out);
            }
            assert_eq!(out, Some(Msg { op: *op, lsg: *lsg, fct: *fct, data: unhex(data) }));
        }
    }

    #[test]
    fn a_frame_out_of_sequence_drops_the_message() {
        let frames = encode(STATUS, 0x31, 0x15, &[7u8; 24], 0, false);
        let mut r = Reassembler::new();
        assert_eq!(r.feed(&frames[0]), None);
        assert_eq!(r.feed(&frames[2]), None); // seq 1 where 0 was due
        assert_eq!(r.feed(&frames[1]), None); // the message is gone
    }

    #[test]
    fn channels_reassemble_independently() {
        let a = encode(STATUS, 0x32, 0x16, &[1u8; 10], 0, true);
        let b = encode(STATUS, 0x32, 0x16, &[2u8; 10], 1, true);
        let mut r = Reassembler::new();
        assert_eq!(r.feed(&a[0]), None);
        assert_eq!(r.feed(&b[0]), None);
        assert_eq!(r.feed(&b[1]).map(|m| m.data), Some(vec![2u8; 10]));
        assert_eq!(r.feed(&a[1]).map(|m| m.data), Some(vec![1u8; 10]));
    }
}
