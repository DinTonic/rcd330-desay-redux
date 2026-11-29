//! Transport-independent iAP2 accessory session: link framing, acknowledgement, retransmission and
//! the wireless CarPlay message flow. The same code runs over RFCOMM, the AirPlay iAP FIFOs and tests.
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
}

pub struct Config {
    pub name: String,
    pub bt_mac: [u8; 6],
    pub ap: Ap,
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
    /// True once CarPlayStartSession has been sent.
    pub carplay_started: bool,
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
            carplay_started: false,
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

    fn handle(&mut self, id: u16, body: &[u8]) -> io::Result<bool> {
        self.note(&format!("rx 0x{id:04X} ({} bytes)", body.len()));
        // The phone's wireless CarPlay status messages: on the radio, runs where 0x4300 never came
        // ("Could not connect") and the one where it did differed only in these, so keep their contents.
        if matches!(id, proto::CP_AVAILABLE | proto::WIRELESS_UPDATE | proto::TRANSPORT_ID) {
            self.note(&format!("  body {}", crate::control::hex(body)));
        }
        match id {
            proto::REQ_CERT => match self.p.certificate() {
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
            proto::AUTH_OK => self.note("authentication accepted"),
            proto::AUTH_FAILED => {
                self.note("authentication rejected by phone");
                return Ok(false);
            }
            proto::START_ID => {
                let b = proto::identification(&self.cfg.name, self.cfg.bt_mac, &[]);
                self.send_msg(proto::ID_INFO, &b)?;
            }
            proto::ID_ACCEPTED => {
                self.identified = true;
                self.note("identification accepted");
                // Start the receiver now so its Bonjour details are ready for 0x4301.
                if !self.tunnel {
                    if let Err(e) = self.p.start_airplay() {
                        self.note(&format!("AirPlay not ready yet: {e}"));
                    }
                }
            }
            proto::ID_REJECTED => {
                if self.retried_id {
                    self.note("identification rejected twice");
                    return Ok(false);
                }
                self.retried_id = true;
                let ex = parse_rejected_param_ids(body);
                self.note(&format!("identification rejected, removing {ex:?}"));
                let b = proto::identification(&self.cfg.name, self.cfg.bt_mac, &ex);
                self.send_msg(proto::ID_INFO, &b)?;
            }
            proto::CP_AVAILABLE if self.tunnel => {}
            proto::CP_AVAILABLE => match self.p.start_airplay() {
                Ok(info) => {
                    let b = proto::start_session(&self.cfg.ap, &info);
                    self.send_msg(proto::CP_START, &b)?;
                    self.carplay_started = true;
                }
                Err(e) => self.note(&format!("cannot start AirPlay: {e}")),
            },
            proto::REQ_WIFI => self.send_wifi()?,
            proto::TRANSPORT_ID => {
                self.transport_seen = true;
                self.send_wifi()?;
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
            Ok(AirPlayInfo { port: 7000, device_id: "AA:BB".into(), public_key: "ab".into(), source_version: "280.33.11".into() })
        }
    }

    fn file(s: UnixStream) -> File { File::from(OwnedFd::from(s)) }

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

    #[test]
    fn full_wireless_setup_flow() {
        let (a, b) = UnixStream::pair().unwrap();
        let cfg = Config {
            name: "Car".into(),
            bt_mac: [1, 2, 3, 4, 5, 6],
            ap: Ap { ssid: "S".into(), psk: "password".into(), channel: 36, ips: vec!["192.168.43.1".into()] },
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
