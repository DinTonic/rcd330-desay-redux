// SPDX-License-Identifier: GPL-3.0-or-later
//
// Bluetooth music's track, for the cluster's audio display (kombi.rs). btservice holds what the phone
// sends over AVRCP and announces each change on its event publisher; the track itself is a call:
//   SVP_BtListener::OnMusicID3Changed()        method 57, no arguments (idl/bt.rs)
//   SVP_BtService::GetID3Info(SVPBtMediaInfo&) method 152 (0x98, the method id 0317 libbt.so's
//                                              RcfClient<SVP_BtService>::GetID3Info @0x11e3f0 hands
//                                              RCF), returning void with the struct as an out parameter
// SVPBtMediaInfo as SF serializes it (SF::Serializer<SVPBtType::SVPBtMediaInfo>::serializeContents
// @0xd411c): an unsigned int, then six std::strings. The mediaplayer's SVPBtMusicMainDlg::UpdateID3Info
// (@0x7fa6c) prints the 4th, 5th and 6th fields (struct offsets 0x0c, 0x10, 0x14) as info.strTitle,
// info.strArtist and info.strAlbum, and puts them on its three text lines. The other strings are not
// used here.
//
// The track is asked for at start, after each change event (ID3, track, the player, the music link
// connecting or going) and every 10 s until btservice answers, once someone wants it (on_track).
// The same subscription keeps the calls' combined status (OnCallStatusChanged, one int: 0 none), for
// the cluster's display, which the Bluetooth app has during a call (kombi.rs).

use std::io;
use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use rcf_lite::client::args;
use rcf_lite::{Client, Reader, Sf, Subscription, Writer};

use crate::config::{errstr, tcp_reachable, Config};
use crate::idl::bt;
use crate::kombi::Media;
use crate::{logi, logv, logw};

pub const GET_ID3_INFO: i32 = 152;
const RETRY: Duration = Duration::from_secs(10);

/// SVPBtType::SVPBtMediaInfo.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct MediaInfo {
    pub n: u32,
    pub s1: String,
    pub s2: String,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub s6: String,
}

impl Sf for MediaInfo {
    fn put(&self, w: &mut Writer) {
        w.begin();
        self.n.put(w);
        for s in [&self.s1, &self.s2, &self.title, &self.artist, &self.album, &self.s6] {
            s.put(w);
        }
        w.end();
    }
    fn get(r: &mut Reader) -> io::Result<Self> {
        r.begin()?;
        let m = MediaInfo {
            n: r.get()?,
            s1: r.get()?,
            s2: r.get()?,
            title: r.get()?,
            artist: r.get()?,
            album: r.get()?,
            s6: r.get()?,
        };
        r.end()?;
        Ok(m)
    }
}

impl MediaInfo {
    pub fn media(&self) -> Media {
        Media { title: self.title.trim().to_string(), artist: self.artist.trim().to_string(), album: self.album.trim().to_string(), app: String::new() }
    }
}

/// The events after which the track is asked for again.
fn wants_track(fn_id: i32) -> bool {
    matches!(
        fn_id,
        bt::BT_LISTENER_ON_MUSIC_ID3_CHANGED
            | bt::BT_LISTENER_ON_MUSIC_PLAY_TRACK_CHANGED
            | bt::BT_LISTENER_ON_MUSIC_CHANGED
            | bt::BT_LISTENER_ON_MUSIC_PLAYER_CHANGED
            | bt::BT_LISTENER_ON_CONNECT_STATUS_CHANGED
            | bt::BT_LISTENER_ON_DISCONNECT_STATUS_CHANGED
    )
}

pub type TrackSink = Box<dyn Fn(Option<Media>) + Send + Sync>;

struct State {
    dirty: bool,
    stop: bool,
}

pub struct BtMusic {
    cfg: Arc<Config>,
    sink: Mutex<Option<TrackSink>>,
    calls: Mutex<(i32, Option<Instant>)>, // OnCallStatusChanged, and when it last changed
    state: Mutex<State>,
    cv: Condvar,
    worker: Mutex<Option<JoinHandle<()>>>,
}

pub fn get_id3(c: &mut Client) -> io::Result<MediaInfo> {
    let body = c.call(GET_ID3_INFO, &args(|a| {
        a.put(&MediaInfo::default());
    }))?;
    Reader::new(&body).get()
}

impl BtMusic {
    /// None without btservice (WCP_BT_PORT 0) or its publisher.
    pub fn start(cfg: Arc<Config>) -> Option<Arc<Self>> {
        if cfg.bt_port <= 0 || cfg.bt_listen_port <= 0 {
            return None;
        }
        let me = Arc::new(BtMusic {
            cfg,
            sink: Mutex::new(None),
            calls: Mutex::new((0, None)),
            state: Mutex::new(State { dirty: true, stop: false }),
            cv: Condvar::new(),
            worker: Mutex::new(None),
        });
        let w = me.clone();
        *me.worker.lock().unwrap() = Some(std::thread::spawn(move || w.run()));
        Some(me)
    }

    pub fn stop(&self) {
        self.state.lock().unwrap().stop = true;
        self.cv.notify_all();
        if let Some(t) = self.worker.lock().unwrap().take() {
            let _ = t.join();
        }
    }

