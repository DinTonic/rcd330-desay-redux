//! wcpd - wireless CarPlay accessory daemon. Hardware-unverified candidate; see the project README.

// Every log line, ours and the reused carplayd modules' (declared below, so they see this macro instead of
// std's), starts with the uptime in seconds, as wcp-init's and the CarPlay hook's lines do. Lines up the
// three logs against the kernel log when reading a run from the radio.
macro_rules! println {
    () => { $crate::stamped(String::new()) };
    ($($arg:tt)*) => { $crate::stamped(format!($($arg)*)) };
}
pub(crate) fn stamped(line: String) {
    use std::io::Write;
    let up = std::fs::read_to_string("/proc/uptime").unwrap_or_default();
    let up = up.split_whitespace().next().unwrap_or("?");
    let _ = writeln!(std::io::stdout().lock(), "[{up}] {line}");
}

mod android;
mod broker;
mod bt;
mod cluster;
mod control;
mod phones;
mod proto;
mod sdp;
mod session;
mod ui;

// Bluetooth modules reused unchanged from the pinned public-domain carplayd checkout.
#[allow(dead_code)]
#[path = "../../carplayd/rust/carplayd/crates/wireless/src/bt_bringup.rs"]
mod bt_bringup;
#[allow(dead_code)]
mod ssp_agent; // our copy (src/wcp/src/ssp_agent.rs): numeric comparison only, in the pairing window

use broker::{Action, Link, Paged};
use control::{Control, Event};
use proto::Ap;
use proto::AirPlayInfo;
use session::{Config, FdTransport, Platform, Session};
use std::collections::HashMap;
use std::ffi::CString;
use std::fs::{self, File, OpenOptions};
use std::os::fd::{AsRawFd, OwnedFd};
use std::os::unix::net::UnixListener;
use std::sync::atomic::{AtomicBool, AtomicU16, Ordering};
use std::sync::mpsc::channel;
use std::sync::Arc;
use std::time::{Duration, Instant};
use ui::Hub;

const CONTROL_SOCK: &str = "/tmp/run/wcp/carplay.sock";
const TO_IAP: &str = "/storage/data/pipe_wifiToiap";
const FROM_IAP: &str = "/storage/data/pipe_iapTowifi";
const RFCOMM_CHANNEL: u8 = 1;
/// Emulator test mode: the phones on the test sockets, as kernel-order addresses (0C:DB:EA:F0:BE:C3, the emulator
/// test's "Test iPhone 15", and 02:00:00:00:AA:01).
const TEST_IPHONE: [u8; 6] = [0xc3, 0xbe, 0xf0, 0xea, 0xdb, 0x0c];
const TEST_ANDROID: [u8; 6] = [0x01, 0xaa, 0x00, 0x00, 0x00, 0x02];

fn log(m: &str) {
    println!("[wcpd] {m}");
}

fn read_env(path: &str) -> HashMap<String, String> {
    let mut m = HashMap::new();
    for l in fs::read_to_string(path).unwrap_or_default().lines() {
        if let Some((k, v)) = l.split_once('=') {
            m.insert(k.trim().to_string(), v.trim().trim_matches('"').to_string());
        }
    }
    m
}

fn parse_mac(s: &str) -> Option<[u8; 6]> {
    let v: Vec<u8> = s.trim().split(':').filter_map(|x| u8::from_str_radix(x, 16).ok()).collect();
    v.try_into().ok()
}

/// Link-local IPv6 addresses of `iface` from /proc/net/if_inet6, when IPv6 is loaded.
fn link_local(table: &str, iface: &str) -> Vec<String> {
    table.lines().filter_map(|l| {
        let f: Vec<&str> = l.split_whitespace().collect();
        if f.len() < 6 || f[5] != iface || f[3] != "20" || f[0].len() != 32 {
            return None;
        }
        let groups: Vec<&str> = (0..8).map(|i| &f[0][i * 4..i * 4 + 4]).collect();
        Some(groups.join(":"))
    }).collect()
}

fn mkfifo(path: &str) {
    let c = CString::new(path).unwrap();
    unsafe { libc::mkfifo(c.as_ptr(), 0o660) };
}

/// Opened read-write so neither side blocks waiting for the stock AirPlay thread.
fn open_fifo(path: &str) -> std::io::Result<File> {
    OpenOptions::new().read(true).write(true).open(path)
}

