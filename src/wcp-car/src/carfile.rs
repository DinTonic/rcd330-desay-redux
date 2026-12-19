// SPDX-License-Identifier: GPL-3.0-or-later
//
// The car's data for whoever wants it on the radio: the latest line of each kind the bridge decodes
// (carframes.rs), one per line, the file replaced whole on every change (tmp + rename), and removed
// when wcp-car starts so nothing stale is read:
//   fuel <percent> <range km> <low 0|1>
//   odometer <km> [<trip km>]
//   temp <outside C>
//   rpm <rpm>
// Default /tmp/run/wcp/car (WCP_CAR_FILE; empty: none).

use std::collections::BTreeMap;
use std::sync::Mutex;

use crate::config::{dir_name, mkdirs, replace_file};
use crate::logw;

pub const PATH: &str = "/tmp/run/wcp/car";

pub struct CarFile {
    path: String,
    lines: Mutex<(BTreeMap<String, String>, bool)>, // by kind; whether a write failed (logged once)
}

/// The kind of a line: its first word.
fn kind(line: &str) -> &str {
    line.split_whitespace().next().unwrap_or("")
}

impl CarFile {
    pub fn new(path: &str) -> CarFile {
        if !path.is_empty() {
            let _ = std::fs::remove_file(path);
            let _ = mkdirs(&dir_name(path), 0o755);
        }
        CarFile { path: path.to_string(), lines: Mutex::new((BTreeMap::new(), false)) }
    }

    /// One line from the bridge; true when it was taken.
    pub fn line(&self, line: &str) -> bool {
        if self.path.is_empty() {
            return true;
        }
        let k = kind(line);
        if k.is_empty() {
            return true;
        }
        let mut g = self.lines.lock().unwrap();
        if g.0.get(k).map(String::as_str) == Some(line) {
            return true;
        }
        g.0.insert(k.to_string(), line.to_string());
        let text: String = g.0.values().map(|l| format!("{l}\n")).collect();
        let err = replace_file(&self.path, &text);
        if !err.is_empty() && !g.1 {
            logw!("car: {}: {}", self.path, err);
        }
        g.1 = !err.is_empty();
        true
    }

    /// The file as it is now (tests).
    #[cfg(test)]
    pub fn text(&self) -> String {
        std::fs::read_to_string(&self.path).unwrap_or_default()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keeps_the_latest_line_of_each_kind() {
        let d = std::env::temp_dir().join(format!("wcp-car-file-{}", std::process::id()));
        let p = d.join("car");
        let f = CarFile::new(p.to_str().unwrap());
        assert!(f.line("fuel 54 412 0"));
        assert!(f.line("temp 7.5"));
        assert!(f.line("fuel 53 405 0"));
        assert_eq!(f.text(), "fuel 53 405 0\ntemp 7.5\n");
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn an_empty_path_writes_nothing() {
        let f = CarFile::new("");
        assert!(f.line("rpm 800"));
    }
}
