// SPDX-License-Identifier: GPL-3.0-or-later
//
// RDS, decoded on Linux from the raw bitstream the radio MCU forwards (0x73F4, mcubridge.rs). The
// tuner (NXP TEF668x) hands the MCU 32 demodulated bits per read; the MCU decodes them itself in
// software, and the bridge copies each read unchanged (docs/radio-mcu.md):
//   1. the bits are the data bits, in order, bit 7 of a read's first byte first: the tuner has already
//      undone the differential coding used on air. A car showed it: decoded as they came, the reads
//      gave nine valid blocks in a row (PI C201); with a differential decode, none. A static reading
//      of the MCU's decoder had said otherwise;
//   2. block sync: a 26-bit block is 16 data bits + 10 check bits, and its remainder modulo the RDS
//      generator (x^10+x^8+x^7+x^5+x^4+x^3+1) is its offset word (A, B, C, C', D);
//   3. groups: 0A/0B PS, TA/TP, M/S, AF; 2A/2B RadioText; 4A clock time; 10A PTYN; 3A announces an
//      Open Data Application, RadioText+ (AID 0x4BD7) among them, whose group carries artist and title.
// PI and PTY come with every group. Characters: the EBU set (EN 50067 Annex E), ASCII plus the common
// Latin letters.

#![allow(dead_code)]

const G: u32 = 0x5B9;
const OFF_A: u16 = 0x0FC;
const OFF_B: u16 = 0x198;
const OFF_C: u16 = 0x168;
const OFF_CP: u16 = 0x350;
const OFF_D: u16 = 0x1B4;
const RTPLUS_AID: u16 = 0x4BD7;

