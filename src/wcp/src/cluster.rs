//! The car's instrument cluster: CarPlay route guidance and now playing, passed to a program on the radio that
//! shows them: wcp-car on `/tmp/run/wcp/cluster.sock` (docs/cluster-and-rds.md), or, on an image merged with the
//! Android Auto add-on (desay-aa), its CarLife shim on `/tmp/run/aa/cpnav.sock`, whichever listens. Both take the
//! wired path's messages too (libwcp-cpnav, or the add-on's libcpnav, in ipodservice) as datagrams, and these are
//! the same:
//!
//! ```text
//!   [kind u8][link u8][data]
//!   kind 1  an iAP2 message, data from its length field on (len16 id16 params; the length counts the 40 40)
//!        2  identified with route guidance       3  link down
//!        4  StartRouteGuidanceUpdates sent        5  rejected: route guidance off from now on
//!        6  StartNowPlayingUpdates sent           7  rejected with now playing declared: route guidance
//!                                                    only, from the next connection
//! ```
//!
//! - **Where.** Only the iAP2 session inside AirPlay declares them. The Bluetooth session ends 8 s after
//!   CarPlay starts, and a rejection there would cost the Wi-Fi hand-over.
//! - **When.** Only while the socket exists, so with nothing listening the identification is wcpd's own. Off
//!   with `WCP_CLUSTER=0`; now playing alone off with `WCP_CLUSTER_NOWPLAYING=0`.
//! - **The messages.** The same as the wired path's, which an iPhone accepted in the car (route guidance,
//!   2026-12-10): the RouteGuidanceDisplayComponent (identification parameter 30) with LIVI's values, then
//!   StartRouteGuidanceUpdates (0x5200) and StartNowPlayingUpdates (0x5000: title, album, artist, the
//!   persistent id; status, app name) once identified and authenticated.
//! - **A rejection** of an identification that declared them is put on them, as the wired path does. The
//!   identification goes out again at once without them. A flag file in `/storage/data/wcp` keeps them off
//!   (`cluster-np.rejected`: now playing, when it was declared; else `cluster-nav.rejected`: both).
use carplay_iap2_core::message::Tlv;
use std::os::unix::net::UnixDatagram;
use std::path::{Path, PathBuf};

pub const SOCK: &str = "/tmp/run/wcp/cluster.sock";
/// The Android Auto add-on's listener, used when wcp-car does not listen.
pub const ADDON_SOCK: &str = "/tmp/run/aa/cpnav.sock";
pub const STATE_DIR: &str = "/storage/data/wcp";
pub const NAV_REJECTED: &str = "cluster-nav.rejected";
pub const NP_REJECTED: &str = "cluster-np.rejected";
/// The link number in the datagrams; the wired path's are libiAP2's link numbers, 1 to 16.
pub const LINK: u8 = 64;

pub const START_NP: u16 = 0x5000;
pub const NP_UPDATE: u16 = 0x5001;
pub const STOP_NP: u16 = 0x5002;
pub const START_RG: u16 = 0x5200;
pub const RG_UPDATE: u16 = 0x5201;
pub const RG_MANEUVER: u16 = 0x5202;
pub const STOP_RG: u16 = 0x5203;
pub const LANE_GUIDANCE: u16 = 0x5204;
/// IdentificationInformation parameter 30.
pub const RG_COMPONENT_PARAM: u16 = 30;
const RG_COMPONENT_ID: u16 = 0x2C;
const RG_COMPONENT_NAME: &str = "Volkswagen";

/// What an identification declares.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Features {
    pub nav: bool,
    /// Only with `nav`.
    pub np: bool,
}

impl Features {
    pub const NONE: Features = Features { nav: false, np: false };

    pub fn any(self) -> bool {
        self.nav
    }

    /// Added to MessagesSentByAccessory (parameter 6).
    pub fn sent(self) -> Vec<u16> {
        let mut v = Vec::new();
        if self.nav {
            v.extend([START_RG, STOP_RG]);
            if self.np {
                v.extend([START_NP, STOP_NP]);
            }
        }
        v
    }

    /// Added to MessagesReceivedFromDevice (parameter 7).
    pub fn received(self) -> Vec<u16> {
        let mut v = Vec::new();
        if self.nav {
            v.extend([RG_UPDATE, RG_MANEUVER, LANE_GUIDANCE]);
            if self.np {
                v.push(NP_UPDATE);
            }
        }
        v
    }

    /// True for a message the phone sends because of them.
    pub fn takes(self, id: u16) -> bool {
        self.received().contains(&id)
    }

    pub fn describe(self) -> &'static str {
        match (self.nav, self.np) {
            (true, true) => "route guidance and now playing",
            (true, false) => "route guidance",
            _ => "nothing",
        }
    }
}

/// Does a program listen on this datagram socket? A file left by one that has gone does not count.
fn listening(path: &std::path::Path) -> bool {
    std::os::unix::net::UnixDatagram::unbound().and_then(|s| s.connect(path)).is_ok()
}