/// Whatever the last session left in the FIFO from the AirPlay bridge: read and dropped, so the new tunnel starts clean.
fn drain(f: &File) -> usize {
    let fd = f.as_raw_fd();
    let flags = unsafe { libc::fcntl(fd, libc::F_GETFL) };
    unsafe { libc::fcntl(fd, libc::F_SETFL, flags | libc::O_NONBLOCK) };
    let (mut b, mut n) = ([0u8; 4096], 0);
    loop {
        let r = unsafe { libc::read(fd, b.as_mut_ptr() as *mut libc::c_void, b.len()) };
        if r <= 0 {
            break;
        }
        n += r as usize;
    }
    unsafe { libc::fcntl(fd, libc::F_SETFL, flags) };
    n
}

/// The iAP2 session inside AirPlay (cluster.rs), until `stop`.
fn tunnel(ctl: Control, cfg: Arc<Config>, stop: Arc<AtomicBool>) -> std::thread::JoinHandle<()> {
    std::thread::spawn(move || {
        let r = open_fifo(TO_IAP).and_then(|r| Ok((r, open_fifo(FROM_IAP)?)));
        let (r, w) = match r {
            Ok(x) => x,
            Err(e) => return log(&format!("iAP FIFO open failed: {e}")),
        };
        let stale = drain(&r) + drain(&w);
        if stale > 0 {
            log(&format!("{stale} bytes left from the last session dropped"));
        }
        log("Wi-Fi iAP tunnel started");
        let mut t = FdTransport { r, w };
        let mut p = ctl;
        if let Err(e) = Session::new(&mut t, &mut p, &cfg).in_airplay_tunnel().run(&stop) {
            log(&format!("Wi-Fi iAP tunnel error: {e}"));
        }
        log("Wi-Fi iAP tunnel ended");
    })
}

/// Follow the CarPlay hook's events: the radio's power, and the AirPlay session (tell the broker, and run iAP2 inside
/// it). The old tunnel is given 2 s to end before a new one reads the same FIFOs; a tunnel stuck in a write is left
/// behind rather than holding up every later event.
fn follow_airplay(events: std::sync::mpsc::Receiver<Event>, hub: Arc<Hub>, ctl: Control, cfg: Arc<Config>) {
    let mut stop = Arc::new(AtomicBool::new(true));
    let mut running: Option<std::sync::mpsc::Receiver<()>> = None;
    for e in events {
        let (on, token) = match e {
            Event::Power(on) => {
                hub.power(on);
                continue;
            }
            Event::Iap(on, token) => (on, token),
        };
        stop.store(true, Ordering::Relaxed);
        if let Some(done) = running.take() {
            if done.recv_timeout(Duration::from_secs(2)).is_err() {
                log("the last Wi-Fi iAP tunnel did not end in 2 s: left behind");
            }
        }
        hub.airplay(on, token);
        if on {
            stop = Arc::new(AtomicBool::new(false));
            let (tx, rx) = std::sync::mpsc::channel();
            let (c, cf, st) = (ctl.clone(), cfg.clone(), stop.clone());
            std::thread::spawn(move || {
                let _ = tunnel(c, cf, st).join();
                let _ = tx.send(());
            });
            running = Some(rx);
        }
    }
}

/// The CarPlay service, as an iAP2 session over Bluetooth uses it: the hook's number for the session it starts goes
/// to the broker, so AirPlay is credited to this session only.
struct Numbered<'a> {
    ctl: Control,
    hub: &'a Hub,
    sid: u64,
}

impl Platform for Numbered<'_> {
    fn certificate(&mut self) -> Result<Vec<u8>, String> {
        self.ctl.certificate()
    }
    fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
        self.ctl.sign(challenge)
    }
    fn start_airplay(&mut self) -> Result<AirPlayInfo, String> {
        let i = self.ctl.start_airplay()?;
        if let Some(g) = i.gen {
            self.hub.carplay_token(self.sid, g);
        }
        Ok(i)
    }
    fn phone_asking(&mut self, asking: bool) {
        self.hub.phone_asking(self.sid, asking);
    }
}

