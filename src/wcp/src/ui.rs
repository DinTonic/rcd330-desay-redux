//! The broker at run time (broker.rs decides; this carries it out), and the App-Connect screen's and the desay-aa
//! shim's way in (docs/phones-screen.md, src/wcp/fixtures/README.md).
//!
//! - Every event goes through `Hub::step`: the broker's lock is taken, the broker decides, the lock is released, and
//!   only then are its effects carried out (the sessions' stops, files). So a slow hostapd or CarPlay service never
//!   holds the broker, and no two events can interleave inside a decision.
//! - The effects whose order matters keep the broker's order: ui-state, the phones file and the broker's state are
//!   written newest last (each rendering is numbered under the lock); CarPlay stops go out one at a time, on a thread
//!   of their own, so no caller waits for the CarPlay service; the pairing switch is one worker that applies the latest
//!   wish.
//! - Serves /tmp/run/wcp/ui.sock: the screen's `list`, `select`, `pair`, `pair-stop`, `disconnect`, `forget`, and the
//!   shim's `aa-session` lease for each wireless Android Auto session (open for as long as the session runs) and its
//!   `aa-refused`.
//! - Keeps the broker's state in /tmp/run/wcp/broker, so a restarted wcpd takes back the holds, Disconnect's quiet and
//!   the phones switched away from (RAM: until the radio restarts).
//! - Follows the radio's power: the CarPlay hook's `event power` (main.rs), and /tmp/run/wcp/power, which it writes
//!   first, read again before every admission and AirPlay end so a decision never uses a stale state.
use crate::broker::{Action, Addr, Broker, Effect, Link, Paged, Settings};
use crate::phones::{fmt_addr, parse_addr, parse_command, Command, Registry, PHONES};
use std::collections::HashMap;
use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::{UnixDatagram, UnixListener, UnixStream};
use std::process::{Command as Cmd, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{channel, Sender};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

const UI_STATE: &str = "/tmp/run/wcp/ui-state";
const UI_SOCK: &str = "/tmp/run/wcp/ui.sock";
const HOSTAPD_DIR: &str = "/tmp/run/wcp/hostapd";
const SNAPSHOT: &str = "/tmp/run/wcp/broker";
const POWER: &str = "/tmp/run/wcp/power";
const CALLS_IN: &str = "/storage/data/wcp/calls-in";
/// Asks wcp-init for a new access point name and password at its next bring-up (a phone was forgotten).
const RENEW_WIFI: &str = "/storage/data/wcp/ap.renew";
/// An Android phone whose session the screen ended is sent off the Wi-Fi this long after (Effect::SendOffWifi).
const SEND_OFF_AFTER: Duration = Duration::from_millis(1500);

fn log(m: &str) {
    println!("[ui] {m}");
}

/// CLOCK_MONOTONIC in whole seconds: what `visible=` and the snapshot count in, the same clock in every process.
fn mono_secs() -> u64 {
    let mut t = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut t) };
    t.tv_sec as u64
}

fn write_atomic(path: &str, text: &str) -> std::io::Result<()> {
    let tmp = format!("{path}.tmp");
    fs::write(&tmp, text)?;
    fs::rename(tmp, path)
}

/// The radio's power as the CarPlay hook last wrote it; on when nothing is written (the emulator, an older hook).
pub fn power_on() -> bool {
    fs::read_to_string(POWER).map(|p| p.trim() != "off").unwrap_or(true)
}

/// hostapd's control socket. One request at a time, each from a socket path of its own: several threads ask, and one
/// shared path lost or swapped replies.
pub struct Hostapd {
    iface: String,
    lock: Mutex<u64>,
}

impl Hostapd {
    pub fn new(iface: &str) -> Hostapd {
        Hostapd { iface: iface.into(), lock: Mutex::new(0) }
    }

    pub fn quiet(&self, cmd: &str) -> Option<String> {
        let mut n = self.lock.lock().unwrap();
        *n += 1;
        let local = format!("/tmp/run/wcp/wcpd-hostapd.{}.{}", std::process::id(), *n);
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
        r
    }

