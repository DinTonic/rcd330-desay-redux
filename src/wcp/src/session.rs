//! Transport-independent iAP2 accessory session: link framing, acknowledgement, retransmission and
//! the wireless CarPlay message flow. The same code runs over RFCOMM, the AirPlay iAP FIFOs and tests.
use crate::cluster::{self, Features};
use crate::proto::{self, AirPlayInfo, Ap};
use carplay_iap2_core::link::{self, Link};
use carplay_iap2_core::message::{group_one, parse_rejected_param_ids};
use std::collections::VecDeque;
use std::fs::File;
use std::io::{self, Read, Write};
use std::os::fd::AsRawFd;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

const CONTROL_SESSION: u8 = 1;
const RETRY_AFTER: Duration = Duration::from_secs(1);
const MAX_RETRIES: u32 = 20;
const HANDSHAKE_LIMIT: Duration = Duration::from_secs(120);
/// The phone's wireless CarPlay update came and its CarPlay request has not this long after: it waits on a question on
/// its own screen ("Use CarPlay?" after pairing). Car logs, every drive so far: at most 0.8 s from one to the other on a
/// known phone, 2.2 s and 5.4 s right after a pairing (the user reading the question).
pub const ASK_AFTER: Duration = Duration::from_secs(1);
const MAX_WIFI_BEFORE_TRANSPORT: u32 = 5;
const MAX_WIFI_AFTER_TRANSPORT: u32 = 2;

pub trait Transport {
    /// `Ok(None)` means nothing arrived within `ms`; `Ok(Some(0))` means the peer closed.
    fn recv(&mut self, buf: &mut [u8], ms: i32) -> io::Result<Option<usize>>;
    fn send(&mut self, data: &[u8]) -> io::Result<()>;
}

pub struct FdTransport {
    pub r: File,
    pub w: File,
}

impl Transport for FdTransport {
    fn recv(&mut self, buf: &mut [u8], ms: i32) -> io::Result<Option<usize>> {
        let mut p = libc::pollfd { fd: self.r.as_raw_fd(), events: libc::POLLIN, revents: 0 };
        let n = unsafe { libc::poll(&mut p, 1, ms) };
        if n < 0 {
            let e = io::Error::last_os_error();
            return if e.kind() == io::ErrorKind::Interrupted { Ok(None) } else { Err(e) };
        }
        if n == 0 {
            return Ok(None);
        }
        match self.r.read(buf) {
            Ok(n) => Ok(Some(n)),
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => Ok(None),
            Err(e) => Err(e),
        }
    }
    fn send(&mut self, data: &[u8]) -> io::Result<()> {
        self.w.write_all(data)
    }
}

pub trait Platform {
    fn certificate(&mut self) -> Result<Vec<u8>, String>;
    fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String>;
    fn start_airplay(&mut self) -> Result<AirPlayInfo, String>;
    /// The phone waits on a question on its own screen (ASK_AFTER), or no longer does (it asked for CarPlay, or the
    /// session ended): for the Phones screen's "Check your iPhone".
    fn phone_asking(&mut self, _asking: bool) {}
}

pub struct Config {
    pub name: String,
    pub bt_mac: [u8; 6],
    pub ap: Ap,
    /// Route guidance and now playing for the cluster (cluster.rs), in the session inside AirPlay.
    pub cluster: cluster::Settings,
}

struct Pending {
    seq: u8,
    pkt: Vec<u8>,
    sent: Instant,
    tries: u32,
}

pub struct Session<'a, T: Transport, P: Platform> {
    t: &'a mut T,
    p: &'a mut P,
    cfg: &'a Config,
    link: Link,
    rx: Vec<u8>,
    pending: VecDeque<Pending>,
    last_seq: Option<u8>,
    identified: bool,
    retried_id: bool,
    transport_seen: bool,
    wifi_before: u32,
    wifi_after: u32,
    tunnel: bool,
    /// What the last identification declared for the cluster, and its datagrams while it holds.
    features: Features,
    cluster: Option<cluster::Link>,
    counts: cluster::Counts,
    auth_started: bool,
    auth_ok: bool,
    /// The phone asked for the access point before it was identified: answered once it is.
    wifi_pending: bool,
    cluster_started: bool,
    cluster_refused: bool,
    /// True once CarPlayStartSession has been sent.
    pub carplay_started: bool,
    /// When the phone's wireless CarPlay update came with no CarPlay request yet, and whether the phone has been
    /// reported as asking its user since (ASK_AFTER).
    asked_at: Option<Instant>,
    asking: bool,
    pub log: Box<dyn FnMut(&str) + 'a>,
}

