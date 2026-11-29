//! Several phones, and the App-Connect screen (docs/how-it-works.md).
//!
//! - Publishes /tmp/run/wcp/ui-state (phones::ui_state) whenever the phone, its state or a name changes. The
//!   App-Connect preload shows the name from it and lists the phones in its "Phones" pop-up.
//! - Serves /tmp/run/wcp/ui.sock, one line per request: `list`, `select <addr>`, `pair`, `forget <addr>`.
//! - `select` hands the car to another phone: the session stops, and for HOLD the car only accepts the chosen
//!   phone. The previous phone is also kept off the access point (hostapd DENY_ACL by the Wi-Fi address it
//!   used before), because it would otherwise rejoin the known network at once.
use crate::phones::{fmt_addr, parse_addr, parse_command, ui_state, Command, Registry, State, PHONES};
use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::{UnixDatagram, UnixListener, UnixStream};
use std::process::{Command as Cmd, Stdio};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

const UI_STATE: &str = "/tmp/run/wcp/ui-state";
const UI_SOCK: &str = "/tmp/run/wcp/ui.sock";
const HOSTAPD_DIR: &str = "/tmp/run/wcp/hostapd";
const HOLD: Duration = Duration::from_secs(120);

fn log(m: &str) { println!("[ui] {m}"); }

struct Now { state: State, current: Option<[u8; 6]> }
struct Hold { phone: [u8; 6], until: Instant, denied: Vec<[u8; 6]> }

pub struct Hub {
    reg: Mutex<Registry>,
    now: Mutex<Now>,
    hold: Mutex<Option<Hold>>,
    wake: (Mutex<bool>, Condvar),
    pair_gen: Mutex<u64>,
    hci: String,
    iface: String,
    discoverable: u64,
}

impl Hub {
    pub fn new(hci: &str, iface: &str, discoverable: u64) -> Arc<Hub> {
        let mut reg = Registry::load_from(PHONES);
        // Before this registry, only the last phone was kept.
        if let Some(a) = crate::bt::last_phone() {
            if reg.get(&a).is_none() { reg.touch(&a); }
        }
        let paired = crate::bt::paired_phones();
        if !paired.is_empty() {
            for a in &paired { reg.add(a); }
            reg.keep_only(&paired);
        }
        let _ = reg.save_to(PHONES);
        log(&format!("{} known phone(s)", reg.phones.len()));
        let h = Arc::new(Hub {
            reg: Mutex::new(reg),
            now: Mutex::new(Now { state: State::Idle, current: None }),
            hold: Mutex::new(None),
            wake: (Mutex::new(false), Condvar::new()),
            pair_gen: Mutex::new(0),
            hci: hci.into(),
            iface: iface.into(),
            discoverable,
        });
        h.publish();
        // Names of phones paired before names were kept.
        let unnamed: Vec<[u8; 6]> = h.reg.lock().unwrap().phones.iter().filter(|p| p.name.is_empty()).map(|p| p.addr).collect();
        for a in unnamed { h.resolve_name(a); }
        h
    }

    fn publish(&self) {
        let text = {
            let r = self.reg.lock().unwrap();
            let n = self.now.lock().unwrap();
            ui_state(&r, n.state, n.current)
        };
        let tmp = format!("{UI_STATE}.tmp");
        if fs::write(&tmp, text).and_then(|_| fs::rename(&tmp, UI_STATE)).is_err() {
            log("cannot write ui-state");
        }
    }

    fn save(&self) {
        if let Err(e) = self.reg.lock().unwrap().save_to(PHONES) { log(&format!("cannot save phones: {e}")); }
    }

    pub fn known(&self) -> bool { !self.reg.lock().unwrap().phones.is_empty() }

    pub fn set_state(&self, state: State, phone: Option<[u8; 6]>) {
        {
            let mut n = self.now.lock().unwrap();
            if phone.is_some() { n.current = phone; }
            if n.state == state && phone.is_none() { return; }
            n.state = state;
        }
        self.publish();
    }

    pub fn current(&self) -> Option<[u8; 6]> { self.now.lock().unwrap().current }