    /// The stations on the access point, each with its connected_time (seconds; u64::MAX when not given).
    pub fn stations(&self) -> Vec<(Addr, u64)> {
        let mut out = Vec::new();
        let mut reply = self.quiet("STA-FIRST");
        for _ in 0..16 {
            let Some(r) = reply else { break };
            let Some(a) = parse_addr(r.lines().next().unwrap_or("")) else { break };
            let t = r.lines().find_map(|l| l.strip_prefix("connected_time=")).and_then(|v| v.trim().parse().ok()).unwrap_or(u64::MAX);
            out.push((a, t));
            reply = self.quiet(&format!("STA-NEXT {}", fmt_addr(&a).to_lowercase()));
        }
        out
    }

    /// Is this station on the access point?
    pub fn station(&self, wifi: &Addr) -> bool {
        let m = fmt_addr(wifi).to_lowercase();
        self.quiet(&format!("STA {m}")).is_some_and(|r| r.lines().next() == Some(m.as_str()))
    }
}

/// The Wi-Fi address of the station at `ip`, from the kernel's ARP table (the phone has just spoken to us over TCP).
pub fn arp_lookup(table: &str, ip: &str, iface: &str) -> Option<Addr> {
    table.lines().skip(1).find_map(|l| {
        let f: Vec<&str> = l.split_whitespace().collect();
        (f.len() >= 6 && f[0] == ip && f[5] == iface && f[2] != "0x0").then(|| parse_addr(f[3])).flatten()
    })
}

/// The hub, for effects that need it after the call (timers, name lookups).
static SELF: Mutex<Option<Arc<Hub>>> = Mutex::new(None);

/// A file written from renderings numbered under the broker's lock: an older one never lands after a newer one.
struct Ordered {
    written: Mutex<u64>,
}

impl Ordered {
    fn new() -> Ordered {
        Ordered { written: Mutex::new(0) }
    }
    fn write(&self, seq: u64, what: &str, f: impl FnOnce() -> std::io::Result<()>) {
        let mut w = self.written.lock().unwrap();
        if seq <= *w {
            return; // a newer one is written already
        }
        if let Err(e) = f() {
            log(&format!("cannot write {what}: {e}"));
        }
        *w = seq;
    }
}

pub struct Hub {
    b: Mutex<Broker>,
    /// Renderings' numbers, taken under the broker's lock.
    seq: AtomicU64,
    ui_file: Ordered,
    phones_file: Ordered,
    snapshot_file: Ordered,
    calls_in_file: Ordered,
    wake: (Mutex<bool>, Condvar),
    pub ap: Hostapd,
    hci: String,
    iface: String,
    /// Bluetooth hardware to act on (false in the emulator's test mode).
    hardware: bool,
    /// CarPlay stops, in the broker's order, to the thread that sends them (set_control).
    stops: Mutex<Option<Sender<Option<u64>>>>,
    /// The admitted iAP2 sessions' stop flags, by session id: made when the broker admits the link, so a stop can
    /// never come before its flag.
    iap2: Mutex<HashMap<u64, Arc<AtomicBool>>>,
    /// The Android Auto set-up link (android.rs).
    pub aa: Arc<crate::android::Phones>,
    /// The shim's open leases, by id: written `end WHY` when the screen ends their session.
    leases: Mutex<HashMap<u64, UnixStream>>,
    /// New pairings accepted now (the pairing agent reads it).
    pub pairing_open: Arc<AtomicBool>,
    /// The pairing switch wanted (bondable, visible), with its number: one worker applies the latest.
    pair_want: (Mutex<(u64, bool)>, Condvar),
}

