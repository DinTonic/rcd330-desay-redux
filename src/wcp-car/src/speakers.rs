// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which main source has the car's speakers, at any time (not only during an Android Auto session,
// when audio.rs subscribes): for the cluster's FM texts (kombi.rs), which show only while the
// tuner plays. From sourcemgr's status topic (SVP_SourceListener::pubSourceStatus on 30206): a main
// source's SS_ACTIVED takes the speakers, its SS_DEACTIVED gives them up; SS_INBACKGROUND (a call
// or a prompt over it) keeps them. At start the unit's own record, GetLastBGSource (30205), stands
// in until the first status. Source IDs: svp/etc/source.conf (1 the tuner).

use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use rcf_lite::{Client, Reader, Subscription};

use crate::config::{errstr, tcp_reachable};
use crate::fold::Tally;
use crate::idl::{self, source};
use crate::{log, logi, logv, logw};

/// Who gets the speakers: dozens of times a drive, between Android Auto's media and nothing at
/// each pause (fold.rs). The first time each source has them is logged, the rest summed up.
static HOLDERS: Tally = Tally::new("speakers");

pub const TUNER: i32 = 1;
const SS_DEACTIVED: i32 = 5;
const UNKNOWN: i32 = -1;

/// The holder after `source` published `status`.
pub fn next_holder(holder: i32, source: i32, status: i32) -> i32 {
    let main = crate::config::is_main_source(source) || source == idl::SID_CARLIFE_MEDIA;
    match status {
        idl::SS_ACTIVED if main => source,
        SS_DEACTIVED if holder == source => 0,
        _ => holder,
    }
}

pub struct Speakers {
    holder: Arc<AtomicI32>,
    stop: Arc<AtomicBool>,
    worker: Mutex<Option<JoinHandle<()>>>,
}

impl Speakers {
    /// `listen_port` 0: never known (holder() stays -1).
    pub fn new(host: String, listen_port: i32, service_port: i32) -> Arc<Self> {
        let holder = Arc::new(AtomicI32::new(UNKNOWN));
        let stop = Arc::new(AtomicBool::new(false));
        let me = Arc::new(Speakers { holder: holder.clone(), stop: stop.clone(), worker: Mutex::new(None) });
        if listen_port > 0 {
            let t = std::thread::spawn(move || run(host, listen_port, service_port, holder, stop));
            *me.worker.lock().unwrap() = Some(t);
        }
        me
    }

    /// The source with the speakers: 0 none, -1 not known yet.
    pub fn holder(&self) -> i32 {
        self.holder.load(Ordering::SeqCst)
    }

    pub fn stop(&self) {
        self.stop.store(true, Ordering::SeqCst);
        if let Some(t) = self.worker.lock().unwrap().take() {
            let _ = t.join();
        }
    }
}

/// Main sources (svp/etc/source.conf, FG 0) and Android Auto's media: who may hold the speakers.
const MAIN: [i32; 18] = [1, 2, 3, 4, 8, 9, 10, 11, 14, 15, 16, 17, 22, 24, 25, 30, 34, 39];

/// Who holds the speakers now, for a start after the last status went by (a restarted wcp-car): the main
/// source sourcemgr has ACTIVED (GetSourceStatus), else one IN BACKGROUND (under a call or a prompt),
/// else the unit's record (GetLastBGSource), else none.
fn seed(host: &str, port: i32) -> Option<(i32, &'static str)> {
    let mut c = Client::new(host, port as u16, source::SOURCE_SERVICE);
    c.set_connect_timeout(Duration::from_millis(1000));
    c.set_call_timeout(Duration::from_millis(1000));
    let mut background = None;
    for src in MAIN {
        let st = c
            .call(source::SOURCE_SERVICE_GET_SOURCE_STATUS, &rcf_lite::client::args(|a| {
                a.put(&src);
            }))
            .and_then(|b| Reader::new(&b).get::<i32>());
        match st {
            Ok(idl::SS_ACTIVED) => return Some((src, "GetSourceStatus: active")),
            Ok(idl::SS_INBACKGROUND) if background.is_none() => background = Some(src),
            Ok(_) => {}
            Err(e) => {
                logv!("speakers: GetSourceStatus({}) failed: {}", src, errstr(&e));
                break;
            }
        }
    }
    if let Some(b) = background {
        return Some((b, "GetSourceStatus: in the background"));
    }
    match c.call(source::SOURCE_SERVICE_GET_LAST_BG_SOURCE, &[]).and_then(|b| Reader::new(&b).get::<i32>()) {
        Ok(v) if MAIN.contains(&v) => Some((v, "GetLastBGSource")),
        Ok(v) => {
            logv!("speakers: GetLastBGSource() -> {}: none", v);
            Some((0, "nothing active"))
        }
        Err(e) => {
            logv!("speakers: GetLastBGSource failed: {}", errstr(&e));
            None
        }
    }
}