/// One phone's iAP2 session over Bluetooth, session `sid` of the broker's, on a thread of its own (so a session's
/// stop never waits behind another one's set-up). Its stop flag was made when the broker admitted it.
fn serve(f: File, sid: u64, hub: Arc<Hub>, ctl: Control, cfg: Arc<Config>) {
    let stop = hub.iap2_stop(sid);
    let Ok(w) = f.try_clone() else { return hub.iap2_ended(sid, false) };
    if stop.load(Ordering::Relaxed) {
        log("RFCOMM session stopped before it began (another phone was chosen)");
        return hub.iap2_ended(sid, false);
    }
    log("phone connected over RFCOMM");
    let mut t = FdTransport { r: f, w };
    let mut p = Numbered { ctl, hub: &hub, sid };
    let mut session = Session::new(&mut t, &mut p, &cfg);
    if let Err(e) = session.run(&stop) {
        log(&format!("session error: {e}"));
    }
    let sent = session.carplay_started;
    drop(session);
    log("RFCOMM session ended");
    hub.iap2_ended(sid, sent);
}

fn serve_thread(f: File, sid: u64, hub: &Arc<Hub>, ctl: &Control, cfg: &Arc<Config>) {
    let (h, c, cf) = (hub.clone(), ctl.clone(), cfg.clone());
    std::thread::spawn(move || serve(f, sid, h, c, cf));
}

/// The page timeout set on the dongle now (HCI Write Page Timeout, slots); 0 before the first page or after a failed
/// setting.
static PAGE_TIMEOUT: AtomicU16 = AtomicU16::new(0);

/// Set the page timeout (a nudge pages too, so it gets the normal one); remembered only once hciconfig took it.
fn set_page_timeout(hci: &str, timeout: u16) {
    if PAGE_TIMEOUT.load(Ordering::Relaxed) == timeout {
        return;
    }
    let ok = std::process::Command::new("hciconfig").args([hci, "pageto", &timeout.to_string()]).status().is_ok_and(|s| s.success());
    PAGE_TIMEOUT.store(if ok { timeout } else { 0 }, Ordering::Relaxed);
}

/// The pager's lines (page, nudge) said again, counted rather than logged (phones::Repeats).
static PAGER_SAID: std::sync::Mutex<phones::Repeats> = std::sync::Mutex::new(phones::Repeats::new());

/// A pager line about `phone`, unless it says again what the last one on `topic` said (`what`; None: always logged).
fn pager_log(phone: &[u8; 6], topic: &'static str, what: Option<&str>, line: String) {
    let line = PAGER_SAID.lock().unwrap_or_else(|e| e.into_inner()).line(phone, topic, what, line);
    if let Some(l) = line {
        log(&l);
    }
}

/// Page a phone and open iAP2 to it. Each attempt's time and error is logged, the first of a run of the same failure
/// only: one iPhone never answered the car's page (car, 2026-12-12), and whether a longer page reaches it is still open.
fn page(hci: &str, phone: [u8; 6], timeout: u16) -> Result<File, Paged> {
    set_page_timeout(hci, timeout);
    let who = phones::fmt_addr(&phone);
    let t = Instant::now();
    let r = bt::connect_phone(phone);
    let took = t.elapsed().as_secs_f32();
    let secs = timeout as f32 * 0.000625;
    match r {
        Ok(f) => {
            pager_log(&phone, "page", None, format!("opened iAP2 to known phone {who} ({took:.1} s, page timeout {secs:.2} s)"));
            Ok(f)
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            pager_log(&phone, "page", Some(&format!("{e}")), format!("known phone {who}: {e}"));
            Err(Paged::NoIap2)
        }
        Err(e) => {
            let no_answer = matches!(e.raw_os_error(), Some(libc::EHOSTDOWN) | Some(libc::ETIMEDOUT));
            let errno = e.raw_os_error().unwrap_or(0);
            pager_log(&phone, "page", Some(&format!("{errno} {timeout}")),
                format!("known phone {who} not reachable after {took:.1} s (page timeout {secs:.2} s): {e} (errno {errno})"));
            Err(if no_answer { Paged::NoAnswer } else { Paged::Failed })
        }
    }
}