    /// A phone opened iAP2 with the car: it is now the one used last.
    pub fn phone_connected(self: &Arc<Self>, addr: [u8; 6]) {
        self.reg.lock().unwrap().touch(&addr);
        self.save();
        self.set_state(State::Connecting, Some(addr));
        self.resolve_name(addr);
        let mut h = self.hold.lock().unwrap();
        if h.as_ref().map(|h| h.phone) == Some(addr) {
            log(&format!("{} connected as chosen", fmt_addr(&addr)));
            if let Some(h) = h.as_mut() { h.until = h.until.max(Instant::now() + Duration::from_secs(30)); }
        }
    }

    /// A new pairing (link key) was stored.
    pub fn paired(self: &Arc<Self>, addr: [u8; 6]) {
        self.reg.lock().unwrap().add(&addr);
        self.save();
        self.publish();
        self.resolve_name(addr);
    }

    /// The AirPlay session is up: note the Wi-Fi address the phone joined with, and end any hold.
    pub fn session_started(&self) {
        self.set_state(State::Connected, None);
        if let (Some(phone), Some(wifi)) = (self.current(), self.only_station()) {
            if self.reg.lock().unwrap().set_wifi(&phone, wifi) { self.save(); }
        }
        self.end_hold("the chosen phone's session started");
    }

    pub fn session_ended(&self, bt_busy: bool) {
        self.set_state(if bt_busy { State::Connecting } else { State::Idle }, None);
    }

    pub fn bt_ended(&self, airplay: bool) {
        if !airplay { self.set_state(State::Idle, None); }
    }

    /// May this phone use the car now? Only the chosen one while a hold lasts.
    pub fn allowed(&self, addr: &[u8; 6]) -> bool {
        self.expire_hold();
        match &*self.hold.lock().unwrap() { Some(h) => h.phone == *addr, None => true }
    }

    /// Phones to try, in order: the chosen one during a hold, else the most recently used first.
    pub fn candidates(&self) -> Vec<[u8; 6]> {
        self.expire_hold();
        if let Some(h) = &*self.hold.lock().unwrap() { return vec![h.phone]; }
        self.reg.lock().unwrap().by_recent().iter().map(|p| p.addr).collect()
    }

    /// Hand the car to `phone`. `stop` ends the running session, if any.
    pub fn select(&self, phone: [u8; 6], stop: &dyn Fn()) -> Result<(), String> {
        if self.reg.lock().unwrap().get(&phone).is_none() { return Err("unknown phone".into()); }
        let (state, current) = { let n = self.now.lock().unwrap(); (n.state, n.current) };
        if state != State::Idle && current == Some(phone) { return Ok(()); }
        self.end_hold("another phone was chosen");
        let mut denied = Vec::new();
        if state != State::Idle {
            if let Some(w) = current.and_then(|c| self.reg.lock().unwrap().get(&c).and_then(|p| p.wifi)) {
                let m = fmt_addr(&w);
                self.hostapd(&format!("DENY_ACL ADD_MAC {m}"));
                self.hostapd(&format!("DEAUTHENTICATE {m}"));
                denied.push(w);
            }
            stop();
        }
        log(&format!("switching to {} ({})", self.reg.lock().unwrap().label(&phone), fmt_addr(&phone)));
        self.reg.lock().unwrap().touch(&phone);
        self.save();
        *self.hold.lock().unwrap() = Some(Hold { phone, until: Instant::now() + HOLD, denied });
        self.set_state(State::Idle, None);
        self.wake_up();
        Ok(())
    }

