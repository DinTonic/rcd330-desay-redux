// SPDX-License-Identifier: GPL-3.0-or-later
//
// wcp-car's settings (environment, from wcp.conf as wcp-init reads it), and the small helpers every
// part uses: files replaced whole, directories made, whether a TCP port answers, errno texts.

use std::ffi::CStr;
use std::fs::{self, DirBuilder, OpenOptions};
use std::io::{self, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpStream};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::time::Duration;

use crate::logw;

pub const MAX_PORT: i32 = 65535;

pub struct Config {
    pub can_host: String,
    pub can_port: i32,        // svp.svc.can: SendCanServiceMessage for the bridge; 0 disables the bridge
    pub can_listen_port: i32, // its publisher: the MCU messages canservice passes through; 0 disables
    pub can_send_fn: i32,     // SendCanServiceMessage's RCF method number (31 on SW0317)
    pub mcu_bridge: bool,     // the radio MCU's CAN bridge (mcubridge.rs): needs the patched radio.bin
    pub mcu_probe: bool,      // --mcu-probe: lines that would go to the car-data file are logged instead
    pub car_data: bool,       // with the bridge: fuel, rpm, range, trip, outside temperature (car_file)
    pub car_file: String,     // where the car's data goes; empty: nowhere
    pub rds: bool,            // with the bridge: the raw RDS bitstream, decoded here (rds.rs)
    pub rds_file: String,     // the station's RDS for the stock radio app (rdsfile.rs); empty: none
    pub tank_l: i32,          // the fuel tank, litres (not on the bus): for the fuel percentage
    pub cluster_nav: bool,    // with the bridge: route guidance in the cluster (navsd.rs)
    pub nav_units: String,    // car, metric or imperial
    pub nav_feet: bool,       // imperial: feet below 0.1 mi
    pub nav_idle: bool,       // the cluster's navigation page while no route is set
    pub cluster_sock: String, // CarPlay's route guidance and now playing, from wcpd and libwcp-cpnav (cpnav.rs)
    pub bt_host: String,
    pub bt_port: i32,        // btservice: the Bluetooth music's track; 0 disables
    pub bt_listen_port: i32, // its publisher: music changes and calls; 0 disables
}

impl Config {
    pub fn from_env() -> Config {
        Config {
            can_host: env_or("WCP_CAN_HOST", "127.0.0.1"),
            can_port: env_int("WCP_CAN_PORT", crate::idl::CAN_SERVICE_PORT, 0, MAX_PORT),
            can_listen_port: env_int("WCP_CAN_LISTEN_PORT", crate::idl::CAN_LISTENER_PUBLISHER_PORT, 0, MAX_PORT),
            can_send_fn: env_int("WCP_CAN_SEND_FN", crate::mcubridge::SEND_FN_0317, 0, 63),
            mcu_bridge: env_int("WCP_MCU_BRIDGE", 0, 0, 1) != 0,
            mcu_probe: false,
            car_data: env_int("WCP_CAR_DATA", 1, 0, 1) != 0,
            car_file: env_or("WCP_CAR_FILE", crate::carfile::PATH),
            rds: env_int("WCP_RDS", 1, 0, 1) != 0,
            rds_file: env_or("WCP_RDS_FILE", crate::rdsfile::PATH),
            tank_l: env_int("WCP_TANK_LITRES", 55, 10, 150),
            cluster_nav: env_int("WCP_CLUSTER_NAV", 1, 0, 1) != 0,
            nav_units: env_or("WCP_NAV_UNITS", "car"),
            nav_feet: env_int("WCP_NAV_FEET", 1, 0, 1) != 0,
            nav_idle: env_int("WCP_CLUSTER_NAV_IDLE", 0, 0, 1) != 0,
            cluster_sock: env_or("WCP_CLUSTER_SOCK", crate::cpnav::SOCK),
            bt_host: env_or("WCP_BT_HOST", "127.0.0.1"),
            bt_port: env_int("WCP_BT_PORT", crate::idl::BT_SERVICE_PORT, 0, MAX_PORT),
            bt_listen_port: env_int("WCP_BT_LISTEN_PORT", crate::idl::BT_LISTENER_PORT, 0, MAX_PORT),
        }
    }
}

/// The variable, or `dflt` when it is unset or empty.
pub fn env_or(name: &str, dflt: &str) -> String {
    match std::env::var_os(name) {
        Some(v) if !v.is_empty() => v.to_string_lossy().into_owned(),
        _ => dflt.to_string(),
    }
}

/// An integer setting within [lo, hi]; anything else is logged and gives the default.
pub fn env_int(name: &str, dflt: i32, lo: i32, hi: i32) -> i32 {
    let v = match std::env::var_os(name) {
        Some(v) if !v.is_empty() => v.to_string_lossy().into_owned(),
        _ => return dflt,
    };
    match strtol_whole(&v) {
        Some(n) if n >= lo as i64 && n <= hi as i64 => n as i32,
        _ => {
            logw!("{}={} is not a number in {}..{}; using {}", name, v, lo, hi, dflt);
            dflt
        }
    }
}

/// strerror() of an error: the C library's text for an errno, else the error's own.
pub fn errstr(e: &io::Error) -> String {
    match e.raw_os_error() {
        Some(code) => strerror(code),
        None => e.to_string(),
    }
}