impl Hub {
    pub fn new(hci: &str, iface: &str, cfg: Settings, hardware: bool) -> Arc<Hub> {
        let mut reg = Registry::load_from(PHONES);
        // Before this registry, only the last phone was kept.
        if let Some(a) = crate::bt::last_phone() {
            if reg.get(&a).is_none() {
                reg.add(&a);
                reg.touch(&a);
            }
        }
        let paired = crate::bt::paired_phones();
        if !paired.is_empty() {
            for a in &paired {
                reg.add(a);
            }
            reg.keep_only(&paired);
        }
        let _ = reg.save_to(PHONES);
        log(&format!("{} known phone(s)", reg.phones.len()));
        let calls_in: Vec<Addr> = fs::read_to_string(CALLS_IN).unwrap_or_default().lines().filter_map(parse_addr).collect();
        let now = Instant::now();
        let mut b = Broker::new(reg, cfg, &calls_in, now);
        b.restore(&fs::read_to_string(SNAPSHOT).unwrap_or_default(), now, mono_secs());
        // As if the radio had just changed to what it is: on, a keep taken back paused (from a standby long enough for
        // wcp-init to stop wcpd) starts counting now; off, its time off counts from now (Disconnect's quiet, D2).
        let on = power_on();
        b.power_on = !on;
        let fx = b.power(now, on);
        let open = b.pairing_open(now);
        let unnamed: Vec<Addr> = b.reg.phones.iter().filter(|p| p.name.is_empty()).map(|p| p.addr).collect();
        let h = Arc::new(Hub {
            b: Mutex::new(b),
            seq: AtomicU64::new(0),
            ui_file: Ordered::new(),
            phones_file: Ordered::new(),
            snapshot_file: Ordered::new(),
            calls_in_file: Ordered::new(),
            wake: (Mutex::new(false), Condvar::new()),
            ap: Hostapd::new(iface),
            hci: hci.into(),
            iface: iface.into(),
            hardware,
            stops: Mutex::new(None),
            iap2: Mutex::new(HashMap::new()),
            aa: Arc::new(crate::android::Phones::default()),
            leases: Mutex::new(HashMap::new()),
            pairing_open: Arc::new(AtomicBool::new(open)),
            pair_want: (Mutex::new((0, open)), Condvar::new()),
        });
        *SELF.lock().unwrap() = Some(h.clone());
        if hardware {
            let w = h.clone();
            std::thread::spawn(move || w.pairing_worker());
        }
        h.run(fx);
        h.publish();
        // Names of phones paired before names were kept.
        h.run(unnamed.into_iter().map(Effect::ResolveName).collect());
        let w = h.clone();
        std::thread::spawn(move || {
            let mut n = 0u32;
            loop {
                std::thread::sleep(Duration::from_secs(1));
                n += 1;
                w.follow_power();
                w.with(|b, now| ((), b.tick(now)));
                if n % 3 == 0 {
                    // An Android Auto session without a lease (an older shim): its end is its phone leaving the access point.
                    let wanted = w.b.lock().unwrap().aa_poll_wanted();
                    if let Some(wifi) = wanted {
                        let present = wifi.is_some_and(|x| w.ap.station(&x));
                        w.with(|b, now| ((), b.aa_poll(now, present)));
                    }
                }
            }
        });
        h
    }

    /// The CarPlay service's control socket is there: stops go to it from now on, one at a time, in order.
    pub fn set_control(&self, c: crate::control::Control) {
        let (tx, rx) = channel::<Option<u64>>();
        std::thread::spawn(move || {
            for gen in rx {
                let r = c.stop(gen);
                log(&format!("CarPlay stop {} -> {}", gen.map(|g| g.to_string()).unwrap_or("(any)".into()), r.unwrap_or_else(|e| e)));
            }
        });
        *self.stops.lock().unwrap() = Some(tx);
    }

    /// One decision under the lock; its effects are the caller's to run (`run`), after any reply it owes.
    pub fn step<R>(&self, f: impl FnOnce(&mut Broker, Instant) -> (R, Vec<Effect>)) -> (R, Vec<Effect>) {
        let mut b = self.b.lock().unwrap();
        let before = b.plan_inputs();
        let (r, mut fx) = f(&mut b, Instant::now());
        if b.plan_inputs() != before {
            fx.push(Effect::Wake);
        }
        (r, fx)
    }

    /// One decision, and its effects at once.
    pub fn with<R>(&self, f: impl FnOnce(&mut Broker, Instant) -> (R, Vec<Effect>)) -> R {
        let (r, fx) = self.step(f);
        self.run(fx);
        r
    }

