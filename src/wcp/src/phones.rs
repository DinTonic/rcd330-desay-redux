//! Paired phones: names, which was used last, and the Wi-Fi address each joined the access point with.
//! The App-Connect screen shows these names and switches between the phones (docs/how-it-works.md).
//!
//! `/storage/data/wcp/phones`, one phone per line: `AA:BB:CC:DD:EE:FF<TAB>order<TAB>wifi or -<TAB>name`.
//! `order` is a counter, not a time: the radio's clock is not trusted, and only the ordering matters.
use std::fs;
use std::io;

pub const PHONES: &str = "/storage/data/wcp/phones";
pub const MAX_PHONES: usize = 8; // as many as bt.rs keeps link keys for
const MAX_NAME: usize = 64;

#[derive(Clone, Debug, PartialEq)]
pub struct Phone {
    pub addr: [u8; 6],
    pub order: u64,
    pub wifi: Option<[u8; 6]>,
    pub name: String,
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

pub fn parse_addr(s: &str) -> Option<[u8; 6]> {
    if s.trim().len() != 17 { return None; }
    let mut v: Vec<u8> = s.trim().split(':').map(|x| u8::from_str_radix(x, 16)).collect::<Result<_, _>>().ok()?;
    v.reverse();
    v.try_into().ok()
}

/// One line, printable, at most MAX_NAME characters: the name ends up in a text file and on the screen.
pub fn clean_name(s: &str) -> String {
    s.chars().filter(|c| !c.is_control()).take(MAX_NAME).collect::<String>().trim().to_string()
}

impl Registry {
    pub fn parse(text: &str) -> Registry {
        let mut r = Registry::default();
        for l in text.lines() {
            let mut f = l.splitn(4, '\t');
            let (Some(a), Some(o), Some(w), Some(n)) = (f.next(), f.next(), f.next(), f.next()) else { continue };
            let (Some(addr), Ok(order)) = (parse_addr(a), o.parse()) else { continue };
            if r.get(&addr).is_some() { continue; }
            r.phones.push(Phone { addr, order, wifi: parse_addr(w), name: clean_name(n) });
        }
        r
    }

    pub fn format(&self) -> String {
        self.phones.iter().map(|p| {
            let w = p.wifi.map(|w| fmt_addr(&w)).unwrap_or_else(|| "-".into());
            format!("{}\t{}\t{}\t{}\n", fmt_addr(&p.addr), p.order, w, p.name)
        }).collect()
    }

    pub fn get(&self, addr: &[u8; 6]) -> Option<&Phone> { self.phones.iter().find(|p| &p.addr == addr) }

    fn get_mut(&mut self, addr: &[u8; 6]) -> &mut Phone {
        if self.get(addr).is_none() {
            self.phones.push(Phone { addr: *addr, order: 0, wifi: None, name: String::new() });
        }
        self.phones.iter_mut().find(|p| &p.addr == addr).unwrap()
    }

    fn next_order(&self) -> u64 { self.phones.iter().map(|p| p.order).max().unwrap_or(0) + 1 }

    /// Make this phone the most recently used one (added if new), keeping at most MAX_PHONES.
    pub fn touch(&mut self, addr: &[u8; 6]) {
        let o = self.next_order();
        self.get_mut(addr).order = o;
        self.limit();
    }

    /// Add a phone without changing which one was used last (a new pairing, not yet connected).
    /// When full, the least recently used phone makes room, never the new one.
    pub fn add(&mut self, addr: &[u8; 6]) {
        if self.get(addr).is_some() { return; }
        if self.phones.len() >= MAX_PHONES {
            let oldest = self.phones.iter().enumerate().min_by_key(|(_, p)| p.order).map(|(i, _)| i).unwrap();
            self.phones.remove(oldest);
        }
        self.get_mut(addr);
    }

    pub fn set_name(&mut self, addr: &[u8; 6], name: &str) -> bool {
        let n = clean_name(name);
        if n.is_empty() { return false; }
        let p = self.get_mut(addr);
        if p.name == n { return false; }
        p.name = n;
        true
    }