pub fn strerror(code: i32) -> String {
    unsafe { CStr::from_ptr(libc::strerror(code)) }.to_string_lossy().into_owned()
}

/// strerror(errno) for the last failed call.
pub fn last_errstr() -> String {
    errstr(&io::Error::last_os_error())
}

/// Creates the directories of `path` that are missing, with `mode`.
pub fn mkdirs(path: &str, mode: u32) -> io::Result<()> {
    let b = path.as_bytes();
    let mut pos = 0usize;
    loop {
        let next = b.iter().skip(pos + 1).position(|&c| c == b'/').map(|i| i + pos + 1);
        let cur = match next {
            Some(p) => &path[..p],
            None => path,
        };
        if !cur.is_empty() {
            if let Err(e) = DirBuilder::new().mode(mode).create(cur) {
                if e.kind() != io::ErrorKind::AlreadyExists {
                    return Err(e);
                }
            }
        }
        match next {
            Some(p) => pos = p,
            None => return Ok(()),
        }
    }
}

/// The directory part of a file path ("" when there is none).
pub fn dir_name(path: &str) -> String {
    match path.rfind('/') {
        None => String::new(),
        Some(0) => "/".to_string(),
        Some(i) => path[..i].to_string(),
    }
}

/// Replaces `path` whole with `text`: a temporary file, fsync, rename, fsync of the directory, so
/// a power cut leaves the old file or the new one. Returns "" or what failed.
pub fn replace_file(path: &str, text: &str) -> String {
    let tmp = format!("{path}.tmp");
    let r = (|| -> Result<(), (&'static str, io::Error)> {
        let mut f = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o600)
            .open(&tmp)
            .map_err(|e| ("open", e))?;
        let n = f.write(text.as_bytes()).map_err(|e| ("write", e))?;
        if n != text.len() {
            return Err(("write", io::Error::last_os_error()));
        }
        f.sync_all().map_err(|e| ("fsync", e))?;
        drop(f);
        fs::rename(&tmp, path).map_err(|e| ("rename", e))
    })();
    if let Err((what, e)) = r {
        return format!("{}: {}", what, errstr(&e));
    }
    // The rename itself is safe only once the directory is on the disk.
    let dir = dir_name(path);
    if let Ok(d) = fs::File::open(if dir.is_empty() { "." } else { dir.as_str() }) {
        let _ = d.sync_all();
    }
    String::new()
}

/// Whether something accepts TCP connections on host:port (within timeout_ms). Checked before
/// subscriptions, as the Android Auto add-on's C++ shim did (RCF 2.1's createSubscription threw from a destructor
/// when no publisher was there, which ended the process); kept so the logs and timing match.
pub fn tcp_reachable(host: &str, port: i32, timeout_ms: u64) -> bool {
    let Ok(ip) = host.parse::<Ipv4Addr>() else { return false };
    if !(0..=MAX_PORT).contains(&port) {
        return false;
    }
    let a = SocketAddr::from((ip, port as u16));
    TcpStream::connect_timeout(&a, Duration::from_millis(timeout_ms.max(1))).is_ok()
}

/// The whole string as a C long (32 bits on the radio), as strtol with nothing left over.
pub fn strtol_whole(v: &str) -> Option<i64> {
    let t = v.trim_start_matches(|c: char| c.is_ascii_whitespace());
    let (neg, digits) = match t.as_bytes().first() {
        Some(b'-') => (true, &t[1..]),
        Some(b'+') => (false, &t[1..]),
        _ => (false, t),
    };
    if digits.is_empty() || !digits.bytes().all(|c| c.is_ascii_digit()) {
        return None;
    }
    let n: i64 = digits.parse().ok()?;
    let n = if neg { -n } else { n };
    if n < i32::MIN as i64 || n > i32::MAX as i64 { None } else { Some(n) }
}

/// sourcemgr's main sources (radio, media, Bluetooth audio, ...): the ones that hold the speakers until
/// another main source takes them; a call or a prompt in between does not count.
pub(crate) fn is_main_source(source: i32) -> bool {
    const MAIN: [i32; 17] = [1, 2, 3, 4, 8, 9, 10, 11, 14, 15, 16, 17, 22, 24, 25, 30, 39];
    MAIN.contains(&source)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn dir_names() {
        assert_eq!(dir_name("/tmp/run/aa/ontop"), "/tmp/run/aa");
        assert_eq!(dir_name("/ontop"), "/");
        assert_eq!(dir_name("ontop"), "");
    }

    #[test]
    fn files_are_replaced_whole() {
        let d = std::env::temp_dir().join(format!("wcp-car-cfg-{}", std::process::id()));
        let p = d.join("a/b/f");
        mkdirs(&dir_name(p.to_str().unwrap()), 0o700).unwrap();
        assert_eq!(replace_file(p.to_str().unwrap(), "speakers aa\n"), "");
        assert_eq!(fs::read_to_string(&p).unwrap(), "speakers aa\n");
        assert!(replace_file(d.join("nope/f").to_str().unwrap(), "x").starts_with("open: "));
        let _ = fs::remove_dir_all(&d);
    }
}