    /// Remove `phone` from the car: its session ends, its pairing and record go, and with no phone left the car
    /// becomes visible for a new one. `stop` ends the running session, if any.
    pub fn forget(self: &Arc<Self>, phone: [u8; 6], stop: &dyn Fn()) -> Result<(), String> {
        let Some(wifi) = self.reg.lock().unwrap().get(&phone).map(|p| p.wifi) else { return Err("unknown phone".into()) };
        log(&format!("forgetting {} ({})", self.reg.lock().unwrap().label(&phone), fmt_addr(&phone)));
        let (state, current) = { let n = self.now.lock().unwrap(); (n.state, n.current) };
        let in_use = state != State::Idle && current == Some(phone);
        if in_use {
            if let Some(w) = wifi { self.hostapd(&format!("DEAUTHENTICATE {}", fmt_addr(&w))); }
            stop();
        }
        if self.hold.lock().unwrap().as_ref().map(|h| h.phone) == Some(phone) { self.end_hold("the phone was forgotten"); }
        // Kept off the access point by another phone's hold: let the address go now, it belongs to no one.
        let mut held = self.hold.lock().unwrap();
        if let (Some(h), Some(w)) = (held.as_mut(), wifi) {
            if let Some(i) = h.denied.iter().position(|d| *d == w) {
                h.denied.remove(i);
                drop(held);
                self.hostapd(&format!("DENY_ACL DEL_MAC {}", fmt_addr(&w)));
            }
        } else { drop(held); }
        let index = self.hci.trim_start_matches("hci").parse().unwrap_or(0);
        crate::bt::forget(index, &phone);
        self.reg.lock().unwrap().remove(&phone);
        self.save();
        {
            let mut n = self.now.lock().unwrap();
            if n.current == Some(phone) { n.current = None; }
            if in_use { n.state = State::Idle; }
        }
        self.publish();
        if !self.known() { self.pair(); }
        self.wake_up();
        Ok(())
    }

    fn expire_hold(&self) {
        let over = matches!(&*self.hold.lock().unwrap(), Some(h) if Instant::now() >= h.until);
        if over { self.end_hold("time is up"); }
    }

    fn end_hold(&self, why: &str) {
        let Some(h) = self.hold.lock().unwrap().take() else { return };
        for w in h.denied { self.hostapd(&format!("DENY_ACL DEL_MAC {}", fmt_addr(&w))); }
        log(&format!("hold for {} ended: {why}", fmt_addr(&h.phone)));
    }

    /// Make the car visible to new phones for the usual time.
    pub fn pair(self: &Arc<Self>) {
        let gen = { let mut g = self.pair_gen.lock().unwrap(); *g += 1; *g };
        let h = self.clone();
        // In the background, so the request is answered at once: right after a phone's link is dropped (forget),
        // hciconfig's scan-enable waited the kernel's 10 s request timeout (HCI_INIT_TIMEOUT) and App-Connect, which
        // waits 3 s, logged "no answer" (car, 29 November 2026).
        std::thread::spawn(move || {
            let _ = Cmd::new("hciconfig").args([h.hci.as_str(), "piscan"]).status();
            log(&format!("discoverable for {} s to pair a phone", h.discoverable));
            std::thread::sleep(Duration::from_secs(h.discoverable));
            if *h.pair_gen.lock().unwrap() == gen && h.known() {
                let _ = Cmd::new("hciconfig").args([h.hci.as_str(), "pscan"]).status();
                log("no longer discoverable");
            }
        });
    }

    pub fn wake_up(&self) {
        *self.wake.0.lock().unwrap() = true;
        self.wake.1.notify_all();
    }

    /// Sleep for `d`, or less if a switch asks for an immediate try.
    pub fn sleep(&self, d: Duration) {
        let g = self.wake.0.lock().unwrap();
        let (mut g, _) = self.wake.1.wait_timeout_while(g, d, |woken| !*woken).unwrap();
        *g = false;
    }

    /// Ask the phone for its name (Bluetooth remote name request), in the background.
    fn resolve_name(self: &Arc<Self>, addr: [u8; 6]) {
        let h = self.clone();
        std::thread::spawn(move || {
            let Some(name) = remote_name(&h.hci, &addr) else { return };
            let changed = h.reg.lock().unwrap().set_name(&addr, &name);
            if changed {
                log(&format!("{} is \"{}\"", fmt_addr(&addr), h.reg.lock().unwrap().label(&addr)));
                h.save();
                h.publish();
            }
        });
    }