    /// From now on the track goes to `sink` (None while no music link or no track).
    pub fn on_track(&self, sink: TrackSink) {
        *self.sink.lock().unwrap() = Some(sink);
        self.changed();
    }

    /// The calls' combined status (0: none, also while not subscribed) and when it last changed.
    pub fn call_state(&self) -> (i32, Option<Instant>) {
        *self.calls.lock().unwrap()
    }

    fn on_call_status(&self, st: i32) {
        let mut c = self.calls.lock().unwrap();
        if c.0 != st {
            logi!("btmusic: call status {} -> {}", c.0, st);
            *c = (st, Some(Instant::now()));
        }
    }

    fn changed(&self) {
        self.state.lock().unwrap().dirty = true;
        self.cv.notify_all();
    }

    fn run(self: Arc<Self>) {
        let mut sub: Option<Subscription> = None;
        let mut sub_tried: Option<Instant> = None;
        let mut client: Option<Client> = None;
        let mut failing = false;
        let mut last: Option<Media> = None;
        loop {
            // the subscription: kept up, tried every RETRY
            if !sub.as_ref().is_some_and(|s| s.is_connected()) && sub_tried.map_or(true, |t| t.elapsed() >= RETRY) {
                sub_tried = Some(Instant::now());
                if let Some(s) = sub.take() {
                    s.close();
                }
                let (host, port) = (self.cfg.bt_host.as_str(), self.cfg.bt_listen_port as u16);
                if tcp_reachable(host, port as i32, 1000) {
                    let me = Arc::downgrade(&self);
                    match Subscription::create(
                        (host, port),
                        bt::BT_LISTENER,
                        rcf_lite::client::DEFAULT_CONNECT_TIMEOUT,
                        rcf_lite::client::DEFAULT_CALL_TIMEOUT,
                        move |fn_id, a| {
                            let Some(m) = me.upgrade() else { return };
                            if fn_id == bt::BT_LISTENER_ON_CALL_STATUS_CHANGED {
                                if let Ok(st) = Reader::new(a).get::<i32>() {
                                    m.on_call_status(st);
                                }
                            } else if wants_track(fn_id) {
                                m.changed();
                            }
                        },
                    ) {
                        Ok(s) => {
                            logi!("btmusic: subscribed to btservice's events (music track, calls)");
                            sub = Some(s);
                            self.changed();
                        }
                        Err(e) => logv!("btmusic: subscription failed: {}", errstr(&e)),
                    }
                }
            }
            let dirty = {
                let mut st = self.state.lock().unwrap();
                if !st.dirty && !st.stop {
                    st = self.cv.wait_timeout(st, RETRY).unwrap().0;
                }
                if st.stop {
                    break;
                }
                std::mem::take(&mut st.dirty)
            };
            if !dirty || self.sink.lock().unwrap().is_none() {
                continue;
            }
            let c = client.get_or_insert_with(|| {
                let mut c = Client::new(&self.cfg.bt_host, self.cfg.bt_port as u16, bt::BT_SERVICE);
                c.set_connect_timeout(Duration::from_millis(2000));
                c.set_call_timeout(Duration::from_millis(3000));
                c
            });
            match get_id3(c) {
                Ok(info) => {
                    if failing {
                        logi!("btmusic: btservice answers GetID3Info again");
                    }
                    failing = false;
                    let m = info.media();
                    if last.as_ref() != Some(&m) {
                        logi!("btmusic: \"{}\" / \"{}\" / \"{}\"", m.artist, m.title, m.album);
                        if let Some(f) = self.sink.lock().unwrap().as_ref() {
                            f(Some(m.clone()));
                        }
                        last = Some(m);
                    }
                }
                Err(e) => {
                    if !failing {
                        logw!("btmusic: GetID3Info failed: {}; asking again every {} s", errstr(&e), RETRY.as_secs());
                    }
                    failing = true;
                    client = None;
                    self.state.lock().unwrap().dirty = true; // after the wait
                    let st = self.state.lock().unwrap();
                    let _ = self.cv.wait_timeout(st, RETRY);
                }
            }
        }
        if let Some(s) = sub.take() {
            s.close();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn media_info_is_an_unsigned_and_six_strings() {
        let m = MediaInfo { n: 3, s1: "a".into(), s2: String::new(), title: "Get Lucky".into(), artist: "Daft Punk".into(), album: "RAM".into(), s6: "x".into() };
        let mut w = Writer::new();
        m.put(&mut w);
        let b = w.into_bytes();
        // a node around the fields: Begin, then u32 3 as data, then the strings
        assert_eq!(&b[..2], &[0, 0]);
        assert_eq!(&b[2..10], &[0, 0, 1, 4, 3, 0, 0, 0]);
        assert_eq!(*b.last().unwrap(), 2);
        let back: MediaInfo = Reader::new(&b).get().unwrap();
        assert_eq!(back, m);
        assert_eq!(back.media(), Media { title: "Get Lucky".into(), artist: "Daft Punk".into(), album: "RAM".into(), app: String::new() });
    }

    #[test]
    fn asks_again_on_music_and_link_events_only() {
        assert!(wants_track(bt::BT_LISTENER_ON_MUSIC_ID3_CHANGED));
        assert!(wants_track(bt::BT_LISTENER_ON_CONNECT_STATUS_CHANGED));
        assert!(!wants_track(bt::BT_LISTENER_ON_CALL_STATUS_CHANGED));
    }
}