/// True when `seq` is at or before `ack` in the 8-bit sequence space.
fn acked(seq: u8, ack: u8) -> bool {
    ack.wrapping_sub(seq) < 128
}

/// Take the next complete, header-valid packet out of a byte stream, resynchronising on garbage.
pub fn next_frame(rx: &mut Vec<u8>) -> Option<Vec<u8>> {
    loop {
        match rx.windows(2).position(|w| w == [link::SOP1, link::SOP2]) {
            Some(p) => {
                rx.drain(..p);
            }
            None => {
                let keep = usize::from(rx.last() == Some(&link::SOP1));
                let drop = rx.len() - keep;
                rx.drain(..drop);
                return None;
            }
        }
        if rx.len() < 9 {
            return None;
        }
        let n = usize::from(u16::from_be_bytes([rx[2], rx[3]]));
        if link::cks(&rx[..8]) != rx[8] || n < 9 {
            rx.drain(..1);
            continue;
        }
        if rx.len() < n {
            return None;
        }
        return Some(rx.drain(..n).collect());
    }
}

impl<'a, T: Transport, P: Platform> Session<'a, T, P> {
    pub fn new(t: &'a mut T, p: &'a mut P, cfg: &'a Config) -> Self {
        Session {
            t, p, cfg,
            link: Link::new(),
            rx: Vec::new(),
            pending: VecDeque::new(),
            last_seq: None,
            identified: false,
            retried_id: false,
            transport_seen: false,
            wifi_before: 0,
            wifi_after: 0,
            tunnel: false,
            features: Features::NONE,
            cluster: None,
            counts: cluster::Counts::default(),
            auth_started: false,
            auth_ok: false,
            wifi_pending: false,
            cluster_started: false,
            cluster_refused: false,
            carplay_started: false,
            asked_at: None,
            asking: false,
            log: Box::new(|m| println!("[iap2] {m}")),
        }
    }

    /// The second iAP2 session, carried inside AirPlay. It must not start CarPlay again.
    pub fn in_airplay_tunnel(mut self) -> Self {
        self.tunnel = true;
        self
    }

    fn note(&mut self, m: &str) {
        (self.log)(m);
    }

    fn track(&mut self, pkt: Vec<u8>) -> io::Result<()> {
        self.t.send(&pkt)?;
        self.pending.push_back(Pending { seq: pkt[5], pkt, sent: Instant::now(), tries: 0 });
        Ok(())
    }

    fn send_msg(&mut self, id: u16, body: &[u8]) -> io::Result<()> {
        let pkt = self.link.build_msg(CONTROL_SESSION, id, body);
        self.note(&format!("tx 0x{id:04X} ({} bytes)", body.len()));
        self.track(pkt)
    }

    fn send_wifi(&mut self) -> io::Result<()> {
        let (count, max) = if self.transport_seen {
            (&mut self.wifi_after, MAX_WIFI_AFTER_TRANSPORT)
        } else {
            (&mut self.wifi_before, MAX_WIFI_BEFORE_TRANSPORT)
        };
        if *count >= max {
            self.note("Wi-Fi configuration send limit reached");
            return Ok(());
        }
        *count += 1;
        let body = proto::wifi_config(&self.cfg.ap);
        self.send_msg(proto::WIFI_CONFIG, &body)
    }

    fn certificate(&mut self) -> Result<Vec<u8>, String> {
        self.auth_started = true;
        self.p.certificate()
    }

    /// The identification, with `features` for the cluster.
    fn send_identification(&mut self, exclude: &[u16], features: Features) -> io::Result<()> {
        self.features = features;
        if self.features.any() {
            self.note(&format!("identification with {} for the cluster", self.features.describe()));
            let path = self.cfg.cluster.target().unwrap_or_else(|| self.cfg.cluster.sock.clone());
            self.cluster.get_or_insert_with(|| cluster::Link::new(&path));
        }
        let b = proto::identification(&self.cfg.name, self.cfg.bt_mac, exclude, self.features);
        self.send_msg(proto::ID_INFO, &b)
    }