#[derive(Clone, Debug)]
pub struct Settings {
    pub on: bool,
    pub now_playing: bool,
    pub sock: PathBuf,
    pub fallback: PathBuf, // tried when nothing listens on `sock`
    pub state: PathBuf,
}

impl Settings {
    #[cfg(test)]
    pub fn off() -> Self {
        Settings { on: false, now_playing: false, sock: PathBuf::new(), fallback: PathBuf::new(), state: PathBuf::new() }
    }

    /// The socket a program listens on: `sock`, else `fallback`.
    pub fn target(&self) -> Option<PathBuf> {
        [&self.sock, &self.fallback].into_iter().find(|p| !p.as_os_str().is_empty() && listening(p)).cloned()
    }

    /// What a session identifying now declares.
    pub fn wanted(&self) -> Features {
        if !self.on || self.target().is_none() || self.state.join(NAV_REJECTED).exists() {
            return Features::NONE;
        }
        Features { nav: true, np: self.now_playing && !self.state.join(NP_REJECTED).exists() }
    }

    /// Put a rejection of an identification with `f` on them: returns the flag file written.
    pub fn reject(&self, f: Features, why: &str) -> PathBuf {
        let p = self.state.join(if f.np { NP_REJECTED } else { NAV_REJECTED });
        let _ = std::fs::write(&p, format!("{why}\n"));
        p
    }
}

/// The RouteGuidanceDisplayComponent group's value (parameter 30): the wired path's, LIVI's values.
pub fn rg_component() -> Vec<u8> {
    let mut g = Tlv::new();
    g.u16v(0, RG_COMPONENT_ID);
    g.str(1, RG_COMPONENT_NAME);
    // MaxCurrentRoadNameLength, MaxDestinationNameLength, MaxAfterManeuverRoadNameLength,
    // MaxManeuverDescriptionLength, MaxGuidanceManeuverStorageCapacity, MaxLaneGuidanceDescriptionLength,
    // MaxLaneGuidanceStorageCapacity
    for (pid, max) in (2u16..).zip([128u16, 128, 128, 128, 50, 128, 50]) {
        g.u16v(pid, max);
    }
    g.0
}

/// StartRouteGuidanceUpdates (0x5200): the component, then SourceName, SourceSupportsRouteGuidance,
/// SupportsExitInfo and the time zone offset, each asked for.
pub fn start_route_guidance() -> Vec<u8> {
    let mut t = Tlv::new();
    t.u16v(0, RG_COMPONENT_ID);
    for pid in 1..=4 {
        t.none(pid);
    }
    t.0
}

/// StartNowPlayingUpdates (0x5000): MediaItemAttributes (the persistent id, title, album, artist) and
/// PlaybackAttributes (status, app name).
pub fn start_now_playing() -> Vec<u8> {
    let mut item = Tlv::new();
    for pid in [0, 1, 6, 12] {
        item.none(pid);
    }
    let mut playback = Tlv::new();
    playback.none(0);
    playback.none(7);
    let mut t = Tlv::new();
    t.bytes(0, &item.0);
    t.bytes(1, &playback.0);
    t.0
}

/// The datagrams of one iAP2 session.
pub struct Link {
    sock: Option<UnixDatagram>,
    path: PathBuf,
    pub up: bool,
}

impl Link {
    pub fn new(path: &Path) -> Self {
        let sock = UnixDatagram::unbound().ok();
        if let Some(s) = &sock {
            let _ = s.set_nonblocking(true); // a listener that stopped reading must never hold up iAP2
        }
        Link { sock, path: path.to_path_buf(), up: false }
    }

    /// Fire and forget: nobody listening, or a full queue, drops it.
    pub fn notify(&self, kind: u8, data: &[u8]) {
        let Some(s) = &self.sock else { return };
        let mut b = Vec::with_capacity(2 + data.len());
        b.push(kind);
        b.push(LINK);
        b.extend_from_slice(data);
        let _ = s.send_to(&b, &self.path);
    }
}

/// Counts of what went to the cluster, for the end-of-session line.
#[derive(Default)]
pub struct Counts {
    pub rg: u32,
    pub maneuvers: u32,
    pub lanes: u32,
    pub np: u32,
}

impl Counts {
    /// Counts `id`; true for one of the first three of its kind (logged in full).
    pub fn add(&mut self, id: u16) -> bool {
        let n = match id {
            RG_UPDATE => &mut self.rg,
            RG_MANEUVER => &mut self.maneuvers,
            LANE_GUIDANCE => &mut self.lanes,
            _ => &mut self.np,
        };
        *n += 1;
        *n <= 3
    }

    pub fn line(&self) -> String {
        format!(
            "to the cluster: {} route guidance updates, {} maneuvers, {} lane guidance, {} now playing",
            self.rg, self.maneuvers, self.lanes, self.np
        )
    }
}

/// The message as a datagram's data: from its length field on. `payload` is the session payload, 40 40 first.
pub fn message_data(payload: &[u8]) -> &[u8] {
    &payload[2.min(payload.len())..]
}

