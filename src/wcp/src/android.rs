//! Wireless Android Auto: the Bluetooth half. The phone pairs with the dongle like an iPhone does; then
//!
//! 1. **The nudge.** Android Auto starts its wireless setup when a headset connects. The dongle opens RFCOMM to the
//!    phone's Headset Audio Gateway (0x1112) and holds it until the phone opens the set-up, HEADSET_HOLD (3 s) at
//!    most. Closed at once, as the open-source adapters do, it was a race: Android Auto looks at the headset about
//!    a second after the link comes up, and a headset already gone by then started nothing (the Pixel's own record,
//!    car 2026-12-13: connected and gone again within 14 ms, no set-up; each set-up it did open came while a headset
//!    connection was still under way). Not held for good: without an AT state machine Android can get stuck at
//!    "Android Auto is starting", and a headset the phone keeps would take its calls (for the 3 s, a call already
//!    under way may be routed to it). An Android phone left on the car's Wi-Fi after its session waits to resume it
//!    and ignores the nudge: the broker sends it off when the screen ends its session (Effect::SendOffWifi).
//! 2. **The setup.** The phone opens RFCOMM to the "AA Wireless" service (UUID 4de17a00-52cb-11e6-bdf4-0800200c9a66,
//!    channel 8). Frames are `[u16 body length][u16 id][protobuf body]`: the car sends WifiStartRequest (1: its
//!    address and port), the phone asks with WifiInfoRequest (2), the car answers WifiInfoResponse (3: the access
//!    point's name, password, BSSID, WPA2 personal), the phone reports WifiStartResponse (7) and
//!    WifiConnectStatus (6); pings (8) are echoed (9).
//! 3. **The session.** The phone joins the access point and connects to the Android Auto receiver over TCP (the
//!    desay-aa add-on's, port 5288). Calls stay on the car's own Bluetooth: the receiver names the car's module. Once
//!    the shim's lease is granted the set-up link is closed (broker AA_SETUP_RELEASE_AFTER, as aa-proxy-rs does once
//!    the phone's TCP session is up), so the phone keeps Bluetooth with the car's own radio only.
//!
//! Records served for it (sdp.rs): "AA Wireless" with the public browse group, and a Headset record (0x1108,
//! 0x1203) with no browse group and no listener on its channel, so the phone finds a headset for the nudge but can
//! never connect one itself. Off with `WCP_ANDROID=0`.
use crate::sdp::{self, boolean, seq, text, u16de, u8de, uuid128, uuid16, Record};
use std::collections::HashMap;
use std::fs::File;
use std::io::{self, Read, Write};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

pub const AA_UUID: [u8; 16] = [0x4d, 0xe1, 0x7a, 0x00, 0x52, 0xcb, 0x11, 0xe6, 0xbd, 0xf4, 0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66];
pub const AA_CHANNEL: u8 = 8;
/// In the Headset record only: nothing listens there.
pub const HEADSET_CHANNEL: u8 = 6;
pub const HSP_AG: u16 = 0x1112;
/// How long the nudge holds the phone's headset gateway open at most (module notes, 1).
pub const HEADSET_HOLD: Duration = Duration::from_secs(3);
pub const AA_HANDLE: u32 = 0x0001_0001;
pub const HEADSET_HANDLE: u32 = 0x0001_0002;

pub const START_REQUEST: u16 = 1;
pub const INFO_REQUEST: u16 = 2;
pub const INFO_RESPONSE: u16 = 3;
pub const VERSION_RESPONSE: u16 = 5;
pub const CONNECT_STATUS: u16 = 6;
pub const START_RESPONSE: u16 = 7;
pub const PING_REQUEST: u16 = 8;
pub const PING_RESPONSE: u16 = 9;
pub const CONNECTION_REJECTION: u16 = 10;
const WPA2_PERSONAL: u64 = 8;
const ACCESS_POINT_STATIC: u64 = 0; // as LIVI and aa-proxy-rs send it
/// The phone sends its first message within a few seconds; a setup idle this long is over.
const SETUP_IDLE: Duration = Duration::from_secs(30);

