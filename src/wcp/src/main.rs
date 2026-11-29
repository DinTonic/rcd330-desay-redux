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

mod bt;
mod control;
mod phones;
mod proto;
mod session;
mod ui;

// Bluetooth modules reused unchanged from the pinned public-domain carplayd checkout.
#[allow(dead_code)]
#[path = "../../carplayd/rust/carplayd/crates/wireless/src/bt_bringup.rs"]
mod bt_bringup;
#[allow(dead_code)]
#[path = "../../carplayd/rust/carplayd/crates/wireless/src/rfcomm.rs"]
mod rfcomm;
#[allow(dead_code)]
#[path = "../../carplayd/rust/carplayd/crates/wireless/src/sdp_server.rs"]
mod sdp_server;
#[allow(dead_code)]
mod ssp_agent; // our copy (src/wcp/src/ssp_agent.rs): numeric comparison and registered UUIDs

use control::Control;
use proto::Ap;
use session::{Config, FdTransport, Session};
use std::collections::HashMap;
use std::ffi::CString;
use std::fs::{self, File, OpenOptions};
use std::os::fd::OwnedFd;
use std::os::unix::net::UnixListener;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::channel;
use std::sync::Arc;
use std::time::Duration;

const CONTROL_SOCK: &str = "/tmp/run/wcp/carplay.sock";
const TO_IAP: &str = "/storage/data/pipe_wifiToiap";
const FROM_IAP: &str = "/storage/data/pipe_iapTowifi";
const RFCOMM_CHANNEL: u8 = 1;
const BT_RELEASE_AFTER: Duration = Duration::from_secs(8);

/// Wait before the next try to open iAP2 to the known phone: short while it may just be waking up, then
/// the old 15 s so a phone that is away is not paged constantly.
fn reconnect_delay(failures: usize) -> Duration {
    Duration::from_secs(match failures { 0 => 15, 1 => 2, 2 => 4, 3 => 8, _ => 15 })
}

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

fn tunnel(ctl: Control, cfg: Arc<Config>, stop: Arc<AtomicBool>) {
    std::thread::spawn(move || {
        let r = open_fifo(TO_IAP).and_then(|r| Ok((r, open_fifo(FROM_IAP)?)));
        let (r, w) = match r {
            Ok(x) => x,
            Err(e) => return log(&format!("iAP FIFO open failed: {e}")),
        };
        log("Wi-Fi iAP tunnel started");
        let mut t = FdTransport { r, w };
        let mut p = ctl;
        if let Err(e) = Session::new(&mut t, &mut p, &cfg).in_airplay_tunnel().run(&stop) {
            log(&format!("Wi-Fi iAP tunnel error: {e}"));
        }
        log("Wi-Fi iAP tunnel ended");
    });
}

struct Shared {
    ctl: Control,
    cfg: Arc<Config>,
    airplay: Arc<AtomicBool>,
    bt_stop: Arc<AtomicBool>,
    bt_busy: Arc<AtomicBool>,
    hub: Arc<ui::Hub>,
}

fn serve(mut t: FdTransport, s: &Shared) {
    s.bt_stop.store(false, Ordering::Relaxed);
    let mut p = s.ctl.clone();
    let mut session = Session::new(&mut t, &mut p, &s.cfg);
    if let Err(e) = session.run(&s.bt_stop) {
        log(&format!("session error: {e}"));
    }
    let started = session.carplay_started;
    drop(session);
    // After 0x4301 the phone may leave Bluetooth before it has joined the access point.
    if started {
        for _ in 0..60 {
            if s.airplay.load(Ordering::Relaxed) {
                return;
            }
            std::thread::sleep(Duration::from_millis(500));
        }
    }
    if !s.airplay.load(Ordering::Relaxed) {
        let _ = s.ctl.request("stop");
    }
}

/// Follow the AirPlay session: run iAP2 inside it, then release the Bluetooth iAP2 link.
fn follow_airplay(events: std::sync::mpsc::Receiver<bool>, s: Arc<Shared>) {
    let mut stop = Arc::new(AtomicBool::new(true));
    for on in events {
        stop.store(true, Ordering::Relaxed);
        s.airplay.store(on, Ordering::Relaxed);
        if on { s.hub.session_started(); } else { s.hub.session_ended(s.bt_busy.load(Ordering::Relaxed)); }
        if on {
            stop = Arc::new(AtomicBool::new(false));
            tunnel(s.ctl.clone(), s.cfg.clone(), stop.clone());
            let (bt, session) = (s.bt_stop.clone(), s.airplay.clone());
            std::thread::spawn(move || {
                std::thread::sleep(BT_RELEASE_AFTER);
                if session.load(Ordering::Relaxed) {
                    log("releasing Bluetooth iAP2 link");
                    bt.store(true, Ordering::Relaxed);
                }
            });
        } else {
            let _ = s.ctl.request("stop");
        }
    }
}