    pub fn run(&self, fx: Vec<Effect>) {
        let mut published = false;
        for e in fx {
            match e {
                Effect::Publish if published => {}
                Effect::Publish => {
                    self.publish();
                    published = true;
                }
                Effect::Save => {
                    let (seq, text) = self.render(|b| b.reg.format());
                    self.phones_file.write(seq, "phones", || crate::bt::private_write(PHONES, text.as_bytes()));
                }
                Effect::Persist => {
                    let (seq, text) = self.render(|b| b.snapshot(Instant::now(), mono_secs()));
                    self.snapshot_file.write(seq, "the broker's state", || write_atomic(SNAPSHOT, &text));
                }
                Effect::SaveCallsIn => {
                    let (seq, text) = self.render(|b| b.calls_in_text());
                    self.calls_in_file.write(seq, "the calls-in list", || crate::bt::private_write(CALLS_IN, text.as_bytes()));
                }
                Effect::RenewWifi => match fs::write(RENEW_WIFI, b"") {
                    Ok(()) => log("a phone was forgotten: the access point gets a new name and password at its next start"),
                    Err(e) => log(&format!("cannot ask for a new access point password: {e}")),
                },
                Effect::StopIap2(sid) => {
                    if let Some(s) = self.iap2.lock().unwrap().get(&sid) {
                        s.store(true, Ordering::Relaxed);
                    }
                }
                Effect::ReleaseLinkLater(sid, after) => {
                    if let Some(h) = hub() {
                        std::thread::spawn(move || {
                            std::thread::sleep(after);
                            h.with(|b, _| ((), b.release_due(sid)));
                        });
                    }
                }
                Effect::StopCarplay(gen) => {
                    if let Some(tx) = &*self.stops.lock().unwrap() {
                        let _ = tx.send(gen);
                    }
                }
                Effect::CloseAaSetup(sid) => self.aa.stop_if(sid),
                Effect::EndLease(id, why) => {
                    let s = self.leases.lock().unwrap().get(&id).and_then(|s| s.try_clone().ok());
                    if let Some(mut s) = s {
                        log(&format!("Android Auto lease {id}: end ({why})"));
                        let _ = s.write_all(format!("end {why}\n").as_bytes());
                    }
                }
                // The stored key goes in any case; the kernel's copy only with Bluetooth (bt::forget logs a refusal).
                Effect::Unpair(a) => crate::bt::forget(self.index(), &a),
                Effect::PairingOpen(on) => self.pairing(on),
                Effect::ResolveName(a) => self.resolve(a, false),
                Effect::ResolveNewPhoneName(a) => self.resolve(a, true),
                Effect::Wake => self.wake_up(),
                Effect::SendOffWifi(w) => {
                    // In the background: a hostapd request can take up to 2 s, and the switch must not wait for it.
                    // After SEND_OFF_AFTER: the session's own end (the lease's `end`, the receiver's ByeBye, 40 ms in
                    // the car) reaches the phone first, so it does not take the Wi-Fi's loss for a dropped session.
                    if let Some(h) = hub() {
                        std::thread::spawn(move || {
                            std::thread::sleep(SEND_OFF_AFTER);
                            let cmd = format!("DEAUTHENTICATE {}", fmt_addr(&w));
                            let r = h.ap.quiet(&cmd);
                            log(&format!("Android phone's Wi-Fi sent off the access point: hostapd {cmd} -> {}",
                                r.as_deref().map(|x| x.lines().next().unwrap_or("")).unwrap_or("no answer")));
                        });
                    }
                }
            }
        }
    }

    /// A rendering of the broker's state, numbered under its lock.
    fn render(&self, f: impl FnOnce(&Broker) -> String) -> (u64, String) {
        let b = self.b.lock().unwrap();
        (self.seq.fetch_add(1, Ordering::SeqCst) + 1, f(&b))
    }

    fn index(&self) -> u16 {
        self.hci.trim_start_matches("hci").parse().unwrap_or(0)
    }

    fn publish(&self) {
        let (seq, text) = self.render(|b| b.render(Instant::now(), mono_secs()));
        self.ui_file.write(seq, "ui-state", || write_atomic(UI_STATE, &text));
    }

    /// New pairings on or off: the pairing agent's answer at once; bondable and visible by the worker.
    fn pairing(&self, on: bool) {
        self.pairing_open.store(on, Ordering::Relaxed);
        let mut w = self.pair_want.0.lock().unwrap();
        w.0 += 1;
        w.1 = on;
        self.pair_want.1.notify_all();
    }