fn log(m: &str) {
    println!("[android] {m}");
}

pub fn records() -> Vec<Record> {
    vec![
        Record::new(AA_HANDLE, &[
            (0x0001, seq(&[uuid128(&AA_UUID)])),
            (0x0004, seq(&[seq(&[uuid16(0x0100)]), seq(&[uuid16(0x0003), u8de(AA_CHANNEL)])])),
            (0x0005, seq(&[uuid16(0x1002)])),
            (0x0100, text("AA Wireless")),
        ]),
        Record::new(HEADSET_HANDLE, &[
            (0x0001, seq(&[uuid16(0x1108), uuid16(0x1203)])),
            (0x0004, seq(&[seq(&[uuid16(0x0100)]), seq(&[uuid16(0x0003), u8de(HEADSET_CHANNEL)])])),
            (0x0009, seq(&[seq(&[uuid16(0x1108), u16de(0x0102)])])),
            (0x0100, text("Headset")),
            (0x0302, boolean(false)), // RemoteAudioVolumeControl
        ]),
    ]
}

/// The records wcpd serves: iAP2 first, then Android Auto's when it is on.
pub fn all_records(iap2_channel: u8, android: bool) -> Vec<Record> {
    let mut r = vec![sdp::iap2_record(iap2_channel)];
    if android {
        r.extend(records());
    }
    r
}

// ---- protobuf, the little needed --------------------------------------------------------------------------

fn varint(out: &mut Vec<u8>, mut v: u64) {
    loop {
        let b = (v & 0x7f) as u8;
        v >>= 7;
        if v == 0 {
            out.push(b);
            return;
        }
        out.push(b | 0x80);
    }
}
fn pb_str(out: &mut Vec<u8>, field: u32, s: &str) {
    varint(out, (field as u64) << 3 | 2);
    varint(out, s.len() as u64);
    out.extend_from_slice(s.as_bytes());
}
fn pb_int(out: &mut Vec<u8>, field: u32, v: u64) {
    varint(out, (field as u64) << 3);
    varint(out, v);
}

#[derive(Debug, PartialEq)]
pub enum Field {
    Int(u64),
    Bytes(Vec<u8>),
}

/// A message's fields in order; None for a malformed body.
pub fn fields(mut b: &[u8]) -> Option<Vec<(u32, Field)>> {
    fn rd(b: &mut &[u8]) -> Option<u64> {
        let mut v = 0u64;
        for i in 0..10 {
            let x = *b.first()?;
            *b = &b[1..];
            v |= ((x & 0x7f) as u64) << (7 * i);
            if x & 0x80 == 0 {
                return Some(v);
            }
        }
        None
    }
    let mut out = Vec::new();
    while !b.is_empty() {
        let key = rd(&mut b)?;
        let (num, wt) = ((key >> 3) as u32, key & 7);
        match wt {
            0 => out.push((num, Field::Int(rd(&mut b)?))),
            2 => {
                let n = rd(&mut b)? as usize;
                if n > b.len() {
                    return None;
                }
                out.push((num, Field::Bytes(b[..n].to_vec())));
                b = &b[n..];
            }
            1 => b = b.get(8..)?,
            5 => b = b.get(4..)?,
            _ => return None,
        }
    }
    Some(out)
}

/// A field as a signed 32-bit value (statuses are negative on errors).
pub fn int_field(b: &[u8], num: u32) -> Option<i32> {
    fields(b)?.into_iter().find_map(|(n, f)| match f { Field::Int(v) if n == num => Some(v as i64 as i32), _ => None })
}

pub fn frame(id: u16, body: &[u8]) -> Vec<u8> {
    let mut f = (body.len() as u16).to_be_bytes().to_vec();
    f.extend_from_slice(&id.to_be_bytes());
    f.extend_from_slice(body);
    f
}