    /// The Wi-Fi address belongs to one phone only.
    pub fn set_wifi(&mut self, addr: &[u8; 6], wifi: [u8; 6]) -> bool {
        if self.get(addr).and_then(|p| p.wifi) == Some(wifi) { return false; }
        for p in self.phones.iter_mut() { if p.wifi == Some(wifi) { p.wifi = None; } }
        self.get_mut(addr).wifi = Some(wifi);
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

    fn limit(&mut self) {
        while self.phones.len() > MAX_PHONES {
            let oldest = self.phones.iter().enumerate().min_by_key(|(_, p)| p.order).map(|(i, _)| i).unwrap();
            self.phones.remove(oldest);
        }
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

/// What the App-Connect preload reads from /tmp/run/wcp/ui-state. Names come last on their lines so they may
/// hold any printable character.
pub fn ui_state(r: &Registry, state: State, current: Option<[u8; 6]>) -> String {
    let st = match (state, current) {
        (State::Connecting, Some(_)) => "connecting",
        (State::Connected, Some(_)) => "connected",
        _ => "idle",
    };
    let mut s = format!("state={st}\n");
    if let (Some(a), "connecting" | "connected") = (current, st) {
        s += &format!("addr={}\nname={}\n", fmt_addr(&a), r.label(&a));
    }
    if let Some(p) = r.last() { s += &format!("last={}\n", r.label(&p.addr)); }
    for p in r.by_recent() {
        let active = (st != "idle" && current == Some(p.addr)) as u8;
        s += &format!("phone={}|{}|{}\n", fmt_addr(&p.addr), active, r.label(&p.addr));
    }
    s
}

#[derive(Debug, PartialEq)]
pub enum Command { List, Select([u8; 6]), Pair, Forget([u8; 6]) }

pub fn parse_command(l: &str) -> Option<Command> {
    let mut w = l.split_whitespace();
    match (w.next()?, w.next(), w.next()) {
        ("list", None, _) => Some(Command::List),
        ("pair", None, _) => Some(Command::Pair),
        ("select", Some(a), None) => parse_addr(a).map(Command::Select),
        ("forget", Some(a), None) => parse_addr(a).map(Command::Forget),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const A: [u8; 6] = [1, 2, 3, 4, 5, 6];
    const B: [u8; 6] = [0xa, 0xb, 0xc, 0xd, 0xe, 0xf];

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
        for i in 0..10u8 { r.touch(&[i; 6]); }
        assert_eq!(r.phones.len(), MAX_PHONES);
        assert!(r.get(&[0; 6]).is_none() && r.get(&[1; 6]).is_none());
        r.touch(&[2; 6]);
        assert_eq!(r.last().unwrap().addr, [2; 6]);
        assert_eq!(r.by_recent()[1].addr, [9; 6]);
        r.add(&[0x20; 6]); // a new pairing pushes out the least recent, not the newest
        assert!(r.get(&[3; 6]).is_none() && r.get(&[0x20; 6]).is_some());
        assert_eq!(r.last().unwrap().addr, [2; 6]);
    }

    #[test]
    fn wifi_address_belongs_to_one_phone() {
        let mut r = Registry::default();
        assert!(r.set_wifi(&A, [9; 6]));
        assert!(!r.set_wifi(&A, [9; 6]));
        assert!(r.set_wifi(&B, [9; 6]));
        assert_eq!(r.get(&A).unwrap().wifi, None);
    }

    #[test]
    fn names_are_cleaned() {
        let mut r = Registry::default();
        assert!(!r.set_name(&A, " \n "));
        assert!(r.set_name(&A, "Sam\n"));
        assert!(!r.set_name(&A, "Sam"));
        assert_eq!(clean_name(&"x".repeat(100)).len(), MAX_NAME);
        assert_eq!(r.label(&B), "0F:0E:0D:0C:0B:0A");
    }

    #[test]
    fn remove_one() {
        let mut r = Registry::default();
        r.touch(&A);
        r.touch(&B);
        assert!(r.remove(&A));
        assert!(!r.remove(&A));
        assert_eq!(r.phones.len(), 1);
        assert_eq!(r.phones[0].addr, B);
    }

    #[test]
    fn keep_only_paired() {
        let mut r = Registry::default();
        r.touch(&A);
        r.touch(&B);
        r.keep_only(&[B]);
        assert_eq!(r.phones.len(), 1);
    }

    #[test]
    fn ui_state_text() {
        let mut r = Registry::default();
        assert_eq!(ui_state(&r, State::Idle, None), "state=idle\n");
        r.touch(&A);
        r.set_name(&A, "Andrew");
        r.touch(&B);
        r.set_name(&B, "Sam | 2");
        assert_eq!(ui_state(&r, State::Idle, Some(A)),
            "state=idle\nlast=Sam | 2\nphone=0F:0E:0D:0C:0B:0A|0|Sam | 2\nphone=06:05:04:03:02:01|0|Andrew\n");
        assert_eq!(ui_state(&r, State::Connecting, Some(A)),
            "state=connecting\naddr=06:05:04:03:02:01\nname=Andrew\nlast=Sam | 2\n\
             phone=0F:0E:0D:0C:0B:0A|0|Sam | 2\nphone=06:05:04:03:02:01|1|Andrew\n");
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
    }
}