    /// The station on the access point, if exactly one.
    fn only_station(&self) -> Option<[u8; 6]> {
        let first = self.hostapd("STA-FIRST")?;
        let a = parse_addr(first.lines().next()?)?;
        let next = self.hostapd(&format!("STA-NEXT {}", fmt_addr(&a).to_lowercase())).unwrap_or_default();
        if parse_addr(next.lines().next().unwrap_or("")).is_some() { return None; }
        Some(a)
    }

    /// One request on hostapd's control socket.
    fn hostapd(&self, cmd: &str) -> Option<String> {
        let local = format!("/tmp/run/wcp/wcpd-hostapd.{}", std::process::id());
        let _ = fs::remove_file(&local);
        let s = UnixDatagram::bind(&local).ok()?;
        let r = (|| {
            s.set_read_timeout(Some(Duration::from_secs(2))).ok()?;
            s.connect(format!("{HOSTAPD_DIR}/{}", self.iface)).ok()?;
            s.send(cmd.as_bytes()).ok()?;
            let mut b = [0u8; 4096];
            let n = s.recv(&mut b).ok()?;
            Some(String::from_utf8_lossy(&b[..n]).into_owned())
        })();
        let _ = fs::remove_file(&local);
        log(&format!("hostapd {cmd} -> {}", r.as_deref().map(|x| x.lines().next().unwrap_or("")).unwrap_or("no answer")));
        r
    }

    /// Serve the App-Connect preload. `stop` ends the running session.
    pub fn serve(self: Arc<Self>, stop: Arc<dyn Fn() + Send + Sync>) {
        let _ = fs::remove_file(UI_SOCK);
        let l = match UnixListener::bind(UI_SOCK) {
            Ok(l) => l,
            Err(e) => return log(&format!("cannot serve {UI_SOCK}: {e}")),
        };
        for c in l.incoming().flatten() {
            let (h, stop) = (self.clone(), stop.clone());
            std::thread::spawn(move || h.client(c, &*stop));
        }
    }

    fn client(self: &Arc<Self>, c: UnixStream, stop: &dyn Fn()) {
        let _ = c.set_read_timeout(Some(Duration::from_secs(30)));
        let Ok(mut w) = c.try_clone() else { return };
        for line in BufReader::new(c).lines() {
            let Ok(line) = line else { return };
            let reply = match parse_command(&line) {
                Some(Command::List) => {
                    let r = self.reg.lock().unwrap();
                    let n = self.now.lock().unwrap();
                    ui_state(&r, n.state, n.current) + "end\n"
                }
                Some(Command::Select(a)) => match self.select(a, stop) {
                    Ok(()) => "ok\n".into(),
                    Err(e) => format!("err {e}\n"),
                },
                Some(Command::Pair) => { self.pair(); "ok\n".into() }
                Some(Command::Forget(a)) => match self.forget(a, stop) {
                    Ok(()) => "ok\n".into(),
                    Err(e) => format!("err {e}\n"),
                },
                None => "err unknown request\n".into(),
            };
            log(&format!("request \"{}\" -> {}", line.trim(), reply.lines().next().unwrap_or("")));
            if w.write_all(reply.as_bytes()).is_err() { return; }
        }
    }
}

/// `hcitool name` from the radio's BlueZ 4.101, given 10 s.
fn remote_name(hci: &str, addr: &[u8; 6]) -> Option<String> {
    let mut child = Cmd::new("hcitool").args(["-i", hci, "name", &fmt_addr(addr)])
        .stdout(Stdio::piped()).stderr(Stdio::null()).spawn().ok()?;
    let start = Instant::now();
    loop {
        match child.try_wait() {
            Ok(Some(_)) => break,
            Ok(None) if start.elapsed() < Duration::from_secs(10) => std::thread::sleep(Duration::from_millis(200)),
            _ => { let _ = child.kill(); let _ = child.wait(); return None; }
        }
    }
    let mut out = String::new();
    std::io::Read::read_to_string(&mut child.stdout.take()?, &mut out).ok()?;
    let n = crate::phones::clean_name(out.lines().next().unwrap_or(""));
    (!n.is_empty()).then_some(n)
}