/// Nudge an Android phone into Android Auto's wireless set-up (android.rs): open and close its headset gateway, then
/// wait for its set-up. (reached its gateway, its set-up came) Logged as a page is: the first of a run of nudges that
/// came to nothing in full, the rest counted.
fn nudge(hub: &Hub, phone: [u8; 6], chosen: bool) -> (bool, bool) {
    const NO_SETUP: &str = "no setup";
    let who = phones::fmt_addr(&phone);
    let since = Instant::now();
    // the last nudge came to nothing: this one's start is logged only if it ends otherwise (its last line says so)
    let again = PAGER_SAID.lock().unwrap_or_else(|e| e.into_inner()).last_was(&phone, "nudge", NO_SETUP);
    let link = match bt::nudge_headset(phone) {
        Ok((link, ch)) => {
            if !again {
                log(&format!("android: nudged {who} (its headset gateway, channel {ch}, held until its set-up comes, {} s at most)",
                    android::HEADSET_HOLD.as_secs()));
            }
            link
        }
        Err(e) => {
            pager_log(&phone, "nudge", Some(&format!("{e}")), format!("android: {who} not nudged: {e}"));
            return (false, false);
        }
    };
    let opened = Instant::now();
    let soon = hub.aa.wait_arrival_since(&phone, since, opened + android::HEADSET_HOLD);
    drop(link);
    let held = opened.elapsed().as_secs_f32();
    // A phone chosen on the screen is nudged again sooner. The Pixel opened its setup within 0.5 s of each nudge that
    // worked, and once only on the second, which came 15 s after the first (car, 2026-12-12).
    let came = soon || hub.aa.wait_arrival_since(&phone, since, opened + Duration::from_secs(if chosen { 6 } else { 12 }));
    if came {
        pager_log(&phone, "nudge", None, format!("android: {who}'s headset gateway closed after {held:.1} s{}",
            if soon { ": its set-up came" } else { "; its set-up came after" }));
    } else {
        pager_log(&phone, "nudge", Some(NO_SETUP), format!("android: {who}'s headset gateway closed after {held:.1} s; it did not \
            open the setup (Android Auto's wireless mode off, or the phone busy)"));
    }
    (true, came)
}

/// bt_bringup::bring_up's steps, each timed: one of the steps after the firmware sometimes waits out the kernel's 10 s
/// HCI timeout (wcpd's start took 10 s here in the car on 2026-12-12; in another start, wcp-init's firmware step), and
/// the log says which. Visible (`piscan`) only while new pairings are accepted.
fn bluetooth_up(hci: &str, name: &str, visible: bool) -> std::io::Result<()> {
    let class = format!("0x{:06x}", bt_bringup::CLASS_OF_DEVICE);
    let eir: String = bt_bringup::eir_bytes(name).iter().map(|b| format!("{b:02x}")).collect();
    let started = Instant::now();
    let scan = if visible { "piscan" } else { "pscan" };
    for args in [vec![hci, "up"], vec![hci, "class", class.as_str()], vec![hci, "name", name], vec![hci, "inqdata", eir.as_str()], vec![hci, scan]] {
        let t = Instant::now();
        let status = std::process::Command::new("hciconfig").args(&args).status()?;
        let took = t.elapsed();
        if took > Duration::from_millis(1500) {
            log(&format!("Bluetooth: hciconfig {} took {:.1} s", args[1..].join(" ").chars().take(24).collect::<String>(), took.as_secs_f32()));
        }
        if !status.success() {
            return Err(std::io::Error::other(format!("hciconfig {:?} failed: {status}", &args[1..])));
        }
    }
    log(&format!("Bluetooth up in {:.1} s", started.elapsed().as_secs_f32()));
    Ok(())
}

/// The reconnect loop: the broker's plan, carried out. An admitted link is served on a thread of its own.
fn reach_phones(hub: Arc<Hub>, hci: String, ctl: Control, cfg: Arc<Config>) {
    loop {
        match hub.plan() {
            Action::Wait(d) => hub.sleep(d),
            Action::Page { phone, timeout } => match page(&hci, phone, timeout) {
                Ok(f) => {
                    hub.paged(phone, Paged::Opened);
                    if let Some(sid) = hub.link_in(phone, Link::Iap2, false) {
                        serve_thread(f, sid, &hub, &ctl, &cfg);
                    }
                }
                Err(r) => hub.paged(phone, r),
            },
            Action::Nudge { phone, chosen } => {
                set_page_timeout(&hci, broker::PAGE_NORMAL);
                let (reached, came) = nudge(&hub, phone, chosen);
                hub.nudged(phone, reached, came);
            }
        }
    }
}

