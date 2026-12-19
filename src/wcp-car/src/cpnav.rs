// SPDX-License-Identifier: GPL-3.0-or-later
//
// CarPlay's route guidance, for the cluster: the feed of navsd.rs (in the Android Auto add-on, AA's is the receiver's
// `nav` line). The stock ipodservice runs iAP2; our libcpnav.so, preloaded into it (cpnav/cpnav.c),
// declares route guidance to the iPhone and passes its messages here as datagrams on
// /tmp/run/aa/cpnav.sock: [kind][link][data], kind 1 an iAP2 message from its length field on
// (len16 id16 params), 2 link up with route guidance, 3 link down, 4 StartRouteGuidanceUpdates sent,
// 5 rejected (back to stock). The mapping:
//   RouteGuidanceUpdate (0x5201): state (0 none, 1 route set, 2 arrived, 3 loading, 4 locating,
//     5 rerouting, 6 proceed to route), the distance to the maneuver (metres, and the phone's own figure
//     and unit: 0 km, 1 mi, 2 m, 3 yd, 4 ft), distance and time remaining, the current maneuver list
//     (u16 indices, the first is the current one);
//   RouteGuidanceManeuverUpdate (0x5202): one maneuver by index: its type (the same list as navsd's
//     ManeuverType), the road after it, the driving side (0 right-hand traffic, 1 left-hand), the junction
//     type and exit angle.
// Not confirmed in a car for every case: the state values and the exit angle's convention. So a roundabout takes its exit from iAP2's RoundaboutExit1..19 types, and the
// angle only for the plain roundabout types, read as degrees clockwise from straight ahead.

#![allow(dead_code)]

use std::collections::HashMap;
use std::os::unix::net::UnixDatagram;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

use iap2_csm::messages::now_playing::{NowPlayingUpdate, PlaybackStatus};
use iap2_csm::messages::route_guidance::{RouteGuidanceManeuverUpdate, RouteGuidanceUpdate};
use iap2_csm::CsmMessage;

use crate::navsd::{NavInput, Side};
use crate::{logi, logv, logw};

pub const SOCK: &str = "/tmp/run/wcp/cluster.sock";
const MANEUVERS_KEPT: usize = 50;

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Maneuver {
    pub kind: Option<u8>,
    pub road: Option<String>,
    pub driving_side: Option<u8>,
    pub junction_type: Option<u8>,
    pub exit_angle: Option<i16>,
}

#[derive(Default)]
pub struct Guidance {
    pub state: Option<u8>,
    pub dist_m: Option<u32>,
    pub dist_display: Option<String>,
    pub dist_units: Option<u8>,
    pub dest_m: Option<u32>,
    pub time_s: Option<u64>,
    pub current: Vec<u16>,
    pub maneuvers: HashMap<u16, Maneuver>,
}

/// iAP2's distance units as Android Auto's display units (navsd::NavInput.display_unit).
fn aa_unit(units: u8) -> Option<u32> {
    match units {
        0 => Some(2), // km
        1 => Some(4), // mi
        2 => Some(1), // m
        3 => Some(7), // yd
        4 => Some(6), // ft
        _ => None,
    }
}

/// The phone's figure ("0.3", "1,2", "350") x 1000.
fn display_e3(s: &str) -> Option<u32> {
    let v: f64 = s.trim().replace(',', ".").parse().ok()?;
    (v.is_finite() && v >= 0.0).then(|| (v * 1000.0).round() as u32)
}

fn roundabout(kind: u32) -> bool {
    matches!(kind, 6 | 7 | 19 | 28..=46)
}