    /// Applies the latest pairing wish, one at a time: two quick changes (the window opened and closed) once left the
    /// dongle in the first one's state. In the background: right after a phone's link is dropped, hciconfig's
    /// scan-enable waited the kernel's 10 s request timeout (car, 29 November 2026).
    fn pairing_worker(&self) {
        let mut done = 0u64;
        loop {
            let (gen, on) = {
                let g = self.pair_want.0.lock().unwrap();
                let g = self.pair_want.1.wait_while(g, |w| w.0 == done).unwrap();
                *g
            };
            done = gen;
            crate::ssp_agent::set_bondable(self.index(), on);
            let _ = Cmd::new("hciconfig").args([self.hci.as_str(), if on { "piscan" } else { "pscan" }]).status();
            log(if on { "open to new pairings: visible and bondable" } else { "no new pairings: not visible, not bondable" });
        }
    }

    fn resolve(&self, a: Addr, new_phone: bool) {
        if !self.hardware {
            return;
        }
        let (Some(h), hci) = (hub(), self.hci.clone()) else { return };
        std::thread::spawn(move || {
            let Some(name) = remote_name(&hci, &a) else { return };
            if new_phone {
                h.with(|b, _| ((), b.new_phone_named(a, name)));
            } else {
                h.with(|b, _| ((), b.named(a, &name)));
            }
        });
    }

    pub fn wake_up(&self) {
        *self.wake.0.lock().unwrap() = true;
        self.wake.1.notify_all();
    }

    /// Sleep for `d`, or less when something changes.
    pub fn sleep(&self, d: Duration) {
        let g = self.wake.0.lock().unwrap();
        let (mut g, _) = self.wake.1.wait_timeout_while(g, d, |woken| !*woken).unwrap();
        *g = false;
    }

    // ---- the radio's power and the sessions --------------------------------------------------------------------

    /// The radio's power as the hook wrote it, into the broker.
    pub fn follow_power(&self) {
        let on = power_on();
        self.with(|b, now| ((), b.power(now, on)));
    }

    /// The hook's `event power`.
    pub fn power(&self, on: bool) {
        self.with(|b, now| ((), b.power(now, on)));
    }

    /// A phone's Bluetooth link arrived; the session's id when it may use the car. An iAP2 session's stop flag is made
    /// with the decision (iap2_stop).
    pub fn link_in(&self, phone: Addr, link: Link, inbound: bool) -> Option<u64> {
        self.follow_power();
        let (r, fx) = self.step(|b, now| {
            let (r, fx) = b.link_in(now, phone, link, inbound);
            if let (Ok(sid), Link::Iap2) = (&r, link) {
                self.iap2.lock().unwrap().entry(*sid).or_insert_with(|| Arc::new(AtomicBool::new(false)));
            }
            (r, fx)
        });
        self.run(fx);
        match r {
            Ok(sid) => Some(sid),
            Err(why) => {
                log(&format!("{} refused: {why}", fmt_addr(&phone)));
                None
            }
        }
    }

    /// The stop flag of an admitted iAP2 session.
    pub fn iap2_stop(&self, sid: u64) -> Arc<AtomicBool> {
        self.iap2.lock().unwrap().entry(sid).or_insert_with(|| Arc::new(AtomicBool::new(false))).clone()
    }

    pub fn iap2_ended(&self, sid: u64, sent_wifi: bool) {
        self.iap2.lock().unwrap().remove(&sid);
        self.with(|b, now| ((), b.link_closed(now, sid, sent_wifi)));
    }

    /// Session `sid`'s phone waits on its user, or no longer does (session.rs).
    pub fn phone_asking(&self, sid: u64, asking: bool) {
        self.with(|b, _| ((), b.phone_asking(sid, asking)));
    }

    /// The hook numbered session `sid`'s CarPlay `gen`.
    pub fn carplay_token(&self, sid: u64, gen: u64) {
        self.with(|b, _| ((), b.carplay_token(sid, gen)));
    }

    pub fn aa_setup_ended(&self, sid: u64) {
        self.with(|b, now| ((), b.link_closed(now, sid, false)));
    }

    /// A link of an ended session is still closing (an iAP2 session still runs, or an Android set-up link is open).
    pub fn links_busy(&self) -> bool {
        !self.iap2.lock().unwrap().is_empty() || self.aa.busy()
    }