fn bluetooth(hub: Arc<Hub>, ctl: Control, cfg: Arc<Config>, hci: String, name: String, aa: Option<android::Wifi>) {
    let index: u16 = hci.trim_start_matches("hci").parse().unwrap_or(0);
    let open = hub.pairing_open.load(Ordering::Relaxed);
    if let Err(e) = bluetooth_up(&hci, &name, open) {
        log(&format!("Bluetooth bring-up failed: {e}"));
        std::process::exit(4);
    }
    let (h, k) = (hub.clone(), hub.clone());
    if let Err(e) = bt::keep_link_keys(index, move |a| k.accepts_key(a), move |a| h.paired(a)) {
        log(&format!("pairing storage unavailable: {e}"));
    }
    static NEVER: AtomicBool = AtomicBool::new(false);
    let (h, gate) = (hub.clone(), hub.pairing_open.clone());
    std::thread::spawn(move || {
        if let Err(e) = ssp_agent::run(index, &NEVER, open, gate, move |a, code| h.pairing_seen(a, code)) {
            log(&format!("pairing agent exited: {e}"));
        }
    });
    let records = android::all_records(RFCOMM_CHANNEL, aa.is_some());
    std::thread::spawn(move || {
        if let Err(e) = sdp::run(records, &NEVER) {
            log(&format!("SDP server exited: {e}"));
        }
    });
    if let Some(w) = aa {
        log(&format!("android: Android Auto offered on RFCOMM channel {} (the phone is sent to {}:{})", android::AA_CHANNEL, w.ip, w.port));
        let h = hub.clone();
        std::thread::spawn(move || android::serve(w, h));
    }
    let listener = match bt::listen(RFCOMM_CHANNEL) {
        Ok(l) => l,
        Err(e) => {
            log(&format!("RFCOMM listen on channel {RFCOMM_CHANNEL} failed: {e}"));
            std::process::exit(4);
        }
    };
    log(&format!("{name}: {}", if open { "visible, open to new pairings" } else { "known phones can connect; new pairings from Add phone" }));
    hub.bluetooth_ready();
    {
        let (h, hci, c, cf) = (hub.clone(), hci.clone(), ctl.clone(), cfg.clone());
        std::thread::spawn(move || reach_phones(h, hci, c, cf));
    }
    loop {
        match bt::accept(&listener) {
            Ok((f, Some(peer))) => {
                if let Some(sid) = hub.link_in(peer, Link::Iap2, true) {
                    serve_thread(f, sid, &hub, &ctl, &cfg);
                }
            }
            Ok((_, None)) => log("an iAP2 link without a peer address: closed"),
            Err(e) => {
                log(&format!("RFCOMM accept failed: {e}"));
                std::thread::sleep(Duration::from_secs(1));
            }
        }
    }
}