pub fn start_request(ip: &str, port: u16) -> Vec<u8> {
    let mut b = Vec::new();
    pb_str(&mut b, 1, ip);
    pb_int(&mut b, 2, port as u64);
    frame(START_REQUEST, &b)
}

pub fn info_response(w: &Wifi) -> Vec<u8> {
    let mut b = Vec::new();
    pb_str(&mut b, 1, &w.ssid);
    pb_str(&mut b, 2, &w.psk);
    pb_str(&mut b, 3, &w.bssid);
    pb_int(&mut b, 4, WPA2_PERSONAL);
    pb_int(&mut b, 5, ACCESS_POINT_STATIC);
    frame(INFO_RESPONSE, &b)
}

/// Whole frames out of a byte stream.
#[derive(Default)]
pub struct Frames(Vec<u8>);

impl Frames {
    pub fn push(&mut self, d: &[u8]) {
        self.0.extend_from_slice(d);
    }
    pub fn next(&mut self) -> Option<(u16, Vec<u8>)> {
        if self.0.len() < 4 {
            return None;
        }
        let n = u16::from_be_bytes([self.0[0], self.0[1]]) as usize;
        if self.0.len() < 4 + n {
            return None;
        }
        let id = u16::from_be_bytes([self.0[2], self.0[3]]);
        let body = self.0[4..4 + n].to_vec();
        self.0.drain(..4 + n);
        Some((id, body))
    }
}

// ---- the setup --------------------------------------------------------------------------------------------

#[derive(Clone, Debug)]
pub struct Wifi {
    pub ssid: String,
    pub psk: String,
    /// The access point's MAC, "aa:bb:cc:dd:ee:ff".
    pub bssid: String,
    pub ip: String,
    pub port: u16,
}

#[derive(Debug, Default, PartialEq)]
pub struct Outcome {
    pub info_sent: bool,
    pub start_status: Option<i32>,
    pub connect_status: Option<i32>,
}

pub trait Link {
    /// Ok(None): nothing within `ms`; Ok(Some(0)): closed.
    fn recv(&mut self, buf: &mut [u8], ms: i32) -> io::Result<Option<usize>>;
    fn send(&mut self, d: &[u8]) -> io::Result<()>;
}

impl Link for File {
    fn recv(&mut self, buf: &mut [u8], ms: i32) -> io::Result<Option<usize>> {
        use std::os::fd::AsRawFd;
        let mut p = libc::pollfd { fd: self.as_raw_fd(), events: libc::POLLIN, revents: 0 };
        let n = unsafe { libc::poll(&mut p, 1, ms) };
        if n < 0 {
            let e = io::Error::last_os_error();
            return if e.kind() == io::ErrorKind::Interrupted { Ok(None) } else { Err(e) };
        }
        if n == 0 {
            return Ok(None);
        }
        self.read(buf).map(Some)
    }
    fn send(&mut self, d: &[u8]) -> io::Result<()> {
        self.write_all(d)
    }
}