    /// StartRouteGuidanceUpdates, then StartNowPlayingUpdates, once identified with them and authenticated
    /// (or identified, when this session had no authentication).
    fn start_cluster(&mut self) -> io::Result<()> {
        if !self.features.nav || !self.identified || (self.auth_started && !self.auth_ok) || self.cluster_started {
            return Ok(());
        }
        self.cluster_started = true;
        self.send_msg(cluster::START_RG, &cluster::start_route_guidance())?;
        self.notify(4, &[]);
        if self.features.np {
            self.send_msg(cluster::START_NP, &cluster::start_now_playing())?;
            self.notify(6, &[]);
        }
        Ok(())
    }

    fn notify(&self, kind: u8, data: &[u8]) {
        if let Some(l) = &self.cluster {
            l.notify(kind, data);
        }
    }

    /// A message for the cluster: passed on as it is, the first three of each kind logged in full.
    fn forward(&mut self, id: u16, payload: &[u8]) {
        let data = cluster::message_data(payload);
        if self.counts.add(id) {
            let shown = &data[..data.len().min(160)];
            self.note(&format!("rx 0x{id:04X} for the cluster ({} bytes) {}", data.len(), crate::control::hex(shown)));
        }
        self.notify(1, data);
    }

    /// The identification declared the cluster's messages and the phone rejected it: they take the blame
    /// (cluster.rs) and it goes out again at once without them.
    fn rejected_with_cluster(&mut self, rejected: &[u16]) -> io::Result<()> {
        let declared = self.features;
        let ex = cluster::others(rejected);
        if cluster::blames_features(rejected) {
            let why = format!("the iPhone rejected the identification with {} (parameters {rejected:?})", declared.describe());
            let flag = self.cfg.cluster.reject(declared, &why);
            self.note(&format!("{why}; again without them, and {} keeps {} off", flag.display(),
                if declared.np { "now playing" } else { "them" }));
            self.notify(if declared.np { 7 } else { 5 }, &[]);
        } else {
            self.note(&format!("identification rejected ({rejected:?}), not for the cluster; again without it and those"));
        }
        if !ex.is_empty() {
            self.retried_id = true; // the one retry wcpd makes for its own parameters
        }
        self.cluster = None;
        self.cluster_refused = true;
        self.send_identification(&ex, Features::NONE)
    }

    /// The end of the session: the cluster's last word.
    fn cluster_down(&mut self) {
        if let Some(l) = self.cluster.take() {
            if l.up {
                l.notify(3, &[]);
                (self.log)(&self.counts.line());
            }
        }
    }

    fn handle(&mut self, id: u16, body: &[u8]) -> io::Result<bool> {
        self.note(&format!("rx 0x{id:04X} ({} bytes)", body.len()));
        // The phone's wireless CarPlay status messages: on the radio, runs where 0x4300 never came
        // ("Could not connect") and the one where it did differed only in these, so keep their flags. Not their
        // identifiers: 0x4300 and 0x4E0E carry the phone's Bluetooth address and USB serial (proto::param_summary).
        if matches!(id, proto::CP_AVAILABLE | proto::WIRELESS_UPDATE | proto::TRANSPORT_ID) {
            self.note(&format!("  parameters {}", proto::param_summary(body)));
        }
        match id {
            proto::REQ_CERT => match self.certificate() {
                Ok(c) => self.send_msg(proto::CERT, &group_one(0, &c))?,
                Err(e) => {
                    self.note(&format!("certificate failed: {e}"));
                    return Ok(false);
                }
            },
            proto::REQ_SIGN => {
                let challenge = proto::find_param(body, 0).unwrap_or(&[]).to_vec();
                match self.p.sign(&challenge) {
                    Ok(s) => self.send_msg(proto::SIGN, &group_one(0, &s))?,
                    Err(e) => {
                        self.note(&format!("signature failed: {e}"));
                        return Ok(false);
                    }
                }
            }
            proto::AUTH_OK => {
                self.note("authentication accepted");
                self.auth_ok = true;
                self.start_cluster()?;
            }
            proto::AUTH_FAILED => {
                self.note("authentication rejected by phone");
                return Ok(false);
            }
            proto::START_ID => {
                // the cluster's messages: only inside AirPlay, and never again in a session that refused them
                let f = if self.tunnel && !self.cluster_refused { self.cfg.cluster.wanted() } else { Features::NONE };
                self.send_identification(&[], f)?;
            }
            proto::ID_ACCEPTED => {
                self.identified = true;
                self.note("identification accepted");
                if std::mem::take(&mut self.wifi_pending) {
                    self.send_wifi()?;
                }
                if self.features.any() {
                    if let Some(l) = &mut self.cluster {
                        l.up = true;
                    }
                    self.notify(2, &[]);
                    self.start_cluster()?;
                }
                // Start the receiver now so its Bonjour details are ready for 0x4301.
                if !self.tunnel {
                    if let Err(e) = self.p.start_airplay() {
                        self.note(&format!("AirPlay not ready yet: {e}"));
                    }
                }
            }
            proto::ID_REJECTED if self.features.any() => {
                let rejected = parse_rejected_param_ids(body);
                self.rejected_with_cluster(&rejected)?;
            }
            proto::ID_REJECTED => {
                if self.retried_id {
                    self.note("identification rejected twice");
                    return Ok(false);
                }
                self.retried_id = true;
                let ex = parse_rejected_param_ids(body);
                self.note(&format!("identification rejected, removing {ex:?}"));
                self.send_identification(&ex, Features::NONE)?;
            }
            proto::CP_AVAILABLE if self.tunnel => {}
            proto::WIRELESS_UPDATE if !self.tunnel && !self.carplay_started && self.asked_at.is_none() => {
                self.asked_at = Some(Instant::now());
            }
            proto::CP_AVAILABLE => {
                self.answered();
                match self.p.start_airplay() {
                    Ok(info) => {
                        let b = proto::start_session(&self.cfg.ap, &info);
                        self.send_msg(proto::CP_START, &b)?;
                        self.carplay_started = true;
                    }
                    Err(e) => self.note(&format!("cannot start AirPlay: {e}")),
                }
            }
            // The access point's password goes only to an identified phone: a device that pairs and asks at once
            // gets nothing.
            proto::REQ_WIFI | proto::TRANSPORT_ID => {
                if id == proto::TRANSPORT_ID {
                    self.transport_seen = true;
                }
                if self.identified {
                    self.send_wifi()?;
                } else {
                    self.wifi_pending = true;
                    self.note("Wi-Fi details held until the phone is identified");
                }
            }
            _ => {}
        }
        Ok(true)
    }