/// The 10-bit remainder of a 26-bit word modulo the generator.
fn remainder(w: u32) -> u16 {
    let mut r = w & 0x3FF_FFFF;
    for i in (10..26).rev() {
        if r & (1 << i) != 0 {
            r ^= G << (i - 10);
        }
    }
    (r & 0x3FF) as u16
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Block {
    A,
    B,
    C,
    Cp,
    D,
}

fn block_of(offset: u16) -> Option<Block> {
    match offset {
        OFF_A => Some(Block::A),
        OFF_B => Some(Block::B),
        OFF_C => Some(Block::C),
        OFF_CP => Some(Block::Cp),
        OFF_D => Some(Block::D),
        _ => None,
    }
}

/// EN 50067 Annex E (G0), as far as Latin letters go; unknown codes become '?'.
fn ebu_char(c: u8) -> char {
    match c {
        0x20..=0x7E => match c {
            0x24 => '¤',
            0x5E => '―',
            0x60 => '║',
            0x7E => '¯',
            _ => c as char,
        },
        0x80 => 'á', 0x81 => 'à', 0x82 => 'é', 0x83 => 'è', 0x84 => 'í', 0x85 => 'ì', 0x86 => 'ó', 0x87 => 'ò',
        0x88 => 'ú', 0x89 => 'ù', 0x8A => 'Ñ', 0x8B => 'Ç', 0x8C => 'Ş', 0x8D => 'ß', 0x8E => '¡', 0x8F => 'Ĳ',
        0x90 => 'â', 0x91 => 'ä', 0x92 => 'ê', 0x93 => 'ë', 0x94 => 'î', 0x95 => 'ï', 0x96 => 'ô', 0x97 => 'ö',
        0x98 => 'û', 0x99 => 'ü', 0x9A => 'ñ', 0x9B => 'ç', 0x9C => 'ş', 0x9D => 'ğ', 0x9E => 'ı', 0x9F => 'ĳ',
        0xC0 => 'Á', 0xC1 => 'À', 0xC2 => 'É', 0xC3 => 'È', 0xC4 => 'Í', 0xC5 => 'Ì', 0xC6 => 'Ó', 0xC7 => 'Ò',
        0xC8 => 'Ú', 0xC9 => 'Ù', 0xCA => 'Ř', 0xCB => 'Č', 0xCC => 'Š', 0xCD => 'Ž', 0xCE => 'Ð', 0xCF => 'Ŀ',
        0xD0 => 'Â', 0xD1 => 'Ä', 0xD2 => 'Ê', 0xD3 => 'Ë', 0xD4 => 'Î', 0xD5 => 'Ï', 0xD6 => 'Ô', 0xD7 => 'Ö',
        0xD8 => 'Û', 0xD9 => 'Ü', 0xDA => 'ř', 0xDB => 'č', 0xDC => 'š', 0xDD => 'ž', 0xDE => 'đ', 0xDF => 'ŀ',
        0xE0 => 'Ã', 0xE1 => 'Å', 0xE2 => 'Æ', 0xE3 => 'Œ', 0xE4 => 'ŷ', 0xE5 => 'Ý', 0xE6 => 'Õ', 0xE7 => 'Ø',
        0xF0 => 'ã', 0xF1 => 'å', 0xF2 => 'æ', 0xF3 => 'œ', 0xF4 => 'ŵ', 0xF5 => 'ý', 0xF6 => 'õ', 0xF7 => 'ø',
        _ => '?',
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ClockTime {
    pub mjd: u32,
    pub hour: u8,
    pub minute: u8,
    pub offset_half_hours: i8, // local = UTC + offset
}

impl ClockTime {
    /// (year, month, day) from the Modified Julian Day (EN 50067 Annex G).
    pub fn date(&self) -> (i32, u32, u32) {
        let mjd = self.mjd as f64;
        let y1 = ((mjd - 15078.2) / 365.25).floor();
        let m1 = ((mjd - 14956.1 - (y1 * 365.25).floor()) / 30.6001).floor();
        let d = mjd - 14956.0 - (y1 * 365.25).floor() - (m1 * 30.6001).floor();
        let k = if m1 == 14.0 || m1 == 15.0 { 1.0 } else { 0.0 };
        ((1900.0 + y1 + k) as i32, (m1 - 1.0 - k * 12.0) as u32, d as u32)
    }
}

/// What the station has said so far.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Station {
    pub pi: Option<u16>,
    pub pty: Option<u8>,
    pub tp: bool,
    pub ta: bool,
    pub music: bool,
    pub ps: Option<String>,    // once all four segments came in
    pub rt: Option<String>,    // once the text up to its end (0x0D) or all segments came in
    pub ptyn: Option<String>,
    pub clock: Option<ClockTime>,
    pub af: Vec<u32>,          // kHz
    pub rtplus_title: Option<String>,
    pub rtplus_artist: Option<String>,
}

pub struct Decoder {
    window: u32,     // the last 26 bits
    nbits: u32,      // since the last block boundary (synced) or since start
    synced: bool,
    expect: usize,   // 0 A, 1 B, 2 C/C', 3 D
    bad: u32,        // consecutive bad blocks while synced
    blocks: [Option<u16>; 4],
    ps: [u8; 8],
    ps_have: u8,
    rt: [u8; 64],
    rt_have: u64,
    rt_ab: Option<bool>,
    rt_new: bool, // a new text (A/B flip) is coming in: the old one stays shown until it is whole
    ptyn: [u8; 8],
    ptyn_have: u8,
    rtplus_group: Option<u8>, // (type << 1 | version) of the RT+ group, from 3A
    rtplus_tags: Option<u64>, // the last RT+ group's 35 tag bits
    rtplus_toggle: Option<bool>, // the RT+ item toggle: a flip is a new item
    pi_candidate: Option<(u16, u8)>, // a different PI, and how many groups in a row carried it
    pub station: Station,
    pub groups: u64,
    pub block_errors: u64,
}

impl Default for Decoder {
    fn default() -> Self {
        Decoder {
            window: 0,
            nbits: 0,
            synced: false,
            expect: 0,
            bad: 0,
            blocks: [None; 4],
            ps: [b' '; 8],
            ps_have: 0,
            rt: [b' '; 64],
            rt_have: 0,
            rt_ab: None,
            rt_new: false,
            ptyn: [b' '; 8],
            ptyn_have: 0,
            rtplus_group: None,
            rtplus_tags: None,
            rtplus_toggle: None,
            pi_candidate: None,
            station: Station::default(),
            groups: 0,
            block_errors: 0,
        }
    }
}

impl Decoder {
    pub fn new() -> Self {
        Self::default()
    }

    /// Block-synchronised now.
    pub fn synced(&self) -> bool {
        self.synced
    }

    /// One read as the MCU forwards it: 32 data bits, bit 7 of byte 0 first.
    pub fn feed_read(&mut self, bits: [u8; 4]) {
        for byte in bits {
            for i in (0..8).rev() {
                self.feed_data_bit((byte >> i) & 1);
            }
        }
    }

    fn feed_data_bit(&mut self, d: u8) {
        self.window = ((self.window << 1) | d as u32) & 0x3FF_FFFF;
        self.nbits += 1;
        if !self.synced {
            // (block_of has no side effects: computing it before the count is checked changes nothing)
            if let (true, Some(b)) = (self.nbits >= 26, block_of(remainder(self.window))) {
                self.synced = true;
                self.bad = 0;
                self.blocks = [None; 4];
                self.expect = match b {
                    Block::A => 0,
                    Block::B => 1,
                    Block::C | Block::Cp => 2,
                    Block::D => 3,
                };
                self.take(Some(b));
            }
            return;
        }
        if self.nbits < 26 {
            return;
        }
        let got = block_of(remainder(self.window));
        let ok = matches!((self.expect, got), (0, Some(Block::A)) | (1, Some(Block::B)) | (2, Some(Block::C)) | (2, Some(Block::Cp)) | (3, Some(Block::D)));
        if ok {
            self.bad = 0;
            self.take(got);
        } else {
            self.block_errors += 1;
            self.bad += 1;
            self.take(None);
            if self.bad >= 8 {
                self.synced = false; // look for a block at every bit again
                self.nbits = 0;
            }
        }
    }

    /// The block now in the window (None: a bad one), at position `expect`.
    fn take(&mut self, b: Option<Block>) {
        let data = (self.window >> 10) as u16;
        self.nbits = 0;
        self.blocks[self.expect] = b.map(|_| data);
        if self.expect == 2 && b == Some(Block::Cp) {
            self.blocks[2] = None; // C' carries the PI again, not group data
        }
        self.expect = (self.expect + 1) % 4;
        if self.expect == 0 {
            let g = self.blocks;
            self.blocks = [None; 4];
            self.group(g);
        }
    }

    /// Another station: forget what the last one said (a different PI in two groups in a row, so
    /// one bad block that passes its check word does not wipe the texts).
    fn new_station(&mut self, pi: u16) {
        let (groups, errors) = (self.groups, self.block_errors);
        let keep = (self.window, self.nbits, self.synced, self.expect, self.bad, self.blocks);
        *self = Decoder::default();
        (self.window, self.nbits, self.synced, self.expect, self.bad, self.blocks) = keep;
        (self.groups, self.block_errors) = (groups, errors);
        self.station.pi = Some(pi);
    }

    fn clear_rtplus(&mut self) {
        self.station.rtplus_title = None;
        self.station.rtplus_artist = None;
        self.rtplus_tags = None;
    }

    fn group(&mut self, g: [Option<u16>; 4]) {
        if let Some(a) = g[0] {
            match self.station.pi {
                Some(p) if p != a => {
                    let n = match self.pi_candidate {
                        Some((c, n)) if c == a => n + 1,
                        _ => 1,
                    };
                    if n >= 2 {
                        self.pi_candidate = None;
                        self.new_station(a);
                    } else {
                        self.pi_candidate = Some((a, n));
                        return; // not this group: it may be the bad one
                    }
                }
                _ => {
                    self.pi_candidate = None;
                    self.station.pi = Some(a);
                }
            }
        }
        let Some(b) = g[1] else { return };
        self.groups += 1;
        let gtype = (b >> 12) as u8;
        let version_b = b & 0x0800 != 0;
        self.station.tp = b & 0x0400 != 0;
        self.station.pty = Some(((b >> 5) & 0x1F) as u8);
        match (gtype, version_b) {
            (0, _) => {
                self.station.ta = b & 0x10 != 0;
                self.station.music = b & 0x08 != 0;
                let seg = (b & 3) as usize;
                if let Some(d) = g[3] {
                    self.ps[seg * 2] = (d >> 8) as u8;
                    self.ps[seg * 2 + 1] = d as u8;
                    self.ps_have |= 1 << seg;
                    if self.ps_have == 0xF {
                        self.station.ps = Some(self.ps.iter().map(|&c| ebu_char(c)).collect::<String>().trim_end().to_string());
                    }
                }
                if let (false, Some(c)) = (version_b, g[2]) {
                        for code in [(c >> 8) as u8, c as u8] {
                            if (1..=204).contains(&code) {
                                let khz = 87_500 + code as u32 * 100;
                                if !self.station.af.contains(&khz) {
                                    self.station.af.push(khz);
                                }
                            }
                        }
                    }
            }
            (2, _) => {
                let ab = b & 0x10 != 0;
                if self.rt_ab.is_some_and(|x| x != ab) {
                    // A new text. The old one and its RT+ items stay shown until it is whole, as a car radio does:
                    // cleared at once, the line was blank for about 6 s of every 20 (seen in a car). The old
                    // text's tags go now, so the new text's cannot land on it.
                    self.rt = [b' '; 64];
                    self.rt_have = 0;
                    self.rt_new = true;
                    self.rtplus_tags = None;
                }
                self.rt_ab = Some(ab);
                let seg = (b & 0xF) as usize;
                let (chars, at): (Vec<u8>, usize) = if !version_b {
                    match (g[2], g[3]) {
                        (Some(c), Some(d)) => (vec![(c >> 8) as u8, c as u8, (d >> 8) as u8, d as u8], seg * 4),
                        _ => return,
                    }
                } else {
                    match g[3] {
                        Some(d) => (vec![(d >> 8) as u8, d as u8], seg * 2),
                        None => return,
                    }
                };
                for (i, ch) in chars.iter().enumerate() {
                    self.rt[at + i] = *ch;
                    self.rt_have |= 1 << (at + i);
                }
                let len = if version_b { 32 } else { 64 };
                let end = self.rt[..len].iter().position(|&c| c == 0x0D).unwrap_or(len);
                if (0..end).all(|i| self.rt_have & (1 << i) != 0) {
                    if std::mem::take(&mut self.rt_new) {
                        self.station.rtplus_artist = None; // the old text's items go with it
                        self.station.rtplus_title = None;
                    }
                    self.station.rt = Some(self.rt[..end].iter().map(|&c| ebu_char(c)).collect::<String>().trim_end().to_string());
                    self.rtplus();
                }
            }
            (3, false) => {
                if g[3] == Some(RTPLUS_AID) {
                        self.rtplus_group = Some((b & 0x1F) as u8);
                    }
            }
            (4, false) => {
                if let (Some(c), Some(d)) = (g[2], g[3]) {
                    let mjd = (((b & 3) as u32) << 15) | (c as u32 >> 1);
                    let hour = (((c & 1) << 4) | (d >> 12)) as u8;
                    let minute = ((d >> 6) & 0x3F) as u8;
                    let off = (d & 0x1F) as i8;
                    let offset = if d & 0x20 != 0 { -off } else { off };
                    if hour < 24 && minute < 60 {
                        self.station.clock = Some(ClockTime { mjd, hour, minute, offset_half_hours: offset });
                    }
                }
            }
            (10, false) => {
                let seg = (b & 1) as usize;
                if let (Some(c), Some(d)) = (g[2], g[3]) {
                    for (i, ch) in [(c >> 8) as u8, c as u8, (d >> 8) as u8, d as u8].into_iter().enumerate() {
                        self.ptyn[seg * 4 + i] = ch;
                    }
                    self.ptyn_have |= 1 << seg;
                    if self.ptyn_have == 3 {
                        self.station.ptyn = Some(self.ptyn.iter().map(|&c| ebu_char(c)).collect::<String>().trim_end().to_string());
                    }
                }
            }
            _ => {}
        }
        let ours = self.rtplus_group == Some(gtype << 1 | version_b as u8);
        if let (true, Some(c), Some(d)) = (ours, g[2], g[3]) {
                // block B: bit 4 item toggle, bit 3 item running (RT+ specification)
                let toggle = b & 0x10 != 0;
                let running = b & 0x08 != 0;
                if self.rtplus_toggle.is_some_and(|t| t != toggle) || !running {
                    self.clear_rtplus();
                }
                self.rtplus_toggle = Some(toggle);
                if running {
                    self.rtplus_tags = Some(((b & 7) as u64) << 32 | (c as u64) << 16 | d as u64);
                    self.rtplus();
                }
            }
    }
}

// RT+ tags (35 bits: content type 6, start 6, length 6; content type 6, start 6, length 5) and the
// text they point into. 1 = ITEM.TITLE, 4 = ITEM.ARTIST (the RT+ specification's content types).
impl Decoder {
    fn rtplus(&mut self) {
        if self.rt_new {
            return; // the tags are for the text coming in: applied once it is whole
        }
        let (Some(tags), Some(rt)) = (self.rtplus_tags, self.station.rt.clone()) else { return };
        let chars: Vec<char> = rt.chars().collect();
        let tag = |ct: u64, start: u64, len: u64| -> Option<(u64, String)> {
            let (s, e) = (start as usize, start as usize + len as usize + 1);
            (ct != 0 && e <= chars.len()).then(|| (ct, chars[s..e].iter().collect::<String>().trim().to_string()))
        };
        let t1 = tag((tags >> 29) & 0x3F, (tags >> 23) & 0x3F, (tags >> 17) & 0x3F);
        let t2 = tag((tags >> 11) & 0x3F, (tags >> 5) & 0x3F, tags & 0x1F);
        for (ct, text) in [t1, t2].into_iter().flatten() {
            match ct {
                1 => self.station.rtplus_title = Some(text),
                4 => self.station.rtplus_artist = Some(text),
                _ => {}
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn check(info: u16) -> u16 {
        remainder((info as u32) << 10)
    }
    fn block(info: u16, off: u16) -> Vec<u8> {
        let w = ((info as u32) << 10) | (check(info) ^ off) as u32;
        (0..26).rev().map(|i| ((w >> i) & 1) as u8).collect()
    }
    fn group(a: u16, b: u16, c: u16, d: u16, cprime: bool) -> Vec<u8> {
        [block(a, OFF_A), block(b, OFF_B), block(c, if cprime { OFF_CP } else { OFF_C }), block(d, OFF_D)].concat()
    }
    const PI: u16 = 0xC201;
    fn ps_groups(ps: &str) -> Vec<u8> {
        let p = ps.as_bytes();
        (0..4u16)
            .flat_map(|s| group(PI, 0x0400 | (10 << 5) | 0x18 | s, 0xE0CD, (p[2 * s as usize] as u16) << 8 | p[2 * s as usize + 1] as u16, false))
            .collect()
    }
    fn rt_groups(rt: &str, ab: bool) -> Vec<u8> {
        let mut t = rt.as_bytes().to_vec();
        t.push(0x0D);
        while t.len() % 4 != 0 {
            t.push(b' ');
        }
        t.chunks(4)
            .enumerate()
            .flat_map(|(s, c)| group(PI, 0x2000 | (10 << 5) | ((ab as u16) << 4) | s as u16, (c[0] as u16) << 8 | c[1] as u16, (c[2] as u16) << 8 | c[3] as u16, false))
            .collect()
    }
    /// The data bits packed into the MCU's 32-bit reads, as the tuner hands them over.
    fn as_reads(data: &[u8]) -> Vec<[u8; 4]> {
        data.chunks(32) // the last read padded with zeros: the final group's bits all go in
            .map(|c| {
                let mut r = [0u8; 4];
                for (i, &b) in c.iter().enumerate() {
                    r[i / 8] |= b << (7 - i % 8);
                }
                r
            })
            .collect()
    }
    fn decode(data: &[u8]) -> Decoder {
        let mut d = Decoder::new();
        for r in as_reads(data) {
            d.feed_read(r);
        }
        d
    }

    /// The first eight reads logged in a car (FM, PI C201): data bits as they are, which a
    /// differential decode turned into nothing (no group in 30 s).
    #[test]
    fn decodes_reads_taken_in_a_car() {
        let reads: [u32; 8] = [0x008080dc, 0xc2019b40, 0x56abd797, 0x8b8948c5, 0x21c2019b, 0x44502788, 0x0e18e18d, 0x01afc201];
        let mut d = Decoder::new();
        for r in reads {
            d.feed_read(r.to_be_bytes());
        }
        assert!(d.synced());
        assert_eq!(d.block_errors, 0);
        assert_eq!(d.groups, 2); // 0A (PS segment 2) and 1A; the sync came on the D block before them
        assert_eq!(d.station.pi, Some(0xC201));
        assert_eq!(d.station.pty, Some(10)); // pop music
        assert_eq!(&d.ps[4..6], b"R1");
    }

    #[test]
    fn the_remainder_of_a_block_is_its_offset_word() {
        for off in [OFF_A, OFF_B, OFF_C, OFF_CP, OFF_D] {
            let bits = block(0x1234, off);
            let w = bits.iter().fold(0u32, |w, &b| (w << 1) | b as u32);
            assert_eq!(remainder(w), off);
        }
    }

    #[test]
    fn ps_pi_pty_tp_af_from_0a_groups() {
        let d = decode(&[ps_groups("TESTFM  "), ps_groups("TESTFM  ")].concat());
        let s = &d.station;
        assert_eq!(s.ps.as_deref(), Some("TESTFM"));
        assert_eq!((s.pi, s.pty, s.tp, s.ta, s.music), (Some(PI), Some(10), true, true, true));
        assert_eq!(s.af, vec![87_500 + 0xE0 * 100, 87_500 + 0xCD * 100].into_iter().filter(|&k| k <= 107_900).collect::<Vec<_>>());
        assert_eq!(d.block_errors, 0);
    }

    #[test]
    fn radiotext_and_its_ab_flag() {
        let d = decode(&[ps_groups("TESTFM  "), rt_groups("Daft Punk - Get Lucky", false)].concat());
        assert_eq!(d.station.rt.as_deref(), Some("Daft Punk - Get Lucky"));
        let d = decode(&[rt_groups("First text that is long", false), rt_groups("Second", true)].concat());
        assert_eq!(d.station.rt.as_deref(), Some("Second"), "the A/B flip replaces the old text");
        // until the new text is whole, the old one stays (one group of four of the new text)
        let d = decode(&[rt_groups("First", false), rt_groups("A longer second text", true)[..104].to_vec()].concat());
        assert_eq!(d.station.rt.as_deref(), Some("First"), "no blank line while the new text comes in");
    }

    #[test]
    fn radiotext_plus_artist_and_title() {
        let text = "Daft Punk - Get Lucky";
        // 3A: RT+ (AID 0x4BD7) in group 11A (type 11, version A -> 22); then the 11A group's tags:
        // artist (4) at 0, length-1 = 8; title (1) at 12, length-1 = 8
        let oda = group(PI, 0x3000 | (10 << 5) | 22, 0x0000, RTPLUS_AID, false);
        let tags: u64 = (4 << 29) | (8 << 17) | (1 << 11) | (12 << 5) | 8; // artist starts at 0
        let rtp = group(PI, 0xB000 | (10 << 5) | 0x08 | ((tags >> 32) as u16 & 7), (tags >> 16) as u16, tags as u16, false);
        let d = decode(&[ps_groups("TESTFM  "), oda, rt_groups(text, false), rtp].concat());
        assert_eq!(d.station.rtplus_artist.as_deref(), Some("Daft Punk"));
        assert_eq!(d.station.rtplus_title.as_deref(), Some("Get Lucky"));
    }

    fn rtplus_groups(text: &str, artist: (u64, u64), title: (u64, u64), toggle: bool, running: bool) -> Vec<u8> {
        let oda = group(PI, 0x3000 | (10 << 5) | 22, 0x0000, RTPLUS_AID, false);
        let tags: u64 = (4 << 29) | (artist.0 << 23) | (artist.1 << 17) | (1 << 11) | (title.0 << 5) | title.1;
        let b = 0xB000 | (10 << 5) | ((toggle as u16) << 4) | ((running as u16) << 3) | ((tags >> 32) as u16 & 7);
        [oda, rt_groups(text, toggle), group(PI, b, (tags >> 16) as u16, tags as u16, false)].concat()
    }

    #[test]
    fn rtplus_items_go_with_their_text() {
        let first = rtplus_groups("Daft Punk - Get Lucky", (0, 8), (12, 8), false, true);
        let d = decode(&[ps_groups("TESTFM  "), first.clone()].concat());
        assert_eq!(d.station.rtplus_title.as_deref(), Some("Get Lucky"));
        // a new text (A/B flip) still coming in: the old text and its items stay
        let news = rt_groups("News at nine", true);
        let d = decode(&[ps_groups("TESTFM  "), first.clone(), news[..104].to_vec()].concat());
        assert_eq!(d.station.rt.as_deref(), Some("Daft Punk - Get Lucky"));
        assert_eq!(d.station.rtplus_title.as_deref(), Some("Get Lucky"));
        // ... and the new text's RT+ group meanwhile is not applied to the old text (the same item toggle: a flipped
        // one is a new item, and clears the old one's artist and title at once, as the RT+ specification says)
        let next = rtplus_groups("Jungle - The Wave, on air", (0, 5), (9, 7), false, true);
        let rtp = &next[next.len() - 104..];
        let d = decode(&[ps_groups("TESTFM  "), first.clone(), news[..104].to_vec(), rtp.to_vec()].concat());
        assert_eq!(d.station.rtplus_title.as_deref(), Some("Get Lucky"));
        // whole, with no RT+ group of its own: no stale artist or title
        let d = decode(&[ps_groups("TESTFM  "), first.clone(), rt_groups("News at nine", true)].concat());
        assert_eq!(d.station.rt.as_deref(), Some("News at nine"));
        assert_eq!((d.station.rtplus_artist.as_deref(), d.station.rtplus_title.as_deref()), (None, None));
        // the item stops running (an advert): cleared
        let stop = rtplus_groups("Daft Punk - Get Lucky", (0, 8), (12, 8), false, false);
        let d = decode(&[ps_groups("TESTFM  "), first, stop].concat());
        assert_eq!(d.station.rtplus_title, None);
    }

    #[test]
    fn a_new_station_forgets_the_old_one() {
        fn ps_of(pi: u16, ps: &str) -> Vec<u8> {
            let p = ps.as_bytes();
            (0..4u16).flat_map(|s| group(pi, (10 << 5) | s, 0xE0CD, (p[2 * s as usize] as u16) << 8 | p[2 * s as usize + 1] as u16, false)).collect()
        }
        let d = decode(&[ps_groups("TESTFM  "), rt_groups("Old text", false), ps_of(0xD3C2, "OTHER   "), ps_of(0xD3C2, "OTHER   ")].concat());
        assert_eq!(d.station.pi, Some(0xD3C2));
        assert_eq!(d.station.ps.as_deref(), Some("OTHER"));
        assert_eq!(d.station.rt, None);
        // one group with another PI (a bad block that passed) changes nothing
        let mut one = ps_groups("TESTFM  ");
        one.extend(group(0x1234, 0x0000, 0, 0x4142, false));
        one.extend(rt_groups("Still here", false));
        let d = decode(&one);
        assert_eq!((d.station.pi, d.station.ps.as_deref(), d.station.rt.as_deref()), (Some(PI), Some("TESTFM"), Some("Still here")));
    }

    #[test]
    fn clock_time_from_4a() {
        // 2026-12-10 13:20 UTC, local offset 0: MJD 61384
        let (mjd, hour, minute) = (61384u32, 13u16, 20u16);
        let b = 0x4000 | (10 << 5) | ((mjd >> 15) as u16 & 3);
        let c = ((mjd & 0x7FFF) << 1) as u16 | (hour >> 4);
        let d = ((hour & 0xF) << 12) | (minute << 6);
        let dec = decode(&[ps_groups("TESTFM  "), group(PI, b, c, d, false)].concat());
        let ct = dec.station.clock.expect("clock");
        assert_eq!((ct.hour, ct.minute, ct.offset_half_hours), (13, 20, 0));
        assert_eq!(ct.date(), (2026, 12, 10));
    }

    #[test]
    fn recovers_after_bit_errors() {
        let mut data = [ps_groups("TESTFM  "), ps_groups("TESTFM  ")].concat();
        for i in [40, 41, 300, 301, 302] {
            data[i] ^= 1; // damage two blocks
        }
        data.extend(ps_groups("NEWNAME "));
        data.extend(ps_groups("NEWNAME "));
        let d = decode(&data);
        assert!(d.block_errors > 0);
        assert_eq!(d.station.ps.as_deref(), Some("NEWNAME"));
    }

    /// tools/radio-bin/rds_gen.py: Station() with "Jungle - The Wave" (RT+ artist and title),
    /// PS, RT, RT+, PS, CT 2026-12-10 13:20 UTC +1 h, as the MCU's 32-bit reads (data bits): another encoder.
    const RDS_GEN: &str = "c2019b4152100e0cd7a55115fbc2019b41524b9e0cd7a54d51e9c2019b4152a72e0cd7a519344bc2019b4152fcbe0cd7a48080dcc2019b49542134a75b15b99e0bc2019b49547aa6c6507480b53bc2019b49549612054849a197b1c2019b4954cd8205736585d940c2019b495514e650d9ac8080dcc2019b4d5593700005a12f5f1ec2019b6d5626c800a5b8249d60c2019b4152100e0cd7a55115fbc2019b41524b9e0cd7a54d51e9c2019b4152a72e0cd7a519344bc2019b4152fcbe0cd7a48080dcc2019b515055ddf909bf5408f1";

    #[test]
    fn decodes_what_rds_gen_py_sends() {
        let mut d = Decoder::new();
        let bytes: Vec<u8> = (0..RDS_GEN.len()).step_by(2).map(|i| u8::from_str_radix(&RDS_GEN[i..i + 2], 16).unwrap()).collect();
        for r in bytes.chunks(4) {
            d.feed_read([r[0], r[1], r[2], r[3]]);
        }
        let s = &d.station;
        assert_eq!(s.ps.as_deref(), Some("TESTFM"));
        assert_eq!(s.rt.as_deref(), Some("Jungle - The Wave"));
        assert_eq!((s.rtplus_artist.as_deref(), s.rtplus_title.as_deref()), (Some("Jungle"), Some("The Wave")));
        let ct = s.clock.expect("clock");
        assert_eq!((ct.date(), ct.hour, ct.minute, ct.offset_half_hours), ((2026, 12, 10), 13, 20, 2));
        assert_eq!(d.block_errors, 0);
    }

    #[test]
    fn ebu_letters() {
        assert_eq!(ebu_char(0x91), 'ä');
        assert_eq!(ebu_char(0xD7), 'Ö');
        assert_eq!(ebu_char(0x8D), 'ß');
        assert_eq!(ebu_char(b'A'), 'A');
    }
}