/// Run the setup on a connection from the phone, then answer its pings until it closes the link or `stop`.
/// `joined` is called once, when the phone reports it is on the access point.
pub fn setup<L: Link>(l: &mut L, w: &Wifi, stop: &AtomicBool, mut note: impl FnMut(&str), mut joined: impl FnMut()) -> io::Result<Outcome> {
    let mut out = Outcome::default();
    l.send(&start_request(&w.ip, w.port))?;
    note(&format!("sent WifiStartRequest ({}:{})", w.ip, w.port));
    let mut frames = Frames::default();
    let mut buf = [0u8; 2048];
    let mut last = Instant::now();
    while !stop.load(Ordering::Relaxed) {
        match l.recv(&mut buf, 250)? {
            Some(0) => {
                note("the phone closed the link");
                return Ok(out);
            }
            Some(n) => {
                frames.push(&buf[..n]);
                last = Instant::now();
            }
            None if out.connect_status.is_none() && last.elapsed() > SETUP_IDLE => {
                note("no answer from the phone");
                return Ok(out);
            }
            None => {}
        }
        while let Some((id, body)) = frames.next() {
            match id {
                INFO_REQUEST => {
                    l.send(&info_response(w))?;
                    out.info_sent = true;
                    note(&format!("sent WifiInfoResponse (network {}, BSSID {})", w.ssid, w.bssid));
                }
                START_RESPONSE => {
                    out.start_status = int_field(&body, 3).or(Some(0));
                    note(&format!("WifiStartResponse: status {}", out.start_status.unwrap_or(0)));
                }
                CONNECT_STATUS => {
                    let first = out.connect_status.is_none();
                    out.connect_status = int_field(&body, 1).or(Some(0));
                    if first && out.connect_status == Some(0) {
                        joined();
                    }
                    note(&format!("WifiConnectStatus: status {}{}", out.connect_status.unwrap_or(0),
                        if out.connect_status == Some(0) { " (on the access point)" } else { "" }));
                }
                PING_REQUEST => l.send(&frame(PING_RESPONSE, &body))?,
                VERSION_RESPONSE => note(&format!("WifiVersionResponse: status {:?}", int_field(&body, 4))),
                CONNECTION_REJECTION => note(&format!("WifiConnectionRejection: reason {:?}", int_field(&body, 1))),
                _ => note(&format!("message {id} ({} bytes) not used", body.len())),
            }
        }
    }
    Ok(out)
}

// ---- the set-up link ---------------------------------------------------------------------------------------

/// The open Android Auto set-up link: one at a time. Which phone is nudged, and when, is the broker's (broker.rs
/// `plan`); this keeps the link and when each phone's set-up last arrived, for the nudge's wait.
#[derive(Default)]
pub struct Phones {
    /// The session whose set-up link is open, and its stop flag.
    active: Mutex<Option<(u64, Arc<AtomicBool>)>>,
    arrivals: Mutex<HashMap<[u8; 6], Instant>>,
}

impl Phones {
    /// A set-up link is open.
    pub fn busy(&self) -> bool {
        self.active.lock().unwrap().is_some()
    }

    /// Close the set-up link of session `sid` (the screen chose another phone, or its time ran out).
    pub fn stop_if(&self, sid: u64) {
        if let Some((s, stop)) = &*self.active.lock().unwrap() {
            if *s == sid {
                stop.store(true, Ordering::Relaxed);
            }
        }
    }

    /// Did the phone open its set-up after `since`, by `until`?
    pub fn wait_arrival_since(&self, a: &[u8; 6], since: Instant, until: Instant) -> bool {
        loop {
            if self.arrivals.lock().unwrap().get(a).is_some_and(|t| *t >= since) {
                return true;
            }
            if Instant::now() >= until {
                return false;
            }
            std::thread::sleep(Duration::from_millis(100));
        }
    }
}

/// Serve the "AA Wireless" channel: one phone's set-up at a time, under the broker.
pub fn serve(wifi: Wifi, hub: Arc<crate::ui::Hub>) {
    let l = loop {
        match crate::bt::listen(AA_CHANNEL) {
            Ok(l) => break l,
            Err(e) => {
                log(&format!("RFCOMM listen on channel {AA_CHANNEL} failed: {e}"));
                std::thread::sleep(Duration::from_secs(5));
            }
        }
    };
    loop {
        match crate::bt::accept(&l) {
            Ok((f, Some(peer))) => take(f, peer, &wifi, &hub),
            Ok((_, None)) => log("a set-up link without a peer address: closed"),
            Err(e) => {
                log(&format!("RFCOMM accept on channel {AA_CHANNEL} failed: {e}"));
                std::thread::sleep(Duration::from_secs(1));
            }
        }
    }
}

