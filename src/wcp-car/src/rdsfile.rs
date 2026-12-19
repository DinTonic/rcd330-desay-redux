// SPDX-License-Identifier: GPL-3.0-or-later
//
// The RDS station for the stock radio app: what rds.rs decodes from the radio MCU's raw groups (0x73F4,
// mcubridge.rs), as a small text file our libUIPublic.so reads inside the radio app (i18n/lib/radio.cpp),
// which shows the RadioText under the station name. The stock app gets only the 8-character PS name: the
// stock MCU decodes RadioText but never passes it on.
//
//   AARDS1
//   seq=<n>          one more on every change
//   pi=<4 hex digits>
//   pty=<0..31>
//   ps=<text>        UTF-8 (rds.rs maps the EBU character set); control characters become spaces
//   rt=<text>
//   artist=<text>    RadioText+: the item tagged artist, or empty
//   title=<text>     and title
//
// Written to a temporary name and renamed over the old one, so a reader never sees half of a record. No
// station (RDS quiet for 6 s, or the bridge off): the file is removed.

#[cfg(test)]
use std::path::Path;
use std::path::PathBuf;
use std::sync::atomic::{AtomicU32, Ordering};

use crate::rds::Station;
use crate::{logv, logw};

pub const PATH: &str = "/tmp/run/wcp/rds";

pub struct RdsFile {
    path: PathBuf,
    seq: AtomicU32,
}

/// One line's value: control characters (the RadioText's 0x0D end mark among them) become spaces, and
/// the ends are trimmed.
fn clean(s: Option<&str>) -> String {
    s.unwrap_or("").chars().map(|c| if c.is_control() { ' ' } else { c }).collect::<String>().trim().to_string()
}

/// The record for `st` (module comment).
pub fn render(seq: u32, st: &Station) -> String {
    format!(
        "AARDS1\nseq={}\npi={:04X}\npty={}\nps={}\nrt={}\nartist={}\ntitle={}\n",
        seq,
        st.pi.unwrap_or(0),
        st.pty.unwrap_or(0),
        clean(st.ps.as_deref()),
        clean(st.rt.as_deref()),
        clean(st.rtplus_artist.as_deref()),
        clean(st.rtplus_title.as_deref()),
    )
}

impl RdsFile {
    pub fn new(path: &str) -> Self {
        RdsFile { path: PathBuf::from(path), seq: AtomicU32::new(0) }
    }

    #[cfg(test)]
    pub fn path(&self) -> &Path {
        &self.path
    }

    /// The station now, or None: no station.
    pub fn update(&self, st: Option<&Station>) {
        let Some(st) = st else {
            if std::fs::remove_file(&self.path).is_ok() {
                logv!("rds file: no station; {} removed", self.path.display());
            }
            return;
        };
        let seq = self.seq.fetch_add(1, Ordering::SeqCst) + 1;
        let tmp = self.path.with_extension("tmp");
        let r = std::fs::write(&tmp, render(seq, st)).and_then(|_| std::fs::rename(&tmp, &self.path));
        if let Err(e) = r {
            logw!("rds file: {}: {}", self.path.display(), e);
            let _ = std::fs::remove_file(&tmp);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn station() -> Station {
        Station {
            pi: Some(0xC201),
            pty: Some(10),
            ps: Some("TESTFM  ".into()),
            rt: Some("Now playing: Jungle - The Wave\r".into()),
            rtplus_artist: Some("Jungle".into()),
            rtplus_title: Some("The Wave".into()),
            ..Default::default()
        }
    }

    #[test]
    fn the_record_has_every_field_one_per_line() {
        assert_eq!(
            render(7, &station()),
            "AARDS1\nseq=7\npi=C201\npty=10\nps=TESTFM\nrt=Now playing: Jungle - The Wave\nartist=Jungle\ntitle=The Wave\n"
        );
        let mut st = station();
        st.rt = Some("a\nb\tc".into());
        st.rtplus_artist = None;
        assert!(render(1, &st).contains("\nrt=a b c\nartist=\ntitle=The Wave\n"));
    }

    #[test]
    fn written_whole_and_removed_with_the_station() {
        let dir = std::env::temp_dir().join(format!("rdsfile-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let f = RdsFile::new(dir.join("rds").to_str().unwrap());
        f.update(Some(&station()));
        let a = std::fs::read_to_string(f.path()).unwrap();
        assert!(a.starts_with("AARDS1\nseq=1\n"));
        f.update(Some(&station()));
        assert!(std::fs::read_to_string(f.path()).unwrap().starts_with("AARDS1\nseq=2\n"));
        assert!(!dir.join("rds.tmp").exists());
        f.update(None);
        assert!(!f.path().exists());
        f.update(None); // nothing to remove: no error
        let _ = std::fs::remove_dir_all(&dir);
    }
}