impl Guidance {
    /// One 0x5201 or 0x5202 (the whole frame, from 40 40). Returns false for anything else.
    pub fn feed(&mut self, frame: &[u8]) -> bool {
        if frame.len() < 6 {
            return false;
        }
        match u16::from_be_bytes([frame[4], frame[5]]) {
            0x5201 => {
                let Ok(u) = RouteGuidanceUpdate::decode(frame) else { return false };
                if u.state.is_some() {
                    self.state = u.state;
                }
                if u.distance_to_maneuver.is_some() {
                    self.dist_m = u.distance_to_maneuver;
                    self.dist_display = u.distance_to_maneuver_display;
                    self.dist_units = u.distance_to_maneuver_units;
                }
                if u.distance_remaining.is_some() {
                    self.dest_m = u.distance_remaining;
                }
                if u.time_remaining.is_some() {
                    self.time_s = u.time_remaining;
                }
                if let Some(list) = u.current_maneuver_list {
                    self.current = list.chunks(2).filter(|c| c.len() == 2).map(|c| u16::from_be_bytes([c[0], c[1]])).collect();
                }
                true
            }
            0x5202 => {
                let Ok(m) = RouteGuidanceManeuverUpdate::decode(frame) else { return false };
                let Some(i) = m.index else { return false };
                self.maneuvers.insert(
                    i,
                    Maneuver {
                        kind: m.maneuver_type,
                        road: m.after_maneuver_road_name,
                        driving_side: m.driving_side,
                        junction_type: m.junction_type,
                        exit_angle: m.exit_angle,
                    },
                );
                if self.maneuvers.len() > MANEUVERS_KEPT {
                    let keep: Vec<u16> = self.current.clone();
                    let mut idx: Vec<u16> = self.maneuvers.keys().copied().filter(|k| !keep.contains(k)).collect();
                    idx.sort_unstable();
                    for k in idx.into_iter().take(self.maneuvers.len() - MANEUVERS_KEPT) {
                        self.maneuvers.remove(&k);
                    }
                }
                true
            }
            _ => false,
        }
    }

    /// What the cluster server takes.
    pub fn nav_input(&self) -> NavInput {
        let active = matches!(self.state, Some(1 | 2 | 5 | 6));
        if !active {
            return NavInput::default();
        }
        let m = self.current.first().and_then(|i| self.maneuvers.get(i)).cloned().unwrap_or_default();
        let mut kind = m.kind.map(|k| k as u32);
        if self.state == Some(2) {
            kind = Some(12); // arrived
        }
        let lht = m.driving_side == Some(1);
        let k = kind.unwrap_or(0);
        let side = if roundabout(k) || m.junction_type == Some(1) {
            Some(if lht { Side::Left } else { Side::Right }) // clockwise in left-hand traffic
        } else if matches!(k, 4 | 18 | 26) {
            Some(if lht { Side::Right } else { Side::Left }) // the way the U-turn goes
        } else if matches!(k, 8 | 9) {
            match m.exit_angle {
                Some(a) if a < 0 => Some(Side::Left),
                Some(a) if a > 0 => Some(Side::Right),
                _ => Some(if lht { Side::Left } else { Side::Right }),
            }
        } else {
            None
        };
        // the angle round a roundabout, navsd's convention (180 straight across), for the plain types only
        let angle = match (k, m.exit_angle) {
            (6 | 7 | 19, Some(a)) => Some(((180 - a as i32).rem_euclid(360)) as u32).filter(|&v| v > 0),
            _ => None,
        };
        NavInput {
            active: true,
            maneuver: kind,
            side,
            angle,
            exit: None,
            dist_m: self.dist_m,
            display_e3: self.dist_display.as_deref().and_then(display_e3),
            display_unit: self.dist_units.and_then(aa_unit),
            dest_m: self.dest_m,
            time_s: self.time_s.map(|t| t.min(u32::MAX as u64) as u32),
            road: m.road.unwrap_or_default(),
        }
    }
}

/// CarPlay's now playing (NowPlayingUpdate, 0x5001), which libcpnav asks for with
/// StartNowPlayingUpdates (title, album, artist, the persistent id; status, app name). An update holds
/// only what changed: a new persistent id starts a new item (its fields cleared first), anything
/// else is merged.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct NowPlaying {
    pub id: Option<u64>,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub app: String,
    pub playing: Option<bool>,
}

impl NowPlaying {
    /// One 0x5001 (the whole frame, from 40 40). Returns false for anything else.
    pub fn feed(&mut self, frame: &[u8]) -> bool {
        if frame.len() < 6 || u16::from_be_bytes([frame[4], frame[5]]) != 0x5001 {
            return false;
        }
        let Ok(u) = NowPlayingUpdate::decode(frame) else { return false };
        if let Some(m) = u.media_item_attributes {
            if m.persistent_id.is_some() && m.persistent_id != self.id {
                self.id = m.persistent_id;
                self.title.clear();
                self.artist.clear();
                self.album.clear();
            }
            let clean = |s: String| s.trim_end_matches('\0').trim().to_string();
            if let Some(t) = m.title {
                self.title = clean(t);
            }
            if let Some(a) = m.artist {
                self.artist = clean(a);
            }
            if let Some(a) = m.album {
                self.album = clean(a);
            }
        }
        if let Some(p) = u.playback_attributes {
            if let Some(a) = p.app_name {
                self.app = a.trim_end_matches('\0').trim().to_string();
            }
            if let Some(st) = p.status {
                self.playing = Some(matches!(st, PlaybackStatus::Playing | PlaybackStatus::SeekForward | PlaybackStatus::SeekBackward));
            }
        }
        true
    }