/// A phone's set-up link: closed while another set-up runs and whenever the broker does not let the phone in (another
/// phone in use, another one chosen on the screen, Disconnect, the radio off); else the set-up runs on its own thread.
pub fn take(f: File, peer: [u8; 6], wifi: &Wifi, hub: &Arc<crate::ui::Hub>) {
    let who = crate::phones::fmt_addr(&peer);
    if hub.aa.busy() {
        log(&format!("{who} refused: another phone's set-up runs"));
        return;
    }
    let Some(sid) = hub.link_in(peer, crate::broker::Link::AaSetup, true) else { return };
    hub.aa.arrivals.lock().unwrap().insert(peer, Instant::now());
    log(&format!("{who} opened the Android Auto setup"));
    let stop = Arc::new(AtomicBool::new(false));
    *hub.aa.active.lock().unwrap() = Some((sid, stop.clone()));
    let (wifi, hub) = (wifi.clone(), hub.clone());
    std::thread::spawn(move || {
        let mut f = f;
        match setup(&mut f, &wifi, &stop, |m| log(&format!("{who}: {m}")), || hub.aa_joined(sid)) {
            Ok(o) => log(&format!("{who}: setup link closed ({o:?})")),
            Err(e) => log(&format!("{who}: setup link error: {e}")),
        }
        *hub.aa.active.lock().unwrap() = None;
        hub.aa_setup_ended(sid);
    });
}

