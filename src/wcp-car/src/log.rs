// SPDX-License-Identifier: GPL-3.0-or-later
//
// Log lines as wcpd writes them: the uptime in seconds, the program, the text, on standard output.
// wcp-init appends it to /storage/data/wcp/car.log. Debug lines (logv!) only with WCP_CAR_VERBOSE=1.

use std::io::Write;
use std::sync::atomic::{AtomicBool, Ordering};

pub const ERR: i32 = 3;
pub const WARNING: i32 = 4;
pub const INFO: i32 = 6;
pub const DEBUG: i32 = 7;

static VERBOSE: AtomicBool = AtomicBool::new(false);

pub fn verbose() -> bool {
    VERBOSE.load(Ordering::Relaxed)
}

pub fn set_verbose(on: bool) {
    VERBOSE.store(on, Ordering::Relaxed);
}

pub fn logf(level: i32, msg: String) {
    let up = std::fs::read_to_string("/proc/uptime").unwrap_or_default();
    let up = up.split_whitespace().next().unwrap_or("?").to_string();
    let tag = match level {
        ERR => "error: ",
        WARNING => "warning: ",
        _ => "",
    };
    let _ = writeln!(std::io::stdout().lock(), "[{up}] [wcp-car] {tag}{msg}");
}

#[macro_export]
macro_rules! logi {
    ($($a:tt)*) => { $crate::log::logf($crate::log::INFO, format!($($a)*)) };
}
#[macro_export]
macro_rules! logw {
    ($($a:tt)*) => { $crate::log::logf($crate::log::WARNING, format!($($a)*)) };
}
#[macro_export]
macro_rules! loge {
    ($($a:tt)*) => { $crate::log::logf($crate::log::ERR, format!($($a)*)) };
}
#[macro_export]
macro_rules! logv {
    ($($a:tt)*) => { if $crate::log::verbose() { $crate::log::logf($crate::log::DEBUG, format!($($a)*)) } };
}

/// A string from another device (a Bluetooth name) for a log line: control characters out.
pub fn printable(s: &[u8]) -> String {
    let b: Vec<u8> = s.iter().take(64).map(|&c| if c < 0x20 || c == 0x7f { b'?' } else { c }).collect();
    String::from_utf8_lossy(&b).into_owned()
}