fn run(host: String, listen_port: i32, service_port: i32, holder: Arc<AtomicI32>, stop: Arc<AtomicBool>) {
    let mut sub: Option<Subscription> = None;
    let mut tried: Option<Instant> = None;
    let mut failing = false;
    let mut seeded = false;
    while !stop.load(Ordering::SeqCst) {
        let lost = sub.as_ref().map_or(true, |s| !s.is_connected());
        if lost && tried.map_or(true, |t| t.elapsed() >= Duration::from_secs(10)) {
            tried = Some(Instant::now());
            if let Some(s) = sub.take() {
                s.close();
            }
            if tcp_reachable(&host, listen_port, 1000) {
                let h = holder.clone();
                match Subscription::create(
                    (host.as_str(), listen_port as u16),
                    source::SOURCE_LISTENER,
                    rcf_lite::client::DEFAULT_CONNECT_TIMEOUT,
                    rcf_lite::client::DEFAULT_CALL_TIMEOUT,
                    move |fn_id, a| {
                        if fn_id != source::SOURCE_LISTENER_PUB_SOURCE_STATUS {
                            return;
                        }
                        let mut r = Reader::new(a);
                        if let (Ok(src), Ok(status)) = (r.get::<i32>(), r.get::<i32>()) {
                            let old = h.load(Ordering::SeqCst);
                            let new = next_holder(old, src, status);
                            if new != old {
                                h.store(new, Ordering::SeqCst);
                                HOLDERS.note(
                                    &format!("source {new}"),
                                    log::INFO,
                                    format!("speakers: source {} has them (status {} from {})", new, status, src),
                                );
                            }
                        }
                    },
                ) {
                    Ok(s) => {
                        sub = Some(s);
                        failing = false;
                        logv!("speakers: subscribed to the source status topic ({}:{})", host, listen_port);
                    }
                    Err(e) => {
                        if !failing {
                            logw!("speakers: source status subscription failed: {}", errstr(&e));
                        }
                        failing = true;
                    }
                }
            } else if !failing {
                logw!("speakers: no source status publisher on {}:{} yet", host, listen_port);
                failing = true;
            }
            if !seeded && service_port > 0 && sub.is_some() {
                seeded = true;
                if let Some((v, how)) = seed(&host, service_port) {
                    if holder.compare_exchange(UNKNOWN, v, Ordering::SeqCst, Ordering::SeqCst).is_ok() {
                        logi!("speakers: source {} has them ({})", v, how);
                    }
                }
            }
        }
        std::thread::sleep(Duration::from_millis(250));
    }
    if let Some(s) = sub.take() {
        s.close();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_tuner_holds_the_speakers_until_another_main_source_or_its_own_deactivation() {
        let mut h = UNKNOWN;
        h = next_holder(h, TUNER, idl::SS_ACTIVED);
        assert_eq!(h, TUNER);
        h = next_holder(h, 7, idl::SS_ACTIVED); // a phone call (TEL, foreground): not a main source
        assert_eq!(h, TUNER);
        h = next_holder(h, TUNER, idl::SS_INBACKGROUND);
        assert_eq!(h, TUNER);
        h = next_holder(h, 16, idl::SS_ACTIVED); // USB
        assert_eq!(h, 16);
        h = next_holder(h, TUNER, SS_DEACTIVED); // not the holder: no change
        assert_eq!(h, 16);
        h = next_holder(h, 16, SS_DEACTIVED);
        assert_eq!(h, 0);
        h = next_holder(h, idl::SID_CARLIFE_MEDIA, idl::SS_ACTIVED); // Android Auto's media
        assert_eq!(h, idl::SID_CARLIFE_MEDIA);
    }
}