/// The access point's MAC as the phone expects it.
pub fn bssid(iface: &str) -> Option<String> {
    let s = std::fs::read_to_string(format!("/sys/class/net/{iface}/address")).ok()?;
    let s = s.trim().to_lowercase();
    (s.len() == 17).then_some(s)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::VecDeque;

    fn wifi() -> Wifi {
        Wifi { ssid: "RCD330-1234".into(), psk: "0123456789abcdef".into(), bssid: "aa:bb:cc:dd:ee:ff".into(), ip: "192.168.43.1".into(), port: 5288 }
    }

    /// Canonical protobuf, as LIVI's prost builders (livi-aa/src/wpp.rs) write the same messages.
    #[test]
    fn the_messages_are_livis() {
        let f = start_request("10.10.0.1", 5277);
        assert_eq!(&f[..4], &[0x00, 0x0e, 0x00, 0x01]);
        assert_eq!(&f[4..], &[0x0a, 0x09, b'1', b'0', b'.', b'1', b'0', b'.', b'0', b'.', b'1', 0x10, 0x9d, 0x29]);
        let f = info_response(&Wifi { ssid: "LIVI".into(), psk: "secret123".into(), bssid: "aa:bb:cc:dd:ee:ff".into(), ..wifi() });
        assert_eq!(&f[2..4], &[0x00, 0x03]);
        assert!(f.ends_with(&[0x20, 0x08, 0x28, 0x00]), "WPA2 personal, static");
        let fs = fields(&f[4..]).unwrap();
        assert_eq!(fs[0], (1, Field::Bytes(b"LIVI".to_vec())));
        assert_eq!(fs[2], (3, Field::Bytes(b"aa:bb:cc:dd:ee:ff".to_vec())));
    }

    #[test]
    fn negative_statuses_read_back() {
        let mut b = Vec::new();
        pb_int(&mut b, 1, (-3i64) as u64); // WIFI_INCORRECT_CREDENTIALS
        assert_eq!(int_field(&b, 1), Some(-3));
        assert_eq!(int_field(&[0x08, 0x00], 1), Some(0));
        assert!(fields(&[0x0a, 0x05, 1]).is_none(), "a length past the end");
    }

    #[test]
    fn frames_split_and_joined() {
        let mut fr = Frames::default();
        let a = frame(INFO_REQUEST, &[]);
        let b = frame(PING_REQUEST, &[0x08, 0x01]);
        let all = [a.clone(), b.clone()].concat();
        fr.push(&all[..3]);
        assert!(fr.next().is_none());
        fr.push(&all[3..]);
        assert_eq!(fr.next(), Some((INFO_REQUEST, vec![])));
        assert_eq!(fr.next(), Some((PING_REQUEST, vec![0x08, 0x01])));
        assert!(fr.next().is_none());
    }

    /// A scripted phone: what it sends after each thing it receives.
    struct Phone {
        script: VecDeque<Vec<u8>>,
        got: Vec<(u16, Vec<u8>)>,
        inbox: VecDeque<u8>,
    }
    impl Link for Phone {
        fn recv(&mut self, buf: &mut [u8], _ms: i32) -> io::Result<Option<usize>> {
            if self.inbox.is_empty() {
                match self.script.pop_front() {
                    Some(m) => self.inbox.extend(m),
                    None => return Ok(Some(0)),
                }
            }
            let n = buf.len().min(self.inbox.len());
            for b in buf.iter_mut().take(n) {
                *b = self.inbox.pop_front().unwrap();
            }
            Ok(Some(n))
        }
        fn send(&mut self, d: &[u8]) -> io::Result<()> {
            let mut fr = Frames::default();
            fr.push(d);
            while let Some(f) = fr.next() {
                self.got.push(f);
            }
            Ok(())
        }
    }

    #[test]
    fn the_setup_as_a_phone_runs_it() {
        let mut status = Vec::new();
        pb_int(&mut status, 1, 0);
        let mut start = Vec::new();
        pb_str(&mut start, 1, "192.168.43.1");
        pb_int(&mut start, 3, 0);
        let mut p = Phone {
            script: VecDeque::from(vec![
                frame(INFO_REQUEST, &[]),
                frame(START_RESPONSE, &start),
                frame(PING_REQUEST, &[0x08, 0x2a]),
                frame(CONNECT_STATUS, &status),
            ]),
            got: Vec::new(),
            inbox: VecDeque::new(),
        };
        let stop = AtomicBool::new(false);
        let mut notes = Vec::new();
        let mut joined = 0;
        let o = setup(&mut p, &wifi(), &stop, |m| notes.push(m.to_string()), || joined += 1).unwrap();
        assert_eq!(o, Outcome { info_sent: true, start_status: Some(0), connect_status: Some(0) });
        assert_eq!(joined, 1, "told once the phone is on the access point");
        let ids: Vec<u16> = p.got.iter().map(|(i, _)| *i).collect();
        assert_eq!(ids, vec![START_REQUEST, INFO_RESPONSE, PING_RESPONSE]);
        assert_eq!(p.got[2].1, vec![0x08, 0x2a], "the ping echoed");
        let info = fields(&p.got[1].1).unwrap();
        assert_eq!(info[1], (2, Field::Bytes(b"0123456789abcdef".to_vec())));
        assert!(notes.iter().any(|n| n.contains("on the access point")));
    }

    #[test]
    fn records_find_android_auto_and_the_headset() {
        let recs = all_records(1, true);
        let pat = seq(&[uuid128(&AA_UUID)]);
        let hit = sdp::select(&recs, &pat);
        assert_eq!(hit.len(), 1);
        assert_eq!(hit[0].handle, AA_HANDLE);
        assert!(hit[0].attrs.windows(5).any(|w| w == [0x19, 0x00, 0x03, 0x08, AA_CHANNEL]));
        assert_eq!(sdp::select(&recs, &seq(&[uuid16(0x1108)]))[0].handle, HEADSET_HANDLE);
        // a public-browse search finds iAP2 and Android Auto, not the headset
        let browse: Vec<u32> = sdp::select(&recs, &seq(&[uuid16(0x1002)])).iter().map(|r| r.handle).collect();
        assert_eq!(browse, vec![sdp::IAP2_HANDLE, AA_HANDLE]);
        assert_eq!(all_records(1, false), vec![sdp::iap2_record(1)]);
    }
}