    pub fn airplay(&self, on: bool, token: Option<u64>) {
        self.follow_power();
        self.with(|b, now| ((), b.airplay(now, on, token)));
    }

    pub fn aa_joined(&self, sid: u64) {
        let stations = self.ap.stations();
        self.with(|b, now| ((), b.aa_joined(now, sid, &stations)));
    }

    pub fn bluetooth_ready(&self) {
        self.with(|b, now| ((), b.bluetooth_ready(now)));
    }

    pub fn paired(&self, a: Addr) {
        self.with(|b, now| ((), b.paired(now, a)));
    }

    /// Is a new link key from the kernel to be kept? Only for a phone the car knows, or while new pairings are open.
    pub fn accepts_key(&self, a: &Addr) -> bool {
        let b = self.b.lock().unwrap();
        b.accepts_key(Instant::now(), a)
    }

    pub fn pairing_seen(&self, a: Addr, code: Option<u32>) {
        self.with(|b, now| ((), b.pairing_seen(now, a, code)));
    }

    pub fn plan(&self) -> Action {
        let busy = self.links_busy();
        self.b.lock().unwrap().plan(Instant::now(), busy)
    }

    pub fn paged(&self, phone: Addr, r: Paged) {
        self.with(|b, now| ((), b.paged(now, phone, r)));
    }

    pub fn nudged(&self, phone: Addr, reached: bool, came: bool) {
        self.with(|b, now| ((), b.nudged(now, phone, reached, came)));
    }

    // ---- ui.sock ------------------------------------------------------------------------------------------------

    /// Serve the App-Connect preload and the shim.
    pub fn serve(self: Arc<Self>) {
        let _ = fs::remove_file(UI_SOCK);
        let l = match UnixListener::bind(UI_SOCK) {
            Ok(l) => l,
            Err(e) => return log(&format!("cannot serve {UI_SOCK}: {e}")),
        };
        for c in l.incoming().flatten() {
            let h = self.clone();
            std::thread::spawn(move || h.client(c));
        }
    }

    /// The Wi-Fi address of the phone at `ip`. Asked again once, a moment later: the phone has just spoken to the
    /// receiver, and its ARP entry may still be on its way.
    fn wifi_of_ip(&self, ip: &str) -> Option<Addr> {
        let look = || arp_lookup(&fs::read_to_string("/proc/net/arp").unwrap_or_default(), ip, &self.iface);
        look().or_else(|| {
            std::thread::sleep(Duration::from_millis(200));
            look()
        })
    }