fn main() {
    let path = std::env::args().nth(1).unwrap_or_else(|| "/tmp/run/wcp/ap.env".into());
    let e = read_env(&path);
    let get = |k: &str, d: &str| e.get(k).cloned().unwrap_or_else(|| d.to_string());
    let hci = get("WCP_HCI", "hci0");
    let test_socket = e.get("WCP_TEST_SOCKET").cloned();
    let iface = get("WCP_IFACE", "wlan1");
    let name = get("WCP_NAME", "RCD 330");

    // The radio's kernel (3.14) has /sys/class/bluetooth/hciN/address; newer kernels (the dongle VM) do not,
    // so WCP_BT_ADDR, when set, is used instead.
    let mac_text = if let Some(a) = e.get("WCP_BT_ADDR") {
        a.clone()
    } else if test_socket.is_some() {
        "02:00:00:00:00:01".into()
    } else {
        fs::read_to_string(format!("/sys/class/bluetooth/{hci}/address")).unwrap_or_default()
    };
    let Some(bt_mac) = parse_mac(&mac_text) else {
        log("no Bluetooth address");
        std::process::exit(2);
    };
    let _ = fs::write("/tmp/run/wcp/btaddr", mac_text.trim().to_uppercase());

    let mut ips = link_local(&fs::read_to_string("/proc/net/if_inet6").unwrap_or_default(), &iface);
    ips.push(get("WCP_IP", "192.168.43.1"));
    let ap = Ap { ssid: get("WCP_SSID", ""), psk: get("WCP_PSK", ""), channel: get("WCP_CHANNEL", "36").parse().unwrap_or(36), ips };
    if ap.ssid.is_empty() || ap.psk.len() < 8 {
        log("access point settings are missing");
        std::process::exit(2);
    }
    // Route guidance and now playing for the car's cluster (cluster.rs): declared to the iPhone inside AirPlay
    // only while a program listens on the socket.
    let cluster = cluster::Settings {
        on: get("WCP_CLUSTER", "1") == "1",
        now_playing: get("WCP_CLUSTER_NOWPLAYING", "1") == "1",
        sock: cluster::SOCK.into(),
        fallback: cluster::ADDON_SOCK.into(),
        state: cluster::STATE_DIR.into(),
    };
    log(&if cluster.on {
        format!("cluster: route guidance{} for a listener on {} or {}", if cluster.now_playing { " and now playing" } else { "" }, cluster.sock.display(), cluster.fallback.display())
    } else {
        "cluster: off (WCP_CLUSTER=0)".to_string()
    });
    // Wireless Android Auto (android.rs): the access point's details for the phone, and where it connects.
    let aa = if get("WCP_ANDROID", "0") != "1" {
        log("android: off (WCP_ANDROID=0)");
        None
    } else {
        let wifi = |bssid: String| android::Wifi {
            ssid: ap.ssid.clone(), psk: ap.psk.clone(), bssid, ip: get("WCP_IP", "192.168.43.1"), port: get("WCP_AA_PORT", "5288").parse().unwrap_or(5288),
        };
        match android::bssid(&iface) {
            Some(bssid) => Some(wifi(bssid)),
            None if test_socket.is_some() => Some(wifi("02:00:00:00:00:02".into())),
            None => {
                log(&format!("android: no address for {iface}: Android Auto off"));
                None
            }
        }
    };
    let cfg = Arc::new(Config { name: name.clone(), bt_mac, ap, cluster });

    // The broker first, so the screen has ui-state ("starting") and ui.sock while the CarPlay service comes up.
    let window = Duration::from_secs(get("WCP_DISCOVERABLE_SECS", "300").parse().unwrap_or(300));
    let settings = broker::Settings { btname: name.clone(), window, android: aa.is_some(), pair_at_start: get("WCP_PAIR_AT_START", "0") == "1" };
    let hub = Hub::new(&hci, &iface, settings, test_socket.is_none());
    {
        let h = hub.clone();
        std::thread::spawn(move || h.serve());
    }

    mkfifo(TO_IAP);
    mkfifo(FROM_IAP);
    let (tx, events) = channel();
    let ctl = match Control::connect(CONTROL_SOCK, Duration::from_secs(120), tx) {
        Ok(c) => c,
        Err(e) => {
            log(&format!("carplayservice control socket unavailable: {e}"));
            std::process::exit(3);
        }
    };
    hub.set_control(ctl.clone());
    {
        let (h, c, cfg) = (hub.clone(), ctl.clone(), cfg.clone());
        std::thread::spawn(move || follow_airplay(events, h, c, cfg));
    }

    // Emulator only: the Android Auto setup on a local socket, as the phone would run it over RFCOMM, from TEST_ANDROID.
    if let (Some(p), Some(w)) = (e.get("WCP_TEST_AA_SOCKET").cloned(), aa.clone()) {
        let _ = fs::remove_file(&p);
        let l = UnixListener::bind(&p).expect("bind Android Auto test socket");
        let h = hub.clone();
        std::thread::spawn(move || {
            for c in l.incoming().flatten() {
                android::take(File::from(OwnedFd::from(c)), TEST_ANDROID, &w, &h);
            }
        });
    }
    if let Some(p) = test_socket {
        let _ = fs::remove_file(&p);
        let l = UnixListener::bind(&p).expect("bind test socket");
        log("test transport ready");
        hub.bluetooth_ready(); // no Bluetooth to bring up: ready at once
        // As a phone's RFCOMM link is taken (bluetooth()), under the broker, from TEST_IPHONE.
        for c in l.incoming().flatten() {
            if let Some(sid) = hub.link_in(TEST_IPHONE, Link::Iap2, true) {
                serve(File::from(OwnedFd::from(c)), sid, hub.clone(), ctl.clone(), cfg.clone());
            }
        }
        return;
    }
    bluetooth(hub, ctl, cfg, hci, name, aa);
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn parses_bluetooth_address() {
        assert_eq!(parse_mac("00:E0:4C:01:02:03\n"), Some([0, 0xE0, 0x4C, 1, 2, 3]));
        assert_eq!(parse_mac("nope"), None);
    }
    #[test]
    fn finds_link_local_address_for_interface() {
        let t = "fe800000000000000000000000000001 03 40 20 80 wlan1\nfe800000000000000000000000000002 02 40 20 80 usb0\n";
        assert_eq!(link_local(t, "wlan1"), vec!["fe80:0000:0000:0000:0000:0000:0000:0001"]);
    }
}