fn bluetooth(s: Arc<Shared>, hci: String, hci_index: u16, name: String, discoverable: u64) {
    if let Err(e) = bt_bringup::bring_up(&hci, &name) {
        log(&format!("Bluetooth bring-up failed: {e}"));
        std::process::exit(4);
    }
    let hub = s.hub.clone();
    if let Err(e) = bt::keep_link_keys(hci_index, move |a| hub.paired(a)) {
        log(&format!("pairing storage unavailable: {e}"));
    }
    static NEVER: AtomicBool = AtomicBool::new(false);
    std::thread::spawn(move || {
        if let Err(e) = ssp_agent::run(hci_index, &NEVER) { log(&format!("pairing agent exited: {e}")); }
    });
    std::thread::spawn(|| {
        if let Err(e) = sdp_server::run(RFCOMM_CHANNEL, &NEVER) { log(&format!("SDP server exited: {e}")); }
    });
    log(&format!("discoverable as {name}"));
    // Pairing is automatic, so stop being discoverable once a phone is known and time has passed.
    let hub = s.hub.clone();
    std::thread::spawn(move || {
        std::thread::sleep(Duration::from_secs(discoverable));
        if hub.known() {
            let _ = std::process::Command::new("hciconfig").args([hci.as_str(), "pscan"]).status();
            log("no longer discoverable; known phones can still connect");
        }
    });

    let (tx, rx) = channel::<File>();
    let busy = s.bt_busy.clone();
    let accepted = tx.clone();
    std::thread::spawn(move || loop {
        match rfcomm::accept_one(RFCOMM_CHANNEL, &NEVER) {
            Ok(Some(f)) => { let _ = accepted.send(f); }
            Ok(None) => return,
            Err(e) => {
                log(&format!("RFCOMM accept failed: {e}"));
                std::thread::sleep(Duration::from_secs(1));
            }
        }
    });
    {
        let (busy, airplay, hub) = (busy.clone(), s.airplay.clone(), s.hub.clone());
        // Try the known phones at once, most recently used first (only the chosen one after a switch), then
        // back off. A first try only after 15 s put most of the start-up time (Bluetooth up to RFCOMM open)
        // into this wait. A switch on the App-Connect screen cuts the wait short.
        std::thread::spawn(move || {
            let mut failures = 0usize;
            loop {
                let phones = hub.candidates();
                if !busy.load(Ordering::Relaxed) && !airplay.load(Ordering::Relaxed) && !phones.is_empty() {
                    let mut opened = false;
                    for phone in phones {
                        if busy.load(Ordering::Relaxed) || airplay.load(Ordering::Relaxed) { opened = true; break; }
                        match bt::connect_phone(phone) {
                            Ok(f) => {
                                log(&format!("opened iAP2 to known phone {}", phones::fmt_addr(&phone)));
                                let _ = tx.send(f);
                                opened = true;
                                break;
                            }
                            Err(e) => log(&format!("known phone {} not reachable: {e}", phones::fmt_addr(&phone))),
                        }
                    }
                    failures = if opened { 0 } else { failures + 1 };
                }
                hub.sleep(reconnect_delay(failures));
            }
        });
    }
    for f in rx {
        let Ok(w) = f.try_clone() else { continue };
        if let Some(phone) = bt::peer_of(&f) {
            if !s.hub.allowed(&phone) {
                log(&format!("{} refused: another phone was chosen on the screen", phones::fmt_addr(&phone)));
                continue;
            }
            bt::save_phone(phone);
            s.hub.phone_connected(phone);
        }
        busy.store(true, Ordering::Relaxed);
        log("phone connected over RFCOMM");
        serve(FdTransport { r: f, w }, &s);
        log("RFCOMM session ended");
        busy.store(false, Ordering::Relaxed);
        s.hub.bt_ended(s.airplay.load(Ordering::Relaxed));
    }
}

fn main() {
    let path = std::env::args().nth(1).unwrap_or_else(|| "/tmp/run/wcp/ap.env".into());
    let e = read_env(&path);
    let get = |k: &str, d: &str| e.get(k).cloned().unwrap_or_else(|| d.to_string());
    let hci = get("WCP_HCI", "hci0");
    let hci_index: u16 = hci.trim_start_matches("hci").parse().unwrap_or(0);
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
    let cfg = Arc::new(Config { name: name.clone(), bt_mac, ap });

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

    let discoverable = get("WCP_DISCOVERABLE_SECS", "300").parse().unwrap_or(300);
    let hub = ui::Hub::new(&hci, &iface, discoverable);
    let shared = Arc::new(Shared {
        ctl, cfg, hub: hub.clone(),
        airplay: Arc::new(AtomicBool::new(false)),
        bt_stop: Arc::new(AtomicBool::new(false)),
        bt_busy: Arc::new(AtomicBool::new(false)),
    });
    {
        // A switch on the App-Connect screen ends the running session, over Wi-Fi and Bluetooth.
        let (ctl, bt_stop) = (shared.ctl.clone(), shared.bt_stop.clone());
        let stop: Arc<dyn Fn() + Send + Sync> = Arc::new(move || {
            bt_stop.store(true, Ordering::Relaxed);
            let _ = ctl.request("stop");
        });
        std::thread::spawn(move || hub.serve(stop));
    }
    {
        let s = shared.clone();
        std::thread::spawn(move || follow_airplay(events, s));
    }

    if let Some(p) = test_socket {
        let _ = fs::remove_file(&p);
        let l = UnixListener::bind(&p).expect("bind test socket");
        log("test transport ready");
        for c in l.incoming().flatten() {
            let w = c.try_clone().expect("clone");
            serve(FdTransport { r: File::from(OwnedFd::from(c)), w: File::from(OwnedFd::from(w)) }, &shared);
        }
        return;
    }
    bluetooth(shared, hci, hci_index, name, discoverable);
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