    fn on_frame(&mut self, f: &[u8]) -> io::Result<bool> {
        let Some(r) = self.link.parse(f) else {
            self.note("dropped packet with a bad checksum");
            return Ok(true);
        };
        if r.ctl & link::CTL_ACK != 0 {
            self.pending.retain(|p| !acked(p.seq, r.ack));
        }
        if r.is_syn_ack() {
            self.note("link up");
            let a = self.link.build_ack();
            self.t.send(&a)?;
            return Ok(true);
        }
        if r.payload.is_empty() {
            return Ok(true);
        }
        let a = self.link.build_ack();
        self.t.send(&a)?;
        if self.last_seq == Some(r.seq) {
            return Ok(true); // retransmission of a packet already handled
        }
        self.last_seq = Some(r.seq);
        if r.sess != CONTROL_SESSION {
            return Ok(true);
        }
        let Some(id) = link::parse_msg_id(&r.payload) else { return Ok(true) };
        let end = r.payload.len() - 1; // Rx.payload keeps its trailing checksum byte
        if self.features.takes(id) {
            self.forward(id, &r.payload[..end]);
            return Ok(true);
        }
        let body = r.payload[6..end].to_vec();
        self.handle(id, &body)
    }

    fn retransmit(&mut self) -> io::Result<bool> {
        let Some(p) = self.pending.front_mut() else { return Ok(true) };
        if p.sent.elapsed() < RETRY_AFTER {
            return Ok(true);
        }
        p.tries += 1;
        if p.tries > MAX_RETRIES {
            return Ok(false);
        }
        p.sent = Instant::now();
        let pkt = p.pkt.clone();
        self.t.send(&pkt)?;
        Ok(true)
    }

    pub fn run(&mut self, stop: &AtomicBool) -> io::Result<()> {
        let r = self.run_link(stop);
        self.cluster_down();
        if std::mem::take(&mut self.asking) {
            self.p.phone_asking(false);
        }
        r
    }

    /// The phone asked for CarPlay: no longer waiting on its user.
    fn answered(&mut self) {
        if let Some(t) = self.asked_at.take() {
            if std::mem::take(&mut self.asking) {
                self.note(&format!("the phone's user answered: CarPlay asked for {:.1} s after its wireless update", t.elapsed().as_secs_f32()));
                self.p.phone_asking(false);
            }
        }
    }

    /// ASK_AFTER since the phone's wireless update with no CarPlay request: it shows its user a question.
    fn check_asking(&mut self) {
        if !self.asking && self.asked_at.is_some_and(|t| t.elapsed() >= ASK_AFTER) {
            self.asking = true;
            self.note("the phone asks its user (no CarPlay request 1 s after its wireless update): \"Check your iPhone\" on the screen");
            self.p.phone_asking(true);
        }
    }