    pub fn media(&self) -> crate::kombi::Media {
        crate::kombi::Media { title: self.title.clone(), artist: self.artist.clone(), album: self.album.clone(), app: self.app.clone() }
    }
}

/// The listener: datagrams in, NavInput out (only when it changed).
pub struct CpNav {
    stop: Arc<AtomicBool>,
    worker: Mutex<Option<JoinHandle<()>>>,
}

pub type NavSink = Box<dyn Fn(NavInput) + Send>;
/// CarPlay's track, None when the link went down.
pub type MediaSink = Box<dyn Fn(Option<crate::kombi::Media>) + Send>;

impl CpNav {
    /// `wcp_state`: 330 Air's ui-state (wcpstate.rs), there while its wcpd runs.
    pub fn start(path: &str, wcp_state: &str, sink: NavSink, media: MediaSink) -> Option<Arc<Self>> {
        let _ = std::fs::remove_file(path);
        let sock = match UnixDatagram::bind(path) {
            Ok(s) => s,
            Err(e) => {
                logw!("cpnav: cannot listen on {}: {}", path, e);
                return None;
            }
        };
        let _ = sock.set_read_timeout(Some(Duration::from_millis(500)));
        let stop = Arc::new(AtomicBool::new(false));
        let s2 = stop.clone();
        let wcp_state = std::path::PathBuf::from(wcp_state);
        let t = std::thread::spawn(move || run(sock, s2, sink, media, wcp_state));
        logi!("cpnav: listening on {} for CarPlay's route guidance", path);
        Some(Arc::new(CpNav { stop, worker: Mutex::new(Some(t)) }))
    }

    pub fn stop(&self) {
        self.stop.store(true, Ordering::SeqCst);
        if let Some(t) = self.worker.lock().unwrap().take() {
            let _ = t.join();
        }
    }
}

/// The link number 330 Air's wcpd sends with (its cluster.rs LINK); libcpnav's are libiAP2's, 1 to 16.
pub const WCPD_LINK: u8 = 64;