    fn client(&self, c: UnixStream) {
        let _ = c.set_read_timeout(Some(Duration::from_secs(30)));
        let Ok(mut w) = c.try_clone() else { return };
        let mut lease: Option<u64> = None;
        let mut r = BufReader::new(c);
        let mut line = String::new();
        loop {
            // A request cut by the read timeout keeps what had come of it.
            match r.read_line(&mut line) {
                Ok(0) => break,
                Ok(_) if !line.ends_with('\n') => continue,
                Ok(_) => {}
                // A lease stays open quietly for the whole session.
                Err(e) if lease.is_some() && matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => continue,
                Err(_) => break,
            }
            let (reply, fx) = match parse_command(&line) {
                Some(Command::List) => {
                    let text = self.b.lock().unwrap().render(Instant::now(), mono_secs());
                    (text + "end\n", vec![])
                }
                Some(Command::Select(a)) => {
                    let (r, fx) = self.step(|b, now| b.select(now, a));
                    (r.map(|_| "ok\n".to_string()).unwrap_or_else(|e| format!("err {e}\n")), fx)
                }
                Some(Command::Pair) => ("ok\n".into(), self.step(|b, now| ((), b.pair(now))).1),
                Some(Command::PairStop) => ("ok\n".into(), self.step(|b, now| ((), b.pair_stop(now))).1),
                Some(Command::Disconnect) => ("ok\n".into(), self.step(|b, now| ((), b.disconnect(now))).1),
                Some(Command::Forget(a)) => {
                    let (r, fx) = self.step(|b, now| b.forget(now, a));
                    (r.map(|_| "ok\n".to_string()).unwrap_or_else(|e| format!("err {e}\n")), fx)
                }
                Some(Command::AaSession(ip)) if lease.is_none() => {
                    self.follow_power();
                    let mac = self.wifi_of_ip(&ip.to_string());
                    let who = format!("{ip} ({})", mac.map(|m| fmt_addr(&m)).unwrap_or_else(|| "not in the ARP table".into()));
                    let (r, fx) = self.step(|b, now| b.aa_lease(now, mac));
                    match r {
                        Ok((id, phone)) => {
                            if let Ok(s) = w.try_clone() {
                                self.leases.lock().unwrap().insert(id, s);
                            }
                            lease = Some(id);
                            log(&format!("Android Auto lease {id}: {who} is {}", fmt_addr(&phone)));
                            (format!("ok {}\n", fmt_addr(&phone)), fx)
                        }
                        Err(why) => {
                            log(&format!("Android Auto from {who} refused: {why}"));
                            (format!("err {why}\n"), fx)
                        }
                    }
                }
                Some(Command::AaSession(_)) => ("err busy this connection holds a lease already\n".into(), vec![]),
                Some(Command::AaRefused(ip, why)) => {
                    let mac = self.wifi_of_ip(&ip.to_string());
                    ("ok\n".into(), self.step(|b, now| ((), b.aa_refused(now, mac, &why))).1)
                }
                Some(Command::AaEnded) => break,
                None => ("err unknown request\n".into(), vec![]),
            };
            log(&format!("request \"{}\" -> {}", line.trim(), reply.lines().next().unwrap_or("")));
            line.clear();
            let ok = w.write_all(reply.as_bytes()).is_ok();
            self.run(fx); // after the reply: the screen and the shim never wait for a session to stop
            if !ok {
                break;
            }
        }
        if let Some(id) = lease {
            self.leases.lock().unwrap().remove(&id);
            log(&format!("Android Auto lease {id}: closed"));
            self.with(|b, now| ((), b.aa_lease_ended(now, id)));
        }
    }
}

fn hub() -> Option<Arc<Hub>> {
    SELF.lock().unwrap().clone()
}

/// `hcitool name` from the radio's BlueZ 4.101, given 10 s.
fn remote_name(hci: &str, addr: &Addr) -> Option<String> {
    let mut child = Cmd::new("hcitool").args(["-i", hci, "name", &fmt_addr(addr)]).stdout(Stdio::piped()).stderr(Stdio::null()).spawn().ok()?;
    let start = Instant::now();
    loop {
        match child.try_wait() {
            Ok(Some(_)) => break,
            Ok(None) if start.elapsed() < Duration::from_secs(10) => std::thread::sleep(Duration::from_millis(200)),
            _ => {
                let _ = child.kill();
                let _ = child.wait();
                return None;
            }
        }
    }
    let mut out = String::new();
    std::io::Read::read_to_string(&mut child.stdout.take()?, &mut out).ok()?;
    let n = crate::phones::clean_name(out.lines().next().unwrap_or(""));
    (!n.is_empty()).then_some(n)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_arp_table_names_the_phone_at_an_address() {
        let t = "IP address       HW type     Flags       HW address            Mask     Device\n\
                 192.168.43.12    0x1         0x2         aa:bb:cc:dd:ee:01     *        wlan1\n\
                 192.168.43.13    0x1         0x0         00:00:00:00:00:00     *        wlan1\n\
                 10.0.0.2         0x1         0x2         aa:bb:cc:dd:ee:02     *        eth0\n";
        assert_eq!(arp_lookup(t, "192.168.43.12", "wlan1"), parse_addr("AA:BB:CC:DD:EE:01"));
        assert_eq!(arp_lookup(t, "192.168.43.13", "wlan1"), None, "incomplete");
        assert_eq!(arp_lookup(t, "10.0.0.2", "wlan1"), None, "another interface");
    }

    #[test]
    fn an_older_write_never_lands_after_a_newer_one() {
        let o = Ordered::new();
        let mut got = Vec::new();
        o.write(2, "t", || { got.push(2); Ok(()) });
        o.write(1, "t", || { got.push(1); Ok(()) });
        o.write(3, "t", || { got.push(3); Ok(()) });
        assert_eq!(got, vec![2, 3]);
    }
}
