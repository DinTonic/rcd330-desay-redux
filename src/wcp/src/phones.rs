//! Paired phones: names, which was used last, and the Wi-Fi address each joined the access point with.
//! The App-Connect screen shows these names and switches between the phones (docs/how-it-works.md).
//!
//! `/storage/data/wcp/phones`, one phone per line: `AA:BB:CC:DD:EE:FF<TAB>order<TAB>wifi or -<TAB>name<TAB>kind`.
//! `order` is a counter, not a time: the radio's clock is not trusted, and only the ordering matters. `kind` is what
//! the phone was last used for, `cp` (wireless CarPlay) or `aa` (wireless Android Auto); a line without it, as
//! written before kinds were kept, is a phone not used yet. Names never hold a tab (clean_name).
use std::fs;
use std::io;
use std::time::{Duration, Instant};

pub const PHONES: &str = "/storage/data/wcp/phones";
pub const MAX_PHONES: usize = 8; // as many as bt.rs keeps link keys for
const MAX_NAME: usize = 64;

/// What a phone was last used for.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Kind {
    #[default]
    Unknown,
    CarPlay,
    AndroidAuto,
}

impl Kind {
    pub fn token(self) -> &'static str {
        match self { Kind::Unknown => "-", Kind::CarPlay => "cp", Kind::AndroidAuto => "aa" }
    }
    pub fn parse(s: &str) -> Kind {
        match s { "cp" => Kind::CarPlay, "aa" => Kind::AndroidAuto, _ => Kind::Unknown }
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Phone {
    pub addr: [u8; 6],
    pub order: u64,
    pub wifi: Option<[u8; 6]>,
    pub name: String,
    pub kind: Kind,
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Registry {
    pub phones: Vec<Phone>,
}

/// Addresses are kept in the kernel's bdaddr_t order (last byte first), as in sockets and mgmt events and the
/// existing `last-phone` file, and written the usual way round, as hcitool and the logs show them.
pub fn fmt_addr(a: &[u8; 6]) -> String {
    a.iter().rev().map(|b| format!("{b:02X}")).collect::<Vec<_>>().join(":")
}

/// Lines that say again what the last line about the same phone on the same topic said. A phone away from the car is
/// paged every 30 s to 5 minutes, every few seconds while it holds the car, and each page logged its failure and the
/// link's (an Android phone with Android Auto's wireless mode off: three lines a nudge): dozens of lines a drive, none
/// new. The first is logged; repeats are counted, and the count goes with the next line logged on that topic, or with
/// the repeat itself once REPEATS_TOLD_EVERY has passed since that topic's last line: a run that lasts the whole drive
/// still shows that it goes on.
pub struct Repeats {
    // phone, topic, what the last line said, its repeats unlogged, when a line on the topic was last logged
    seen: Vec<([u8; 6], &'static str, String, u32, Instant)>,
}

/// A run of repeats is told at least this often (Repeats).
pub const REPEATS_TOLD_EVERY: Duration = Duration::from_secs(600);

impl Repeats {
    pub const fn new() -> Repeats {
        Repeats { seen: Vec::new() }
    }

    /// Whether the last line about `phone` on `topic` said `what`.
    pub fn last_was(&self, phone: &[u8; 6], topic: &'static str, what: &str) -> bool {
        self.seen.iter().any(|e| e.0 == *phone && e.1 == topic && e.2 == what)
    }

    /// A line about `phone` on `topic` saying `what`: None when it says what the last one did (counted, not to be
    /// logged); else the line to log, with the count of the repeats of the one before. `what` None: an event always
    /// logged (a success), which ends a run of repeats.
    pub fn line(&mut self, phone: &[u8; 6], topic: &'static str, what: Option<&str>, line: String) -> Option<String> {
        self.line_at(Instant::now(), phone, topic, what, line)
    }

    fn line_at(&mut self, now: Instant, phone: &[u8; 6], topic: &'static str, what: Option<&str>, line: String) -> Option<String> {
        let at = self.seen.iter().position(|e| e.0 == *phone && e.1 == topic);
        if let (Some(i), Some(w)) = (at, what) {
            if self.seen[i].2 == w {
                self.seen[i].3 += 1;
                let since = now.saturating_duration_since(self.seen[i].4);
                if since < REPEATS_TOLD_EVERY {
                    return None;
                }
                let n = std::mem::take(&mut self.seen[i].3);
                self.seen[i].4 = now;
                return Some(format!("{line} (said {n} time(s) in the {} min since it was last logged)", since.as_secs() / 60));
            }
        }
        let before = match at {
            Some(i) => std::mem::take(&mut self.seen[i].3),
            None => 0,
        };
        match (at, what) {
            (Some(i), Some(w)) => {
                self.seen[i].2 = w.to_string();
                self.seen[i].4 = now;
            }
            (Some(i), None) => { self.seen.remove(i); }
            (None, Some(w)) => {
                if self.seen.len() >= 32 {
                    self.seen.remove(0);
                }
                self.seen.push((*phone, topic, w.to_string(), 0, now));
            }
            (None, None) => {}
        }
        Some(if before > 0 { format!("{line} (the line before on this came {before} more time(s), not logged)") } else { line })
    }
}

pub fn parse_addr(s: &str) -> Option<[u8; 6]> {
    if s.trim().len() != 17 { return None; }
    let mut v: Vec<u8> = s.trim().split(':').map(|x| u8::from_str_radix(x, 16)).collect::<Result<_, _>>().ok()?;
    v.reverse();
    v.try_into().ok()
}

/// One line, printable, at most MAX_NAME bytes cut on a character boundary: the name ends up in a text file and on the
/// screen, whose reader (libwcp-appconnect) keeps names in fixed buffers (ui-state version 1).
pub fn clean_name(s: &str) -> String {
    let mut out = String::new();
    for c in s.chars().filter(|c| !c.is_control()) {
        if out.len() + c.len_utf8() > MAX_NAME { break; }
        out.push(c);
    }
    out.trim().to_string()
}

impl Registry {
    pub fn parse(text: &str) -> Registry {
        let mut r = Registry::default();
        for l in text.lines() {
            let f: Vec<&str> = l.split('\t').collect();
            if f.len() < 4 { continue; }
            let (Some(addr), Ok(order)) = (parse_addr(f[0]), f[1].parse()) else { continue };
            if r.get(&addr).is_some() { continue; }
            let kind = f.get(4).map(|k| Kind::parse(k)).unwrap_or_default();
            r.phones.push(Phone { addr, order, wifi: parse_addr(f[2]), name: clean_name(f[3]), kind });
        }
        r
    }

    pub fn format(&self) -> String {
        self.phones.iter().map(|p| {
            let w = p.wifi.map(|w| fmt_addr(&w)).unwrap_or_else(|| "-".into());
            format!("{}\t{}\t{}\t{}\t{}\n", fmt_addr(&p.addr), p.order, w, p.name, p.kind.token())
        }).collect()
    }

    pub fn get(&self, addr: &[u8; 6]) -> Option<&Phone> { self.phones.iter().find(|p| &p.addr == addr) }

    /// Only `add` puts a phone in the registry: a setter for an unknown address does nothing, so nothing that merely
    /// connects (an unpaired device) can become a phone.
    fn get_mut(&mut self, addr: &[u8; 6]) -> Option<&mut Phone> {
        self.phones.iter_mut().find(|p| &p.addr == addr)
    }

    fn next_order(&self) -> u64 { self.phones.iter().map(|p| p.order).max().unwrap_or(0) + 1 }

    /// Make this phone the most recently used one. A phone not in the registry stays out of it.
    pub fn touch(&mut self, addr: &[u8; 6]) {
        let o = self.next_order();
        if let Some(p) = self.get_mut(addr) {
            p.order = o;
        }
    }

    /// Add a phone without changing which one was used last (a new pairing, not yet connected).
    /// When full, the least recently used phone makes room, never the new one: returned, so its pairing can go too.
    pub fn add(&mut self, addr: &[u8; 6]) -> Option<[u8; 6]> {
        if self.get(addr).is_some() { return None; }
        let mut dropped = None;
        if self.phones.len() >= MAX_PHONES {
            let oldest = self.phones.iter().enumerate().min_by_key(|(_, p)| p.order).map(|(i, _)| i).unwrap();
            dropped = Some(self.phones.remove(oldest).addr);
        }
        self.phones.push(Phone { addr: *addr, order: 0, wifi: None, name: String::new(), kind: Kind::Unknown });
        dropped
    }

    pub fn set_name(&mut self, addr: &[u8; 6], name: &str) -> bool {
        let n = clean_name(name);
        if n.is_empty() { return false; }
        let Some(p) = self.get_mut(addr) else { return false };
        if p.name == n { return false; }
        p.name = n;
        true
    }

    pub fn set_kind(&mut self, addr: &[u8; 6], kind: Kind) -> bool {
        let Some(p) = self.get_mut(addr) else { return false };
        if p.kind == kind { return false; }
        p.kind = kind;
        true
    }

    pub fn kind(&self, addr: &[u8; 6]) -> Kind { self.get(addr).map(|p| p.kind).unwrap_or_default() }

    /// The Wi-Fi address belongs to one phone only.
    pub fn set_wifi(&mut self, addr: &[u8; 6], wifi: [u8; 6]) -> bool {
        if self.get(addr).is_none() || self.get(addr).and_then(|p| p.wifi) == Some(wifi) { return false; }
        for p in self.phones.iter_mut() { if p.wifi == Some(wifi) { p.wifi = None; } }
        if let Some(p) = self.get_mut(addr) { p.wifi = Some(wifi); }
        true
    }

    /// Forget one phone (removed from the car by the user).
    pub fn remove(&mut self, addr: &[u8; 6]) -> bool {
        let n = self.phones.len();
        self.phones.retain(|p| &p.addr != addr);
        self.phones.len() != n
    }

    /// Forget phones whose pairing is gone (bt.rs keeps the link keys, with the same limit).
    pub fn keep_only(&mut self, paired: &[[u8; 6]]) {
        self.phones.retain(|p| paired.contains(&p.addr));
    }

    /// Most recently used first.
    pub fn by_recent(&self) -> Vec<&Phone> {
        let mut v: Vec<&Phone> = self.phones.iter().collect();
        v.sort_by(|a, b| b.order.cmp(&a.order));
        v
    }

    pub fn last(&self) -> Option<&Phone> { self.by_recent().into_iter().next() }

    /// A name for the screen: the phone's own, else its address.
    pub fn label(&self, addr: &[u8; 6]) -> String {
        match self.get(addr) {
            Some(p) if !p.name.is_empty() => p.name.clone(),
            _ => fmt_addr(addr),
        }
    }

    pub fn load_from(path: &str) -> Registry { Registry::parse(&fs::read_to_string(path).unwrap_or_default()) }

    pub fn save_to(&self, path: &str) -> io::Result<()> { crate::bt::private_write(path, self.format().as_bytes()) }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum State { Idle, Connecting, Connected }

/// What the App-Connect preload (and the desay-aa shim) reads from /tmp/run/wcp/ui-state. Names come last on their
/// lines so they may hold any printable character. `kind=` is the phone in use's (cp, aa or -), and each `phone=`
/// line is `addr|active|kind|name`.
pub fn ui_state(r: &Registry, state: State, current: Option<[u8; 6]>) -> String {
    let st = match (state, current) {
        (State::Connecting, Some(_)) => "connecting",
        (State::Connected, Some(_)) => "connected",
        _ => "idle",
    };
    let mut s = format!("state={st}\n");
    if let (Some(a), "connecting" | "connected") = (current, st) {
        s += &format!("addr={}\nkind={}\nname={}\n", fmt_addr(&a), r.kind(&a).token(), r.label(&a));
    }
    if let Some(p) = r.last() { s += &format!("last={}\n", r.label(&p.addr)); }
    for p in r.by_recent() {
        let active = (st != "idle" && current == Some(p.addr)) as u8;
        s += &format!("phone={}|{}|{}|{}\n", fmt_addr(&p.addr), active, p.kind.token(), r.label(&p.addr));
    }
    s
}

/// The rest of ui-state, for App-Connect's Phones screen (desay-aa): the pairing window, the phone pairing in it,
/// the last failed attempt to connect a phone chosen on the screen, and whether the car keeps quiet after Disconnect.
/// Each line is left out when it has nothing to say, so an older App-Connect library reads the file as before.
#[derive(Debug, Default)]
pub struct Extra<'a> {
    /// The name phones see (WCP_NAME).
    pub btname: &'a str,
    /// The end of the pairing window that `pair` opened, in seconds of CLOCK_MONOTONIC (the same clock in every
    /// process on the radio), so a screen started later still counts down to the right moment.
    pub visible_until: Option<u64>,
    /// A phone pairing now: address, the code it shows (numeric comparison), its name once known, and whether its
    /// pairing has been stored.
    pub pairing: Option<([u8; 6], Option<u32>, &'a str, bool)>,
    /// The phone chosen on the screen that did not connect, and why: `noanswer` (no Bluetooth answer, or no session
    /// in time) or `nosetup` (an Android phone that answered but never opened Android Auto's wireless setup).
    pub failed: Option<([u8; 6], &'a str)>,
    /// Disconnect was chosen: no phone is tried or let in until one is chosen.
    pub quiet: bool,
    /// Bluetooth is not up yet (wcpd's first seconds): no phone can connect, and the screen says "Starting…".
    pub starting: bool,
    /// The phone the car waits for (ui.rs: a phone chosen on the screen, or one whose session ended by itself): only it
    /// is tried and let in. The screen keeps its spinner going.
    pub held: Option<[u8; 6]>,
    /// The phone in use waits on a question on its own screen (an iPhone asking "Use CarPlay?" after pairing): the
    /// screen tells the driver to check the phone.
    pub confirm: Option<[u8; 6]>,
}

pub fn ui_extra(e: &Extra) -> String {
    let mut s = String::new();
    if !e.btname.is_empty() { s += &format!("btname={}\n", e.btname); }
    if let Some(t) = e.visible_until { s += &format!("visible={t}\n"); }
    if let Some((a, code, name, paired)) = e.pairing {
        let code = code.map(|c| format!("{c:06}")).unwrap_or_default();
        s += &format!("pairing={}|{code}|{name}\n", fmt_addr(&a));
        if paired { s += &format!("paired={}\n", fmt_addr(&a)); }
    }
    if let Some((a, why)) = e.failed { s += &format!("failed={}|{why}\n", fmt_addr(&a)); }
    if e.quiet { s += "quiet=1\n"; }
    if e.starting { s += "starting=1\n"; }
    if let Some(a) = e.held { s += &format!("held={}\n", fmt_addr(&a)); }
    if let Some(a) = e.confirm { s += &format!("confirm={}\n", fmt_addr(&a)); }
    s
}

/// ui-state version 1 (src/wcp/fixtures/README.md): `v=1`, the screen's lines, then the phone in use and the list.
pub fn ui_state_v1(r: &Registry, state: State, current: Option<[u8; 6]>, e: &Extra) -> String {
    format!("v=1\n{}{}", ui_extra(e), ui_state(r, state, current))
}

#[derive(Debug, PartialEq)]
pub enum Command { List, Select([u8; 6]), Pair, PairStop, Disconnect, Forget([u8; 6]), AaSession(std::net::Ipv4Addr), AaEnded, AaRefused(std::net::Ipv4Addr, String) }

pub fn parse_command(l: &str) -> Option<Command> {
    if let Some(rest) = l.trim().strip_prefix("aa-refused ") {
        let (ip, why) = rest.split_once(' ').unwrap_or((rest, ""));
        return ip.parse().ok().map(|ip| Command::AaRefused(ip, why.trim().to_string()));
    }
    let mut w = l.split_whitespace();
    match (w.next()?, w.next(), w.next()) {
        ("list", None, _) => Some(Command::List),
        ("pair", None, _) => Some(Command::Pair),
        ("pair-stop", None, _) => Some(Command::PairStop),
        ("disconnect", None, _) => Some(Command::Disconnect),
        ("select", Some(a), None) => parse_addr(a).map(Command::Select),
        ("forget", Some(a), None) => parse_addr(a).map(Command::Forget),
        ("aa-session", Some(ip), None) => ip.parse().ok().map(Command::AaSession),
        ("aa-ended", None, _) => Some(Command::AaEnded),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const A: [u8; 6] = [1, 2, 3, 4, 5, 6];
    const B: [u8; 6] = [0xa, 0xb, 0xc, 0xd, 0xe, 0xf];

    #[test]
    fn repeats_are_counted_and_told_with_the_next_line() {
        let mut r = Repeats::new();
        let l = |s: &str| s.to_string();
        assert_eq!(r.line(&A, "page", Some("timeout"), l("A not reachable")), Some(l("A not reachable")));
        assert_eq!(r.line(&A, "page", Some("timeout"), l("A not reachable")), None);
        assert_eq!(r.line(&A, "page", Some("timeout"), l("A not reachable")), None);
        assert!(r.last_was(&A, "page", "timeout") && !r.last_was(&A, "page", "down") && !r.last_was(&B, "page", "timeout"));
        // another phone, and another topic of the same phone, are their own
        assert_eq!(r.line(&B, "page", Some("timeout"), l("B not reachable")), Some(l("B not reachable")));
        assert_eq!(r.line(&A, "link", Some("0x04"), l("link to A failed")), Some(l("link to A failed")));
        assert_eq!(r.line(&A, "link", Some("0x04"), l("link to A failed")), None);
        // something else: logged, with the count
        assert_eq!(r.line(&A, "page", Some("down"), l("A down")),
                   Some(l("A down (the line before on this came 2 more time(s), not logged)")));
        assert_eq!(r.line(&A, "page", Some("timeout"), l("A not reachable")), Some(l("A not reachable")));
        // a success is always logged and ends the run
        assert_eq!(r.line(&A, "page", None, l("opened A")), Some(l("opened A")));
        assert_eq!(r.line(&A, "page", None, l("opened A")), Some(l("opened A")));
        assert_eq!(r.line(&A, "page", Some("timeout"), l("A not reachable")), Some(l("A not reachable")));
        assert_eq!(r.line(&A, "page", Some("timeout"), l("A not reachable")), None);
        assert_eq!(r.line(&A, "page", None, l("opened A")), Some(l("opened A (the line before on this came 1 more time(s), not logged)")));
        // bounded
        for i in 0..100u8 {
            r.line(&[i, 0, 0, 0, 0, 2], "page", Some("x"), l("x"));
        }
        assert!(r.seen.len() <= 32);
        // a run as long as a drive is told every REPEATS_TOLD_EVERY, with its count
        let mut r = Repeats::new();
        let t = Instant::now();
        let m = |mins: u64| t + Duration::from_secs(mins * 60);
        assert_eq!(r.line_at(t, &A, "page", Some("timeout"), l("A not reachable")), Some(l("A not reachable")));
        assert_eq!(r.line_at(m(4), &A, "page", Some("timeout"), l("A not reachable")), None);
        assert_eq!(r.line_at(m(9), &A, "page", Some("timeout"), l("A not reachable")), None);
        assert_eq!(r.line_at(m(10), &A, "page", Some("timeout"), l("A not reachable")),
                   Some(l("A not reachable (said 3 time(s) in the 10 min since it was last logged)")));
        assert_eq!(r.line_at(m(15), &A, "page", Some("timeout"), l("A not reachable")), None);
        assert_eq!(r.line_at(m(16), &A, "page", None, l("opened A")),
                   Some(l("opened A (the line before on this came 1 more time(s), not logged)")));
    }

    #[test]
    fn addresses_round_trip() {
        assert_eq!(fmt_addr(&A), "06:05:04:03:02:01");
        assert_eq!(parse_addr("0F:0E:0D:0C:0B:0A"), Some(B));
        assert_eq!(parse_addr("0f:0e:0d:0c:0b:0a"), Some(B));
        assert_eq!(parse_addr("0A:0B:0C:0D:0E"), None);
        assert_eq!(parse_addr("-"), None);
    }

    #[test]
    fn file_round_trips_and_skips_bad_lines() {
        let mut r = Registry::default();
        r.add(&A);
        r.add(&B);
        r.touch(&A);
        r.set_name(&A, "Andrew's iPhone\twith tab");
        r.touch(&B);
        r.set_wifi(&B, A);
        let text = r.format() + "garbage\nzz:zz\t1\t-\tx\n";
        let back = Registry::parse(&text);
        assert_eq!(back, r);
        assert_eq!(back.get(&A).unwrap().name, "Andrew's iPhonewith tab");
    }

    #[test]
    fn recent_order_and_limit() {
        let mut r = Registry::default();
        for i in 0..10u8 { r.add(&[i; 6]); r.touch(&[i; 6]); }
        assert_eq!(r.phones.len(), MAX_PHONES);
        assert!(r.get(&[0; 6]).is_none() && r.get(&[1; 6]).is_none());
        r.touch(&[0x30; 6]);
        assert!(r.get(&[0x30; 6]).is_none(), "touch never adds a phone");
        r.touch(&[2; 6]);
        assert_eq!(r.last().unwrap().addr, [2; 6]);
        assert_eq!(r.by_recent()[1].addr, [9; 6]);
        assert_eq!(r.add(&[0x20; 6]), Some([3; 6])); // a new pairing pushes out the least recent, not the newest
        assert!(r.get(&[3; 6]).is_none() && r.get(&[0x20; 6]).is_some());
        assert_eq!(r.last().unwrap().addr, [2; 6]);
    }

    #[test]
    fn wifi_address_belongs_to_one_phone() {
        let mut r = Registry::default();
        assert!(!r.set_wifi(&A, [9; 6]), "not for a phone the car does not know");
        r.add(&A);
        r.add(&B);
        assert!(r.set_wifi(&A, [9; 6]));
        assert!(!r.set_wifi(&A, [9; 6]));
        assert!(r.set_wifi(&B, [9; 6]));
        assert_eq!(r.get(&A).unwrap().wifi, None);
    }

    #[test]
    fn names_are_cleaned() {
        let mut r = Registry::default();
        assert!(!r.set_name(&A, "Sam"), "not for a phone the car does not know");
        r.add(&A);
        assert!(!r.set_name(&A, " \n "));
        assert!(r.set_name(&A, "Sam\n"));
        assert!(!r.set_name(&A, "Sam"));
        assert_eq!(clean_name(&"x".repeat(100)).len(), MAX_NAME);
        assert_eq!(r.label(&B), "0F:0E:0D:0C:0B:0A");
    }

    #[test]
    fn remove_one() {
        let mut r = Registry::default();
        r.add(&A);
        r.add(&B);
        assert!(r.remove(&A));
        assert!(!r.remove(&A));
        assert_eq!(r.phones.len(), 1);
        assert_eq!(r.phones[0].addr, B);
    }

    #[test]
    fn keep_only_paired() {
        let mut r = Registry::default();
        r.add(&A);
        r.add(&B);
        r.keep_only(&[B]);
        assert_eq!(r.phones.len(), 1);
    }

    #[test]
    fn ui_state_text() {
        let mut r = Registry::default();
        assert_eq!(ui_state(&r, State::Idle, None), "state=idle\n");
        r.add(&A);
        r.add(&B);
        r.touch(&A);
        r.set_name(&A, "Andrew");
        r.touch(&B);
        r.set_name(&B, "Sam | 2");
        r.set_kind(&A, Kind::AndroidAuto);
        assert_eq!(ui_state(&r, State::Idle, Some(A)),
            "state=idle\nlast=Sam | 2\nphone=0F:0E:0D:0C:0B:0A|0|-|Sam | 2\nphone=06:05:04:03:02:01|0|aa|Andrew\n");
        assert_eq!(ui_state(&r, State::Connecting, Some(A)),
            "state=connecting\naddr=06:05:04:03:02:01\nkind=aa\nname=Andrew\nlast=Sam | 2\n\
             phone=0F:0E:0D:0C:0B:0A|0|-|Sam | 2\nphone=06:05:04:03:02:01|1|aa|Andrew\n");
    }

    #[test]
    fn kinds_are_kept_and_old_lines_read() {
        let r = Registry::parse("06:05:04:03:02:01\t2\t-\tAndrew's Pixel\taa\n0F:0E:0D:0C:0B:0A\t1\t-\tOld line, no kind\n");
        assert_eq!(r.kind(&A), Kind::AndroidAuto);
        assert_eq!(r.get(&A).unwrap().name, "Andrew's Pixel");
        assert_eq!((r.kind(&B), r.get(&B).unwrap().name.as_str()), (Kind::Unknown, "Old line, no kind"));
        assert_eq!(Registry::parse(&r.format()), r);
        assert!(r.format().contains("\tOld line, no kind\t-\n"));
        let mut r = r;
        assert!(r.set_kind(&B, Kind::CarPlay) && !r.set_kind(&B, Kind::CarPlay));
        r.set_wifi(&B, [7; 6]);
        assert_eq!(Registry::parse(&r.format()).get(&B).unwrap().wifi, Some([7; 6]));
    }

    #[test]
    fn commands() {
        assert_eq!(parse_command("list"), Some(Command::List));
        assert_eq!(parse_command("pair\n"), Some(Command::Pair));
        assert_eq!(parse_command("select 06:05:04:03:02:01"), Some(Command::Select(A)));
        assert_eq!(parse_command("select nope"), None);
        assert_eq!(parse_command("select 06:05:04:03:02:01 x"), None);
        assert_eq!(parse_command("forget 06:05:04:03:02:01"), Some(Command::Forget(A)));
        assert_eq!(parse_command("forget"), None);
        assert_eq!(parse_command("reboot"), None);
        assert_eq!(parse_command("pair-stop"), Some(Command::PairStop));
        assert_eq!(parse_command("disconnect\n"), Some(Command::Disconnect));
        assert_eq!(parse_command("disconnect now"), None);
        assert_eq!(parse_command("aa-session 192.168.43.12"), Some(Command::AaSession([192, 168, 43, 12].into())));
        assert_eq!(parse_command("aa-session nope"), None);
        assert_eq!(parse_command("aa-ended\n"), Some(Command::AaEnded));
        assert_eq!(parse_command("aa-refused 192.168.43.12 busy a session runs\n"), Some(Command::AaRefused([192, 168, 43, 12].into(), "busy a session runs".into())));
        assert_eq!(parse_command("aa-refused nope"), None);
    }

    #[test]
    fn names_are_cut_on_a_character_boundary() {
        let n = clean_name(&"Ж".repeat(40)); // 80 bytes
        assert_eq!(n.len(), MAX_NAME);
        assert_eq!(n.chars().count(), 32);
        assert_eq!(clean_name(&format!("{}Ж", "x".repeat(63))).len(), 63, "a two-byte letter that does not fit is left out");
    }

    /// The samples both readers test against (src/wcp/fixtures/ui-state): rendered here byte for byte.
    #[test]
    fn ui_state_samples() {
        let ip: [u8; 6] = parse_addr("0C:DB:EA:F0:BE:C3").unwrap();
        let px: [u8; 6] = parse_addr("02:00:00:00:AA:01").unwrap();
        let second: [u8; 6] = parse_addr("4A:11:22:33:44:55").unwrap();
        let reg = |list: &[([u8; 6], &str, Kind)]| Registry {
            phones: list.iter().enumerate().map(|(i, (a, n, k))| Phone { addr: *a, order: 100 - i as u64, wifi: None, name: n.to_string(), kind: *k }).collect(),
        };
        let base = Extra { btname: "RCD330 AIR", ..Default::default() };
        let two = reg(&[(ip, "Test iPhone", Kind::CarPlay), (px, "Pixel 8", Kind::AndroidAuto)]);
        let cases: Vec<(&str, String)> = vec![
            (include_str!("../fixtures/ui-state/idle.txt"), ui_state_v1(&two, State::Idle, None, &base)),
            (include_str!("../fixtures/ui-state/connected-cp.txt"), ui_state_v1(&two, State::Connected, Some(ip), &base)),
            (include_str!("../fixtures/ui-state/connecting-aa.txt"), ui_state_v1(&reg(&[(px, "Pixel 8", Kind::AndroidAuto), (ip, "Test iPhone", Kind::CarPlay)]),
                State::Connecting, Some(px), &Extra { held: Some(px), ..base })),
            (include_str!("../fixtures/ui-state/held-failed.txt"), ui_state_v1(&reg(&[(second, "Second iPhone", Kind::CarPlay), (ip, "Test iPhone", Kind::CarPlay)]),
                State::Idle, None, &Extra { failed: Some((second, "noanswer")), held: Some(second), ..base })),
            (include_str!("../fixtures/ui-state/quiet.txt"), ui_state_v1(&reg(&[(ip, "Test iPhone", Kind::CarPlay)]), State::Idle, None, &Extra { quiet: true, ..base })),
            (include_str!("../fixtures/ui-state/pairing.txt"), ui_state_v1(&reg(&[(ip, "Test iPhone", Kind::CarPlay), (px, "Pixel 8", Kind::Unknown)]),
                State::Idle, None, &Extra { visible_until: Some(12345), pairing: Some((px, Some(123456), "Pixel 8", true)), ..base })),
            (include_str!("../fixtures/ui-state/starting.txt"), ui_state_v1(&reg(&[(ip, "Test iPhone", Kind::CarPlay)]), State::Idle, None, &Extra { starting: true, ..base })),
            (include_str!("../fixtures/ui-state/empty.txt"), ui_state_v1(&Registry::default(), State::Idle, None, &Extra { visible_until: Some(12345), ..base })),
            (include_str!("../fixtures/ui-state/asking-cp.txt"), ui_state_v1(&two, State::Connecting, Some(ip), &Extra { confirm: Some(ip), ..base })),
        ];
        for (want, got) in cases {
            assert_eq!(got, want);
        }
        let long = clean_name(&"Ж".repeat(40));
        let eight: Vec<([u8; 6], String, Kind)> = (0..8u8).map(|i| ([0x18 - i, 0, 0, 0, 0, 2], long.clone(), if i % 2 == 0 { Kind::CarPlay } else { Kind::AndroidAuto })).collect();
        let r8 = Registry { phones: eight.iter().enumerate().map(|(i, (a, n, k))| Phone { addr: *a, order: 100 - i as u64, wifi: None, name: n.clone(), kind: *k }).collect() };
        let first = eight[0].0;
        assert_eq!(ui_state_v1(&r8, State::Idle, None, &Extra { visible_until: Some(12345), failed: Some((first, "noanswer")), held: Some(first), ..base }),
            include_str!("../fixtures/ui-state/eight-long-names.txt"));
    }

    #[test]
    fn extra_lines() {
        assert_eq!(ui_extra(&Extra::default()), "");
        assert_eq!(ui_extra(&Extra { btname: "RCD330 AIR", ..Default::default() }), "btname=RCD330 AIR\n");
        assert_eq!(ui_extra(&Extra { starting: true, ..Default::default() }), "starting=1\n");
        let e = Extra {
            btname: "RCD330 AIR",
            visible_until: Some(1234),
            pairing: Some((A, Some(4821), "Pixel 9", false)),
            failed: Some((B, "noanswer")),
            quiet: true,
            starting: true,
            held: Some(B),
            confirm: Some(A),
        };
        assert_eq!(ui_extra(&e), "btname=RCD330 AIR\nvisible=1234\npairing=06:05:04:03:02:01|004821|Pixel 9\n\
            failed=0F:0E:0D:0C:0B:0A|noanswer\nquiet=1\nstarting=1\nheld=0F:0E:0D:0C:0B:0A\nconfirm=06:05:04:03:02:01\n");
        let e = Extra { pairing: Some((A, None, "", true)), ..Default::default() };
        assert_eq!(ui_extra(&e), "pairing=06:05:04:03:02:01||\npaired=06:05:04:03:02:01\n");
    }
}