fn run(sock: UnixDatagram, stop: Arc<AtomicBool>, sink: NavSink, media: MediaSink, wcp_state: std::path::PathBuf) {
    let mut g = Guidance::default();
    let mut np = NowPlaying::default();
    let mut np_sent: Option<crate::kombi::Media> = None;
    let mut last = NavInput::default();
    let mut buf = vec![0u8; 16384];
    let mut wcpd_up = false; // wcpd's link has sent something since its last down
    while !stop.load(Ordering::SeqCst) {
        let (kind, link, data): (u8, u8, &[u8]) = match sock.recv(&mut buf) {
            Ok(n) if n >= 2 => (buf[0], buf[1], &buf[2..n]),
            Ok(_) => continue,
            // Nothing for 500 ms. A wcpd stopped during a session (the dongle pulled out, the car's standby) sends
            // no link down, and the cluster kept the last maneuver (car, 14 December 2026: the dongle out at 661 s
            // with guidance on). Its ui-state goes with it (wcp-init's teardown and restart loop): then it is down.
            Err(_) if wcpd_up && !wcp_state.exists() => {
                logi!("cpnav: link {}: 330 Air's wcpd is gone ({} removed): taken as down", WCPD_LINK, wcp_state.display());
                (3, WCPD_LINK, &[][..])
            }
            Err(_) => continue,
        };
        if link == WCPD_LINK {
            wcpd_up = kind != 3;
        }
        match kind {
            1 => {
                let mut frame = vec![0x40, 0x40];
                frame.extend_from_slice(data);
                let id = if data.len() >= 4 { u16::from_be_bytes([data[2], data[3]]) } else { 0 };
                if np.feed(&frame) {
                    let m = np.media();
                    if np_sent.as_ref() != Some(&m) {
                        logi!("cpnav: now playing \"{}\" / \"{}\" / \"{}\" ({})", m.artist, m.title, m.album, m.app);
                        media(Some(m.clone()));
                        np_sent = Some(m);
                    }
                } else if !g.feed(&frame) {
                    logv!("cpnav: link {}: message {:04x} ({} bytes) not used", link, id, data.len());
                }
            }
            2 => logi!("cpnav: link {}: CarPlay identified with route guidance", link),
            3 => {
                logi!("cpnav: link {}: down", link);
                g = Guidance::default();
                np = NowPlaying::default();
                if np_sent.take().is_some() {
                    media(None);
                }
            }
            4 => logi!("cpnav: link {}: StartRouteGuidanceUpdates sent", link),
            5 => logw!("cpnav: link {}: the iPhone rejected route guidance; CarPlay goes on without it", link),
            6 => logi!("cpnav: link {}: StartNowPlayingUpdates sent", link),
            7 => logw!("cpnav: link {}: the iPhone rejected now playing; route guidance only from the next connection", link),
            _ => {}
        }
        let n = g.nav_input();
        if n != last {
            if n.active != last.active {
                logi!("cpnav: route guidance {}", if n.active { "on" } else { "off" });
            }
            logv!("cpnav: {}", n.line());
            last = n.clone();
            sink(n);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use iap2_csm::messages::identification::IdentificationInformation;

    /// An iAP2 message from its parameters, written here (not with iap2-csm's encoder).
    fn msg(id: u16, params: &[(u16, Vec<u8>)]) -> Vec<u8> {
        let mut body = Vec::new();
        for (pid, d) in params {
            body.extend_from_slice(&((d.len() + 4) as u16).to_be_bytes());
            body.extend_from_slice(&pid.to_be_bytes());
            body.extend_from_slice(d);
        }
        let mut m = vec![0x40, 0x40];
        m.extend_from_slice(&((body.len() + 6) as u16).to_be_bytes());
        m.extend_from_slice(&id.to_be_bytes());
        m.extend(body);
        m
    }
    fn s(t: &str) -> Vec<u8> {
        let mut v = t.as_bytes().to_vec();
        v.push(0);
        v
    }
    fn update(state: u8, dist: u32, display: &str, units: u8, list: &[u16]) -> Vec<u8> {
        msg(0x5201, &[
            (1, vec![state]),
            (6, 1020u64.to_be_bytes().to_vec()),
            (7, 12_300u32.to_be_bytes().to_vec()),
            (10, dist.to_be_bytes().to_vec()),
            (11, s(display)),
            (12, vec![units]),
            (13, list.iter().flat_map(|i| i.to_be_bytes()).collect()),
        ])
    }
    fn maneuver(index: u16, kind: u8, road: &str, side: u8, angle: Option<i16>) -> Vec<u8> {
        let mut p = vec![(1, index.to_be_bytes().to_vec()), (3, vec![kind]), (4, s(road)), (8, vec![side])];
        if let Some(a) = angle {
            p.push((11, a.to_be_bytes().to_vec()));
        }
        msg(0x5202, &p)
    }

    #[test]
    fn a_right_turn_in_250_m() {
        let mut g = Guidance::default();
        assert!(g.feed(&maneuver(0, 2, "Main Street", 0, None)));
        assert!(g.feed(&maneuver(1, 6, "Ringstrasse", 0, None)));
        assert!(g.feed(&update(1, 250, "250", 2, &[0, 1])));
        let n = g.nav_input();
        assert_eq!(n.line(), "nav 1 2 - - - 250 250000 1 12300 1020\tMain Street");
        // and the cluster draws it as navsd.py would: Turn, right
        assert_eq!(crate::navsd::arrow(n.maneuver.unwrap(), n.side, n.angle, n.exit), (crate::navsd::TURN, crate::navsd::RIGHT, 0));
    }

    #[test]
    fn roundabouts_uturns_and_left_hand_traffic() {
        let mut g = Guidance::default();
        g.feed(&maneuver(3, 30, "A", 0, None)); // RoundaboutExit3, right-hand traffic
        g.feed(&update(1, 120, "0.1", 1, &[3]));
        let n = g.nav_input();
        assert_eq!((n.maneuver, n.side, n.display_e3, n.display_unit), (Some(30), Some(Side::Right), Some(100), Some(4)));
        assert_eq!(crate::navsd::arrow(30, n.side, n.angle, n.exit), (crate::navsd::ROUNDABOUT_RIGHT, 0x40, 0)); // third exit: left
        g.feed(&maneuver(3, 30, "A", 1, None)); // the same in left-hand traffic: clockwise
        assert_eq!(g.nav_input().side, Some(Side::Left));
        g.feed(&maneuver(3, 4, "B", 0, None)); // U-turn in right-hand traffic: to the left
        assert_eq!(g.nav_input().side, Some(Side::Left));
        g.feed(&maneuver(3, 6, "C", 0, Some(90))); // a plain roundabout, exit 90 deg clockwise (right)
        let n = g.nav_input();
        assert_eq!(n.angle, Some(90));
        assert_eq!(crate::navsd::arrow(6, n.side, n.angle, None), (crate::navsd::ROUNDABOUT_RIGHT, 0xC0, 0));
    }

    #[test]
    fn arrival_and_the_end() {
        let mut g = Guidance::default();
        g.feed(&maneuver(0, 2, "Main Street", 0, None));
        g.feed(&update(2, 0, "0", 2, &[0]));
        assert_eq!(g.nav_input().maneuver, Some(12));
        g.feed(&update(0, 0, "0", 2, &[]));
        assert_eq!(g.nav_input(), NavInput::default());
        assert_eq!(display_e3("1,2"), Some(1200));
    }

    #[test]
    fn the_listener_turns_datagrams_into_nav_inputs() {
        let dir = std::env::temp_dir().join(format!("cpnav-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("cpnav.sock");
        let got = Arc::new(Mutex::new(Vec::new()));
        let g2 = got.clone();
        let state = dir.join("ui-state");
        let c = CpNav::start(path.to_str().unwrap(), state.to_str().unwrap(), Box::new(move |n| g2.lock().unwrap().push(n)), Box::new(|_| {})).unwrap();
        let tx = UnixDatagram::unbound().unwrap();
        let send = |kind: u8, frame: &[u8]| {
            let mut d = vec![kind, 1];
            d.extend_from_slice(&frame[2..]); // from the length field on, as libcpnav sends it
            tx.send_to(&d, &path).unwrap();
        };
        send(1, &maneuver(0, 1, "Left Lane", 0, None));
        send(1, &update(1, 300, "300", 2, &[0]));
        std::thread::sleep(Duration::from_millis(200));
        tx.send_to(&[3, 1], &path).unwrap(); // link down
        std::thread::sleep(Duration::from_millis(200));
        c.stop();
        let got = got.lock().unwrap();
        assert_eq!(got.first().map(|n| (n.active, n.maneuver, n.road.clone())), Some((true, Some(1), "Left Lane".into())));
        assert_eq!(got.last(), Some(&NavInput::default()), "off when the link goes down");
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// wcpd stopped during guidance sends no link down; its ui-state goes, and that is the link's end. A wired link
    /// (libcpnav's) is not touched by it, nor is wcpd's while its ui-state is there.
    #[test]
    fn wcpds_link_ends_when_wcpd_is_gone() {
        let dir = std::env::temp_dir().join(format!("cpnav-wcpd-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let (path, state) = (dir.join("cpnav.sock"), dir.join("ui-state"));
        std::fs::write(&state, "state=connected\n").unwrap();
        let got = Arc::new(Mutex::new(Vec::new()));
        let g2 = got.clone();
        let c = CpNav::start(path.to_str().unwrap(), state.to_str().unwrap(), Box::new(move |n| g2.lock().unwrap().push(n)), Box::new(|_| {})).unwrap();
        let tx = UnixDatagram::unbound().unwrap();
        let send = |kind: u8, link: u8, frame: &[u8]| {
            let mut d = vec![kind, link];
            d.extend_from_slice(&frame[2..]);
            tx.send_to(&d, &path).unwrap();
        };
        send(1, WCPD_LINK, &maneuver(0, 1, "Left Lane", 0, None));
        send(1, WCPD_LINK, &update(1, 300, "300", 2, &[0]));
        std::thread::sleep(Duration::from_millis(1200));
        assert_eq!(got.lock().unwrap().last().map(|n| n.active), Some(true), "on while wcpd's ui-state is there");
        std::fs::remove_file(&state).unwrap();
        std::thread::sleep(Duration::from_millis(1200));
        assert_eq!(got.lock().unwrap().last(), Some(&NavInput::default()), "off once wcpd is gone");
        // A wired link's guidance with no wcpd at all: kept.
        send(1, 1, &maneuver(0, 1, "Left Lane", 0, None));
        send(1, 1, &update(1, 300, "300", 2, &[0]));
        std::thread::sleep(Duration::from_millis(1200));
        c.stop();
        assert_eq!(got.lock().unwrap().last().map(|n| n.active), Some(true), "a wired link's guidance stays");
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// The identification libcpnav made of the real SW0317 libiAP2's (cpnav/test/run.sh, link 1, a made-up
    /// serial): LIVI's decoder reads it, pid 30 included. It holds the firmware's own identifiers, so it is
    /// read from cpnav/out (git-ignored), after cpnav/test/run.sh; without it the test says so and passes.
    #[test]
    fn livi_decodes_the_identification_libcpnav_sends() {
        let cap = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../../cpnav/out/cpnav.cap");
        let Ok(text) = std::fs::read_to_string(&cap) else {
            eprintln!("skipped: no {} (run cpnav/test/run.sh)", cap.display());
            return;
        };
        let Some(line) = text.lines().skip_while(|l| *l != "step identification 1").find(|l| l.starts_with("1d01 ")) else {
            panic!("no identification after 'step identification 1' in {}", cap.display());
        };
        let hex = line[5..].trim();
        let frame: Vec<u8> = (0..hex.len()).step_by(2).map(|i| u8::from_str_radix(&hex[i..i + 2], 16).unwrap()).collect();
        let id = IdentificationInformation::decode(&frame).expect("decodes");
        assert_eq!(id.name, "Volkswagen");
        let rg = &id.route_guidance_display_component;
        assert_eq!(rg.len(), 1);
        assert_eq!((rg[0].id, rg[0].name.as_str(), rg[0].max_guidance_maneuver_storage_capacity), (0x2C, "Volkswagen", Some(50)));
        let ids = |b: &[u8]| -> Vec<u16> { b.chunks(2).map(|c| u16::from_be_bytes([c[0], c[1]])).collect() };
        let sent = ids(&id.messages_sent_by_accessory);
        let recv = ids(&id.messages_received_from_accessory);
        assert!(sent.ends_with(&[0x5200, 0x5203, 0x5000, 0x5002]), "route guidance, then now playing: {sent:04x?}");
        assert!(recv.ends_with(&[0x5201, 0x5202, 0x5204, 0x5001]), "{recv:04x?}");
    }

    #[test]
    fn now_playing_merges_updates_and_starts_over_with_a_new_item() {
        let p = |id: u16, d: Vec<u8>| {
            let mut v = ((d.len() + 4) as u16).to_be_bytes().to_vec();
            v.extend(id.to_be_bytes());
            v.extend(d);
            v
        };
        let mut np = NowPlaying::default();
        let item = [p(0, 7u64.to_be_bytes().to_vec()), p(1, s("Get Lucky")), p(6, s("RAM")), p(12, s("Daft Punk"))].concat();
        let playback = [p(0, vec![1]), p(7, s("Spotify"))].concat();
        assert!(np.feed(&msg(0x5001, &[(0, item), (1, playback)])));
        assert_eq!((np.title.as_str(), np.artist.as_str(), np.album.as_str(), np.app.as_str(), np.playing), ("Get Lucky", "Daft Punk", "RAM", "Spotify", Some(true)));
        // only the title changed: the rest stays
        assert!(np.feed(&msg(0x5001, &[(0, p(1, s("Lose Yourself to Dance")))])));
        assert_eq!((np.title.as_str(), np.artist.as_str()), ("Lose Yourself to Dance", "Daft Punk"));
        // paused
        assert!(np.feed(&msg(0x5001, &[(1, p(0, vec![2]))])));
        assert_eq!(np.playing, Some(false));
        // a new item without an artist or album: the old ones go
        assert!(np.feed(&msg(0x5001, &[(0, [p(0, 8u64.to_be_bytes().to_vec()), p(1, s("Intro"))].concat())])));
        assert_eq!((np.title.as_str(), np.artist.as_str(), np.album.as_str()), ("Intro", "", ""));
        assert_eq!(np.media().app, "Spotify");
        assert!(!np.feed(&msg(0x5201, &[(1, vec![1])])), "route guidance is not now playing");
    }

    #[test]
    fn now_playing_with_the_length_from_40_40() {
        let hex = "0060500100470000000c0000000000000000002a000e0001476574204c75636b7900001b000652616e646f6d20416363657373204d656d6f7269657300000e000c446166742050756e6b00001300010005000001000a00074d7573696300";
        let mut f = vec![0x40, 0x40];
        f.extend((0..hex.len()).step_by(2).map(|i| u8::from_str_radix(&hex[i..i + 2], 16).unwrap()));
        let mut np = NowPlaying::default();
        assert!(np.feed(&f));
        assert_eq!((np.title.as_str(), np.artist.as_str(), np.app.as_str(), np.playing), ("Get Lucky", "Daft Punk", "Music", Some(true)));
    }
}