    fn run_link(&mut self, stop: &AtomicBool) -> io::Result<()> {
        self.t.send(&link::DETECT)?;
        if self.tunnel {
            // The stock bridge forwards each FIFO read as one AirPlay message; keep packets apart.
            std::thread::sleep(Duration::from_millis(50));
        }
        let syn = self.link.build_syn(&link::SYN_PARAMS);
        self.track(syn)?;
        let started = Instant::now();
        let mut buf = [0u8; 8192];
        while !stop.load(Ordering::Relaxed) {
            if !self.identified && started.elapsed() > HANDSHAKE_LIMIT {
                self.note("handshake timed out");
                return Ok(());
            }
            match self.t.recv(&mut buf, 250)? {
                Some(0) => {
                    self.note("peer closed");
                    return Ok(());
                }
                Some(n) => self.rx.extend_from_slice(&buf[..n]),
                None => {}
            }
            while let Some(f) = next_frame(&mut self.rx) {
                if !self.on_frame(&f)? {
                    return Ok(());
                }
            }
            self.check_asking();
            if !self.retransmit()? {
                self.note("peer stopped acknowledging");
                return Ok(());
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::proto::*;
    use std::os::fd::OwnedFd;
    use std::os::unix::net::UnixStream;

    struct Fake;
    impl Platform for Fake {
        fn certificate(&mut self) -> Result<Vec<u8>, String> { Ok(vec![0xCE; 900]) }
        fn sign(&mut self, c: &[u8]) -> Result<Vec<u8>, String> {
            assert_eq!(c.len(), 20);
            Ok(vec![0x51; 128])
        }
        fn start_airplay(&mut self) -> Result<AirPlayInfo, String> {
            Ok(AirPlayInfo { port: 7000, device_id: "AA:BB".into(), public_key: "ab".into(), source_version: "280.33.11".into(), gen: None })
        }
    }

    fn file(s: UnixStream) -> File { File::from(OwnedFd::from(s)) }

    /// Fake, telling what phone_asking says.
    struct Asking(std::sync::mpsc::Sender<bool>);
    impl Platform for Asking {
        fn certificate(&mut self) -> Result<Vec<u8>, String> { Fake.certificate() }
        fn sign(&mut self, c: &[u8]) -> Result<Vec<u8>, String> { Fake.sign(c) }
        fn start_airplay(&mut self) -> Result<AirPlayInfo, String> { Fake.start_airplay() }
        fn phone_asking(&mut self, asking: bool) { let _ = self.0.send(asking); }
    }

    /// The phone's wireless CarPlay update, then its CarPlay request ASK_AFTER or more later: reported as asking its
    /// user ("Use CarPlay?" after pairing: 5.4 s in the car), then as answered. A known phone asks at once: nothing.
    #[test]
    fn a_phone_slow_to_ask_for_carplay_is_asking_its_user() {
        for wait in [Duration::ZERO, ASK_AFTER + Duration::from_millis(400)] {
            let (a, b) = UnixStream::pair().unwrap();
            let (tx, rx) = std::sync::mpsc::channel();
            let cfg = Config {
                name: "Car".into(),
                bt_mac: [1, 2, 3, 4, 5, 6],
                ap: Ap { ssid: "S".into(), psk: "password".into(), channel: 36, ips: vec!["192.168.43.1".into()] },
                cluster: cluster::Settings::off(),
            };
            let t = std::thread::spawn(move || {
                let mut x = FdTransport { r: file(a.try_clone().unwrap()), w: file(a) };
                let stop = AtomicBool::new(false);
                let mut p = Asking(tx);
                Session::new(&mut x, &mut p, &cfg).run(&stop).unwrap();
            });
            b.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
            let mut ph = Phone { s: b, l: Link::new(), rx: Vec::new() };
            let syn = ph.frame();
            ph.l.peer_seq = syn[5];
            let mut h = vec![link::SOP1, link::SOP2, 0, 9, 0xC0, 0x40, syn[5], 0];
            h.push(link::cks(&h));
            ph.l.my_seq = 0x41;
            ph.s.write_all(&h).unwrap();
            ph.send(AUTH_OK, &[]);
            ph.send(START_ID, &[]);
            assert_eq!(ph.msg().0, ID_INFO);
            ph.send(ID_ACCEPTED, &[]);
            ph.send(REQ_WIFI, &[]);
            assert_eq!(ph.msg().0, WIFI_CONFIG);
            ph.send(WIRELESS_UPDATE, &[0x00, 0x05, 0x00, 0x00, 0x01]);
            std::thread::sleep(wait);
            ph.send(CP_AVAILABLE, &[]);
            assert_eq!(ph.msg().0, CP_START);
            drop(ph);
            t.join().unwrap();
            let got: Vec<bool> = rx.try_iter().collect();
            if wait.is_zero() {
                assert!(got.is_empty(), "{got:?}");
            } else {
                assert_eq!(got, vec![true, false]);
            }
        }
    }

    struct Phone { s: UnixStream, l: Link, rx: Vec<u8> }
    impl Phone {
        fn frame(&mut self) -> Vec<u8> {
            let mut b = [0u8; 4096];
            loop {
                if let Some(f) = next_frame(&mut self.rx) { return f; }
                let n = self.s.read(&mut b).unwrap();
                assert!(n > 0, "accessory closed");
                self.rx.extend_from_slice(&b[..n]);
            }
        }
        /// Next control message, skipping bare acknowledgements.
        fn msg(&mut self) -> (u16, Vec<u8>) {
            loop {
                let f = self.frame();
                let r = self.l.parse(&f).expect("valid packet");
                if r.payload.is_empty() { continue; }
                let a = self.l.build_ack();
                self.s.write_all(&a).unwrap();
                let id = link::parse_msg_id(&r.payload).unwrap();
                return (id, r.payload[6..r.payload.len() - 1].to_vec());
            }
        }
        fn send(&mut self, id: u16, body: &[u8]) {
            let p = self.l.build_msg(1, id, body);
            self.s.write_all(&p).unwrap();
        }
    }

    #[test]
    fn frames_survive_splitting_and_noise() {
        let mut l = Link::new();
        let p = l.build_msg(1, 0x1234, b"abc");
        let mut rx = vec![0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10, 0x00];
        rx.extend_from_slice(&p[..5]);
        assert!(next_frame(&mut rx).is_none());
        rx.extend_from_slice(&p[5..]);
        assert_eq!(next_frame(&mut rx).unwrap(), p);
        assert!(rx.is_empty());
    }

    #[test]
    fn fifo_style_transport_carries_bytes() {
        let (a, b) = UnixStream::pair().unwrap();
        let mut t = FdTransport { r: file(a.try_clone().unwrap()), w: file(a) };
        let mut peer = b;
        assert!(t.recv(&mut [0u8; 8], 10).unwrap().is_none());
        peer.write_all(b"iap").unwrap();
        let mut buf = [0u8; 8];
        assert_eq!(t.recv(&mut buf, 1000).unwrap(), Some(3));
        t.send(b"ok").unwrap();
        let mut r = [0u8; 2];
        peer.read_exact(&mut r).unwrap();
        assert_eq!(&r, b"ok");
    }

    #[test]
    fn sequence_comparison_wraps() {
        assert!(acked(255, 1));
        assert!(!acked(2, 1));
    }

    /// A session on one end of a socket pair, in its own thread, and the phone on the other, link up.
    fn start(cluster: cluster::Settings, tunnel: bool) -> (Phone, std::thread::JoinHandle<()>) {
        let (a, b) = UnixStream::pair().unwrap();
        let cfg = Config {
            name: "Car".into(),
            bt_mac: [1, 2, 3, 4, 5, 6],
            ap: Ap { ssid: "S".into(), psk: "password".into(), channel: 36, ips: vec!["192.168.43.1".into()] },
            cluster,
        };
        let t = std::thread::spawn(move || {
            let mut x = FdTransport { r: file(a.try_clone().unwrap()), w: file(a) };
            let stop = AtomicBool::new(false);
            let mut p = Fake;
            let s = Session::new(&mut x, &mut p, &cfg);
            let mut s = if tunnel { s.in_airplay_tunnel() } else { s };
            let _ = s.run(&stop); // a phone that closes with acknowledgements unread resets the link
            drop(s);
        });
        b.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        let mut ph = Phone { s: b, l: Link::new(), rx: Vec::new() };
        let syn = ph.frame();
        assert_eq!(syn[4], link::CTL_SYN);
        ph.l.peer_seq = syn[5];
        let mut h = vec![link::SOP1, link::SOP2, 0, 9, 0xC0, 0x40, syn[5], 0];
        h.push(link::cks(&h));
        ph.l.my_seq = 0x41;
        ph.s.write_all(&h).unwrap();
        (ph, t)
    }

    /// Authentication, then the identification the accessory sends.
    fn authenticate_and_identify(ph: &mut Phone) -> Vec<u8> {
        ph.send(REQ_CERT, &[]);
        assert_eq!(ph.msg().0, CERT);
        ph.send(REQ_SIGN, &group_one(0, &[7; 20]));
        assert_eq!(ph.msg().0, SIGN);
        ph.send(AUTH_OK, &[]);
        ph.send(START_ID, &[]);
        let (id, body) = ph.msg();
        assert_eq!(id, ID_INFO);
        body
    }

    /// A listener for the cluster's datagrams in a new folder, which also holds the rejection flags.
    fn listener(tag: &str) -> (std::path::PathBuf, std::os::unix::net::UnixDatagram, cluster::Settings) {
        let d = std::env::temp_dir().join(format!("wcp-session-{tag}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&d).unwrap();
        let rx = std::os::unix::net::UnixDatagram::bind(d.join("cpnav.sock")).unwrap();
        rx.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        let s = cluster::Settings { on: true, now_playing: true, sock: d.join("cluster.sock"), fallback: d.join("cpnav.sock"), state: d.clone() };
        (d, rx, s)
    }

    fn datagram(rx: &std::os::unix::net::UnixDatagram) -> Vec<u8> {
        let mut b = [0u8; 1024];
        let n = rx.recv(&mut b).expect("a datagram");
        b[..n].to_vec()
    }

    #[test]
    fn inside_airplay_the_cluster_gets_route_guidance_and_now_playing() {
        let (d, rx, settings) = listener("tunnel");
        let (mut ph, t) = start(settings, true);
        let id = authenticate_and_identify(&mut ph);
        assert!(find_param(&id, 30).is_some(), "the RouteGuidanceDisplayComponent");
        assert!(find_param(&id, 6).unwrap().ends_with(&[0x52, 0x00, 0x52, 0x03, 0x50, 0x00, 0x50, 0x02]));
        ph.send(ID_ACCEPTED, &[]);
        let (m, body) = ph.msg();
        assert_eq!((m, body), (cluster::START_RG, cluster::start_route_guidance()));
        let (m, body) = ph.msg();
        assert_eq!((m, body), (cluster::START_NP, cluster::start_now_playing()));
        assert_eq!(datagram(&rx), vec![2, cluster::LINK], "identified with route guidance");
        assert_eq!(datagram(&rx), vec![4, cluster::LINK], "0x5200 sent");
        assert_eq!(datagram(&rx), vec![6, cluster::LINK], "0x5000 sent");
        // RouteGuidanceUpdate: state 1, 12300 m; then NowPlayingUpdate: title "Song" (the wired path's test values)
        ph.send(cluster::RG_UPDATE, &[0x00, 0x05, 0x00, 0x01, 0x01, 0x00, 0x08, 0x00, 0x07, 0x00, 0x00, 0x30, 0x0c]);
        assert_eq!(datagram(&rx), [&[1, cluster::LINK][..], &[0x00, 0x13, 0x52, 0x01, 0x00, 0x05, 0x00, 0x01, 0x01, 0x00,
            0x08, 0x00, 0x07, 0x00, 0x00, 0x30, 0x0c]].concat());
        ph.send(cluster::NP_UPDATE, &[0x00, 0x0d, 0x00, 0x00, 0x00, 0x09, 0x00, 0x01, b'S', b'o', b'n', b'g', 0]);
        assert_eq!(datagram(&rx), [&[1, cluster::LINK][..], &[0x00, 0x13, 0x50, 0x01, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x09,
            0x00, 0x01, b'S', b'o', b'n', b'g', 0]].concat());
        drop(ph);
        t.join().unwrap();
        assert_eq!(datagram(&rx), vec![3, cluster::LINK], "link down when the session ends");
        assert!(!d.join(cluster::NP_REJECTED).exists() && !d.join(cluster::NAV_REJECTED).exists());
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn a_rejection_inside_airplay_falls_back_to_the_own_identification() {
        let (d, rx, settings) = listener("reject");
        let (mut ph, t) = start(settings.clone(), true);
        let first = authenticate_and_identify(&mut ph);
        assert!(find_param(&first, 30).is_some());
        ph.send(ID_REJECTED, &[0x00, 0x04, 0x00, 30]);
        let (m, again) = ph.msg();
        assert_eq!(m, ID_INFO, "the identification again, at once");
        assert_eq!(again, proto::identification("Car", [1, 2, 3, 4, 5, 6], &[], Features::NONE), "wcpd's own");
        assert_eq!(datagram(&rx), vec![7, cluster::LINK], "rejected with now playing declared");
        assert!(d.join(cluster::NP_REJECTED).exists());
        ph.send(ID_ACCEPTED, &[]);
        ph.send(REQ_WIFI, &[]);
        assert_eq!(ph.msg().0, WIFI_CONFIG, "no 0x5200 after the fallback");
        drop(ph);
        t.join().unwrap();
        rx.set_read_timeout(Some(Duration::from_millis(200))).unwrap();
        assert!(rx.recv(&mut [0u8; 16]).is_err(), "never up, so no link down");
        assert_eq!(settings.wanted(), Features { nav: true, np: false }, "route guidance alone next time");
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn a_rejection_of_other_parameters_keeps_the_cluster_flags_clear() {
        let (d, _rx, settings) = listener("other");
        let (mut ph, t) = start(settings, true);
        authenticate_and_identify(&mut ph);
        ph.send(ID_REJECTED, &[0x00, 0x04, 0x00, 20]);
        let (m, again) = ph.msg();
        assert_eq!(m, ID_INFO);
        assert_eq!(again, proto::identification("Car", [1, 2, 3, 4, 5, 6], &[20], Features::NONE));
        assert!(!d.join(cluster::NP_REJECTED).exists() && !d.join(cluster::NAV_REJECTED).exists());
        ph.send(ID_REJECTED, &[0x00, 0x04, 0x00, 13]);
        drop(ph);
        t.join().unwrap(); // rejected twice: the session ends, as before
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn the_bluetooth_session_never_declares_them() {
        let (d, _rx, settings) = listener("bt");
        let (mut ph, t) = start(settings, false);
        let id = authenticate_and_identify(&mut ph);
        assert_eq!(id, proto::identification("Car", [1, 2, 3, 4, 5, 6], &[], Features::NONE));
        drop(ph);
        t.join().unwrap();
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn full_wireless_setup_flow() {
        let (a, b) = UnixStream::pair().unwrap();
        let cfg = Config {
            name: "Car".into(),
            bt_mac: [1, 2, 3, 4, 5, 6],
            ap: Ap { ssid: "S".into(), psk: "password".into(), channel: 36, ips: vec!["192.168.43.1".into()] },
            cluster: cluster::Settings::off(),
        };
        let t = std::thread::spawn(move || {
            let mut x = FdTransport { r: file(a.try_clone().unwrap()), w: file(a) };
            let stop = AtomicBool::new(false);
            let mut p = Fake;
            Session::new(&mut x, &mut p, &cfg).run(&stop).unwrap();
        });
        b.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        let mut ph = Phone { s: b, l: Link::new(), rx: Vec::new() };
        let syn = ph.frame();
        assert_eq!(syn[4], link::CTL_SYN);
        ph.l.peer_seq = syn[5];
        let mut h = vec![link::SOP1, link::SOP2, 0, 9, 0xC0, 0x40, syn[5], 0];
        h.push(link::cks(&h));
        ph.l.my_seq = 0x41;
        ph.s.write_all(&h).unwrap();

        ph.send(REQ_CERT, &[]);
        let (id, body) = ph.msg();
        assert_eq!(id, CERT);
        assert_eq!(find_param(&body, 0).unwrap().len(), 900);
        ph.send(REQ_SIGN, &group_one(0, &[7; 20]));
        let (id, body) = ph.msg();
        assert_eq!(id, SIGN);
        assert_eq!(find_param(&body, 0).unwrap().len(), 128);
        ph.send(AUTH_OK, &[]);
        ph.send(START_ID, &[]);
        assert_eq!(ph.msg().0, ID_INFO);
        ph.send(ID_ACCEPTED, &[]);
        ph.send(REQ_WIFI, &[]);
        let (id, body) = ph.msg();
        assert_eq!(id, WIFI_CONFIG);
        assert_eq!(find_param(&body, 4).unwrap(), &[36]);
        ph.send(CP_AVAILABLE, &[]);
        let (id, body) = ph.msg();
        assert_eq!(id, CP_START);
        assert_eq!(find_param(&body, 2).unwrap(), &7000u32.to_be_bytes());
        ph.send(TRANSPORT_ID, &[]);
        assert_eq!(ph.msg().0, WIFI_CONFIG);
        drop(ph);
        t.join().unwrap();
    }
}
