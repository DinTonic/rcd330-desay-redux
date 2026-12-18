//! iAP2 message bodies used by the wireless flow. Layouts follow the public carplayd code and the
//! message catalog in its `spec.rs`; none of this has been accepted by a real iPhone on this radio.
use crate::cluster::{self, Features};
use carplay_iap2_core::message::Tlv;

pub const REQ_CERT: u16 = 0xAA00;
pub const CERT: u16 = 0xAA01;
pub const REQ_SIGN: u16 = 0xAA02;
pub const SIGN: u16 = 0xAA03;
pub const AUTH_FAILED: u16 = 0xAA04;
pub const AUTH_OK: u16 = 0xAA05;
pub const START_ID: u16 = 0x1D00;
pub const ID_INFO: u16 = 0x1D01;
pub const ID_ACCEPTED: u16 = 0x1D02;
pub const ID_REJECTED: u16 = 0x1D03;
pub const CP_AVAILABLE: u16 = 0x4300;
pub const CP_START: u16 = 0x4301;
pub const WIRELESS_UPDATE: u16 = 0x4E0D;
pub const TRANSPORT_ID: u16 = 0x4E0E;
pub const REQ_WIFI: u16 = 0x5702;
pub const WIFI_CONFIG: u16 = 0x5703;

const SENT: &[u16] = &[CP_START, WIFI_CONFIG];
const RECEIVED: &[u16] = &[CP_AVAILABLE, WIRELESS_UPDATE, TRANSPORT_ID, REQ_WIFI];
const WPA2_PERSONAL: u8 = 2;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Ap {
    pub ssid: String,
    pub psk: String,
    pub channel: u8,
    pub ips: Vec<String>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AirPlayInfo {
    pub port: u32,
    pub device_id: String,
    pub public_key: String,
    pub source_version: String,
    /// The CarPlay hook's number for the session its `start` made ours (`ok GEN`); None from an older hook.
    pub gen: Option<u64>,
}

fn ids(v: &[u16]) -> Vec<u8> {
    v.iter().flat_map(|x| x.to_be_bytes()).collect()
}

/// IdentificationInformation, omitting any top-level parameter the phone rejected. `cluster` adds route
/// guidance and now playing (cluster.rs): their messages to parameters 6 and 7, and parameter 30 last.
pub fn identification(name: &str, bt_mac: [u8; 6], exclude: &[u16], cluster: Features) -> Vec<u8> {
    let mut sent = SENT.to_vec();
    sent.extend(cluster.sent());
    let mut received = RECEIVED.to_vec();
    received.extend(cluster.received());
    let mut out = Tlv::new();
    let mut add = |pid: u16, f: &dyn Fn(&mut Tlv)| {
        if !exclude.contains(&pid) {
            f(&mut out);
        }
    };
    add(0, &|t| t.str(0, name));
    add(1, &|t| t.str(1, "RCD330-WCP"));
    add(2, &|t| t.str(2, "rcd330-wireless-carplay"));
    add(3, &|t| t.str(3, "0001"));
    add(4, &|t| t.str(4, "0.1.0"));
    add(5, &|t| t.str(5, "1.0"));
    add(6, &|t| t.bytes(6, &ids(&sent)));
    add(7, &|t| t.bytes(7, &ids(&received)));
    add(8, &|t| t.u8v(8, 0)); // Bluetooth link: this accessory provides no power to the phone
    add(9, &|t| t.u16v(9, 0));
    add(12, &|t| t.str(12, "en"));
    add(13, &|t| t.str(13, "en"));
    add(17, &|t| {
        let mut g = Tlv::new();
        g.u16v(0, 1);
        g.str(1, "IAP2-Bluetooth");
        g.none(2);
        g.bytes(3, &bt_mac);
        t.bytes(17, &g.0);
    });
    add(20, &|t| {
        let mut g = Tlv::new();
        g.u16v(0, 2);
        g.str(1, name);
        g.u8v(2, 0);
        g.str(6, name);
        t.bytes(20, &g.0);
    });
    add(24, &|t| {
        let mut g = Tlv::new();
        g.u16v(0, 2);
        g.str(1, "IAP2-Wireless");
        g.none(2);
        g.none(4);
        t.bytes(24, &g.0);
    });
    if cluster.nav {
        add(cluster::RG_COMPONENT_PARAM, &|t| t.bytes(cluster::RG_COMPONENT_PARAM, &cluster::rg_component()));
    }
    out.0
}

/// AccessoryWiFiConfigurationInformation (0x5703).
pub fn wifi_config(ap: &Ap) -> Vec<u8> {
    let mut t = Tlv::new();
    t.str(1, &ap.ssid);
    t.str(2, &ap.psk);
    t.u8v(3, WPA2_PERSONAL);
    t.u8v(4, ap.channel);
    t.0
}

/// CarPlayStartSession (0x4301) with the wireless attributes group.
pub fn start_session(ap: &Ap, info: &AirPlayInfo) -> Vec<u8> {
    let mut w = Tlv::new();
    w.str(0, &ap.ssid);
    w.str(1, &ap.psk);
    w.u8v(2, ap.channel);
    for ip in &ap.ips {
        w.str(3, ip);
    }
    w.u8v(4, WPA2_PERSONAL);
    let mut t = Tlv::new();
    t.bytes(1, &w.0);
    t.u32v(2, info.port);
    t.str(3, &info.device_id);
    t.str(4, &info.public_key);
    t.str(5, &info.source_version);
    t.0
}

/// First value of a top-level TLV parameter. Malformed lengths end the walk.
pub fn find_param(mut b: &[u8], pid: u16) -> Option<&[u8]> {
    while b.len() >= 4 {
        let len = u16::from_be_bytes([b[0], b[1]]) as usize;
        let id = u16::from_be_bytes([b[2], b[3]]);
        if len < 4 || len > b.len() {
            return None;
        }
        if id == pid {
            return Some(&b[4..len]);
        }
        b = &b[len..];
    }
    None
}

/// A body's top-level parameters for the log: a short value (a flag or a state, 2 bytes at most) in hex, a longer
/// one by its length only. The phone's identifiers (its Bluetooth address and USB serial, strings in 0x4300 and
/// 0x4E0E) never reach the log, nor the card's copy of it.
pub fn param_summary(mut b: &[u8]) -> String {
    let mut out = Vec::new();
    while b.len() >= 4 {
        let len = u16::from_be_bytes([b[0], b[1]]) as usize;
        let id = u16::from_be_bytes([b[2], b[3]]);
        if len < 4 || len > b.len() {
            break;
        }
        let v = &b[4..len];
        out.push(if v.len() <= 2 { format!("{id}={}", crate::control::hex(v)) } else { format!("{id}=({} bytes)", v.len()) });
        b = &b[len..];
    }
    if !b.is_empty() {
        out.push(format!("({} bytes not parsed)", b.len()));
    }
    if out.is_empty() { "none".into() } else { out.join(" ") }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn param_summary_keeps_flags_and_leaves_identifiers_out() {
        // 0x4E0E: the Bluetooth address and the USB transport id, as strings
        let mut b = vec![0, 21, 0, 0];
        b.extend_from_slice(b"AA:BB:CC:DD:EE:FF");
        b.extend_from_slice(&[0, 9, 0, 1]);
        b.extend_from_slice(b"usb-1");
        let s = param_summary(&b);
        assert_eq!(s, "0=(17 bytes) 1=(5 bytes)");
        assert!(!s.contains("AA") && !s.contains("41413a"));
        // flags and states as they are
        assert_eq!(param_summary(&[0x00, 0x05, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x02]), "0=01 2=");
        assert_eq!(param_summary(&[]), "none");
        assert_eq!(param_summary(&[0x00, 0x05, 0x00, 0x00, 0x01, 0x00, 0x40, 0x00, 0x01]), "0=01 (4 bytes not parsed)");
    }

    fn ap() -> Ap {
        Ap { ssid: "S".into(), psk: "password".into(), channel: 36, ips: vec!["192.168.43.1".into()] }
    }

    #[test]
    fn identification_declares_every_wireless_message() {
        let b = identification("Car", [1, 2, 3, 4, 5, 6], &[], Features::NONE);
        assert_eq!(find_param(&b, 6).unwrap(), &[0x43, 0x01, 0x57, 0x03]);
        assert_eq!(find_param(&b, 7).unwrap(), &[0x43, 0x00, 0x4E, 0x0D, 0x4E, 0x0E, 0x57, 0x02]);
        let bt = find_param(&b, 17).unwrap();
        assert_eq!(find_param(bt, 3).unwrap(), &[1, 2, 3, 4, 5, 6]);
        assert!(find_param(&b, 24).is_some());
    }

    #[test]
    fn route_guidance_and_now_playing_are_added_after_the_own_messages() {
        let plain = identification("Car", [1, 2, 3, 4, 5, 6], &[], Features::NONE);
        assert!(find_param(&plain, 30).is_none());
        let b = identification("Car", [1, 2, 3, 4, 5, 6], &[], Features { nav: true, np: true });
        assert_eq!(find_param(&b, 6).unwrap(), &[0x43, 0x01, 0x57, 0x03, 0x52, 0x00, 0x52, 0x03, 0x50, 0x00, 0x50, 0x02]);
        assert_eq!(
            find_param(&b, 7).unwrap(),
            &[0x43, 0x00, 0x4E, 0x0D, 0x4E, 0x0E, 0x57, 0x02, 0x52, 0x01, 0x52, 0x02, 0x52, 0x04, 0x50, 0x01]
        );
        assert_eq!(find_param(&b, 30).unwrap(), cluster::rg_component().as_slice());
        // everything else as before, parameter 30 last
        let tail = cluster::rg_component().len() + 4;
        assert_eq!(&b[b.len() - tail..b.len() - tail + 4], &[(tail >> 8) as u8, tail as u8, 0, 30]);
        assert_eq!(find_param(&b, 24), find_param(&plain, 24));
        let nav = identification("Car", [0; 6], &[], Features { nav: true, np: false });
        assert_eq!(find_param(&nav, 7).unwrap().len(), 14);
        assert!(find_param(&nav, 30).is_some());
    }

    #[test]
    fn rejected_parameters_are_removed() {
        let b = identification("Car", [0; 6], &[20], Features::NONE);
        assert!(find_param(&b, 20).is_none());
        assert!(find_param(&b, 24).is_some());
    }

    #[test]
    fn wifi_config_layout() {
        let b = wifi_config(&ap());
        assert_eq!(find_param(&b, 1).unwrap(), b"S\0");
        assert_eq!(find_param(&b, 2).unwrap(), b"password\0");
        assert_eq!(find_param(&b, 3).unwrap(), &[2]);
        assert_eq!(find_param(&b, 4).unwrap(), &[36]);
    }

    #[test]
    fn start_session_layout() {
        let i = AirPlayInfo { port: 7000, device_id: "AA".into(), public_key: "PK".into(), source_version: "280.33.11".into(), gen: None };
        let b = start_session(&ap(), &i);
        let w = find_param(&b, 1).unwrap();
        assert_eq!(find_param(w, 3).unwrap(), b"192.168.43.1\0");
        assert_eq!(find_param(&b, 2).unwrap(), &7000u32.to_be_bytes());
        assert_eq!(find_param(&b, 4).unwrap(), b"PK\0");
    }
}