/// The identification parameters a rejection lists that are not about these features.
pub fn others(rejected: &[u16]) -> Vec<u16> {
    rejected.iter().copied().filter(|p| !matches!(*p, 6 | 7 | RG_COMPONENT_PARAM)).collect()
}

/// True when a rejection is put on the features: it lists parameter 6, 7 or 30, or nothing.
pub fn blames_features(rejected: &[u16]) -> bool {
    rejected.is_empty() || others(rejected).len() < rejected.len()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::proto::find_param;

    fn hex(s: &str) -> Vec<u8> {
        let s: String = s.split_whitespace().collect();
        (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
    }

    /// The bodies are the wired path's, byte for byte (desay-aa cpnav/test/check.py, the messages from 40 40
    /// on: the length and id are added by the link).
    #[test]
    fn the_start_messages_are_the_wired_paths() {
        assert_eq!(start_route_guidance(), hex("000600 00002c 00040001 00040002 00040003 00040004"));
        assert_eq!(
            start_now_playing(),
            hex("0014 0000 00040000 00040001 00040006 0004000c 000c 0001 00040000 00040007")
        );
    }

    #[test]
    fn the_component_has_the_wired_values() {
        let g = rg_component();
        assert_eq!(find_param(&g, 0).unwrap(), &[0, 0x2C]);
        assert_eq!(find_param(&g, 1).unwrap(), b"Volkswagen\0");
        assert_eq!(find_param(&g, 6).unwrap(), &[0, 50], "MaxGuidanceManeuverStorageCapacity");
        assert_eq!(find_param(&g, 8).unwrap(), &[0, 50]);
        assert!(find_param(&g, 9).is_none());
    }

    #[test]
    fn message_lists() {
        let both = Features { nav: true, np: true };
        assert_eq!(both.sent(), vec![0x5200, 0x5203, 0x5000, 0x5002]);
        assert_eq!(both.received(), vec![0x5201, 0x5202, 0x5204, 0x5001]);
        let nav = Features { nav: true, np: false };
        assert_eq!(nav.received(), vec![0x5201, 0x5202, 0x5204]);
        assert!(!nav.takes(0x5001));
        assert!(Features::NONE.sent().is_empty() && !Features::NONE.takes(0x5201));
    }

    fn dir(tag: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("wcp-cluster-{tag}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&d).unwrap();
        d
    }

    #[test]
    fn declared_only_while_someone_listens_and_until_rejected() {
        let d = dir("wanted");
        let s = Settings { on: true, now_playing: true, sock: d.join("cluster.sock"), fallback: d.join("cpnav.sock"), state: d.clone() };
        assert_eq!(s.wanted(), Features::NONE, "no listener");
        let _l = UnixDatagram::bind(&s.sock).unwrap();
        assert_eq!(s.wanted(), Features { nav: true, np: true });
        assert_eq!(Settings { now_playing: false, ..s.clone() }.wanted(), Features { nav: true, np: false });
        assert_eq!(Settings { on: false, ..s.clone() }.wanted(), Features::NONE);
        let f = s.reject(Features { nav: true, np: true }, "test");
        assert_eq!(f, d.join(NP_REJECTED));
        assert_eq!(s.wanted(), Features { nav: true, np: false }, "now playing takes the blame first");
        s.reject(Features { nav: true, np: false }, "test");
        assert_eq!(s.wanted(), Features::NONE);
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn wcp_car_first_then_the_add_on() {
        let d = dir("target");
        let s = Settings { on: true, now_playing: true, sock: d.join("cluster.sock"), fallback: d.join("cpnav.sock"), state: d.clone() };
        assert_eq!(s.target(), None);
        let _addon = UnixDatagram::bind(&s.fallback).unwrap();
        assert_eq!(s.target(), Some(s.fallback.clone()), "only the add-on listens");
        let _car = UnixDatagram::bind(&s.sock).unwrap();
        assert_eq!(s.target(), Some(s.sock.clone()), "wcp-car first");
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn which_rejections_are_put_on_the_features() {
        assert!(blames_features(&[]));
        assert!(blames_features(&[30]));
        assert!(blames_features(&[6, 20]));
        assert_eq!(others(&[6, 20, 30]), vec![20]);
        assert!(!blames_features(&[24]));
    }

    #[test]
    fn datagrams_carry_kind_link_and_the_message() {
        let d = dir("link");
        let rx = UnixDatagram::bind(d.join("s")).unwrap();
        let l = Link::new(&d.join("s"));
        l.notify(1, message_data(&[0x40, 0x40, 0x00, 0x0A, 0x52, 0x01, 0, 4, 0, 1]));
        let mut b = [0u8; 64];
        let n = rx.recv(&mut b).unwrap();
        assert_eq!(&b[..n], &[1, LINK, 0x00, 0x0A, 0x52, 0x01, 0, 4, 0, 1]);
        Link::new(&d.join("nobody")).notify(3, &[]); // nobody listening: no error, no wait
        let _ = std::fs::remove_dir_all(&d);
    }
}
