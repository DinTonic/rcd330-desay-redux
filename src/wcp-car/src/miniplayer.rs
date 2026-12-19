// SPDX-License-Identifier: GPL-3.0-or-later
//
// The media player's track (USB, SD), for the cluster's audio display (kombi.rs). The mediaplayer app reads
// the tags itself and hands each track, and each play-state change, to miniplayerservice
// (SVPMiniplayerClient::UpdateUSBWin); the service republishes every one, unconditionally, on its RCF
// publisher, which the home screen's mini player (carmenu) subscribes to. So do we. SW0317, from static
// analysis:
//   ISVP_MiniplayerService   0.0.0.0:30709 (svp.svc.miniplayer); method 6 OnMiniplayerHandlingForcarmenu
//                            (HOME_COMMAND, std::string, int) is relayed to the mediaplayer: command 8 with
//                            window 1 or 2 makes it publish its current track again (carmenu's
//                            UpdateMiniMediaInfo does this)
//   ISVP_MiniplayerListener  topic on 127.0.0.1:30710; method 0 UpdateUSBWinForcarmenu(USB_WIN)
//                            (SVPMiniplayerService_Server::UpdateUSBWin @0x3ee6c publishes it)
// USB_WIN as SF writes it (libminiplayer SF::Serializer<USB_WIN>::serializeContents @0x36f0c): title, artist,
// two ints, album, the media type (1 SD, 2 USB, 3 iPod, 4 Bluetooth; carmenu's SetCurWinType maps the
// source IDs 14/15, 16/17, 10/11, 9 to them), then BTN_STATUS (a string, the play state 1 playing / 2
// paused, two ints). A play-state change comes with every string empty: the last track is kept.
// Bluetooth goes through btmusic.rs (btservice), which works whichever app is in front; iPod is not used.

use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use rcf_lite::client::args;
use rcf_lite::{sf_struct, Client, Reader, Subscription};

use crate::config::{errstr, tcp_reachable};
use crate::kombi::{Media, Src};
use crate::{logi, logv};

pub const SERVICE: &str = "ISVP_MiniplayerService";
pub const LISTENER: &str = "ISVP_MiniplayerListener";
pub const SERVICE_PORT: u16 = 30709;
pub const LISTENER_PORT: u16 = 30710;
pub const ON_USB_WIN: i32 = 0;
pub const HANDLING_FOR_CARMENU: i32 = 6;
pub const CMD_REFRESH: i32 = 8;
const WIN_SD: i32 = 1;
const WIN_USB: i32 = 2;
const RETRY: Duration = Duration::from_secs(10);

sf_struct!(
    /// SVPMINIPLAYER::BTN_STATUS (@0x37020): the stock producers set only the state.
    BtnStatus { text: String, state: i32, i24: i32, i20: i32 }
);

sf_struct!(
    /// SVPMINIPLAYER::USB_WIN in its serialized order (the album after the two ints).
    UsbWin { title: String, artist: String, i0c: i32, i10: i32, album: String, media_type: i32, btn: BtnStatus }
);

sf_struct!(
    /// SVPMINIPLAYER::HOME_COMMAND: the window (1 SD, 2 USB, 3 iPod, 4 Bluetooth) and the command.
    HomeCommand { win_type: i32, com_type: i32 }
);

/// The source a USB_WIN is about, for the ones taken here.
pub fn src_of(media_type: i32) -> Option<Src> {
    match media_type {
        WIN_SD => Some(Src::Sd),
        WIN_USB => Some(Src::Usb),
        _ => None,
    }
}

/// The track in `w`, or None for a play-state change (every string empty).
pub fn track_of(w: &UsbWin) -> Option<Media> {
    let m = Media { title: w.title.trim().to_string(), artist: w.artist.trim().to_string(), album: w.album.trim().to_string(), app: String::new() };
    (!(m.title.is_empty() && m.artist.is_empty() && m.album.is_empty())).then_some(m)
}

pub type TrackSink = Box<dyn Fn(Src, Media) + Send + Sync>;

pub struct MiniPlayer {
    host: String,
    sink: TrackSink,
    state: Mutex<(bool, bool)>, // (refresh wanted, stop)
    read_one: std::sync::atomic::AtomicBool, // a USB_WIN was read (logged once)
    cv: Condvar,
    worker: Mutex<Option<JoinHandle<()>>>,
}

impl MiniPlayer {
    pub fn start(host: String, sink: TrackSink) -> Arc<Self> {
        let me = Arc::new(MiniPlayer {
            host,
            sink,
            state: Mutex::new((false, false)),
            read_one: std::sync::atomic::AtomicBool::new(false),
            cv: Condvar::new(),
            worker: Mutex::new(None),
        });
        let w = me.clone();
        *me.worker.lock().unwrap() = Some(std::thread::spawn(move || w.run()));
        me
    }

    pub fn stop(&self) {
        self.state.lock().unwrap().1 = true;
        self.cv.notify_all();
        if let Some(t) = self.worker.lock().unwrap().take() {
            let _ = t.join();
        }
    }

    fn on_event(&self, fn_id: i32, a: &[u8]) {
        if fn_id != ON_USB_WIN {
            return;
        }
        let w: UsbWin = match Reader::new(a).get() {
            Ok(w) => w,
            Err(e) => {
                logv!("miniplayer: USB_WIN not read: {}", e);
                return;
            }
        };
        if !self.read_one.swap(true, std::sync::atomic::Ordering::SeqCst) {
            logi!("miniplayer: the media player's USB_WIN reads (media {}, play state {})", w.media_type, w.btn.state);
        }
        let Some(src) = src_of(w.media_type) else {
            logv!("miniplayer: media {} not taken", w.media_type);
            return;
        };
        match track_of(&w) {
            Some(m) => {
                logi!("miniplayer: {} \"{}\" / \"{}\" / \"{}\"", if src == Src::Sd { "SD" } else { "USB" }, m.artist, m.title, m.album);
                (self.sink)(src, m)
            }
            None => logv!("miniplayer: media {} play state {}", w.media_type, w.btn.state),
        }
    }

    /// Asks the media player to publish its current track again (SD and USB windows).
    fn refresh(&self) -> std::io::Result<()> {
        let mut c = Client::new(&self.host, SERVICE_PORT, SERVICE);
        c.set_connect_timeout(Duration::from_millis(2000));
        c.set_call_timeout(Duration::from_millis(3000));
        for win in [WIN_SD, WIN_USB] {
            c.call(HANDLING_FOR_CARMENU, &args(|a| {
                a.put(&HomeCommand { win_type: win, com_type: CMD_REFRESH }).put(&String::new()).put(&-1i32);
            }))?;
        }
        Ok(())
    }

    fn run(self: Arc<Self>) {
        let mut sub: Option<Subscription> = None;
        let mut tried: Option<Instant> = None;
        let mut failing = false;
        loop {
            if !sub.as_ref().is_some_and(|s| s.is_connected()) && tried.map_or(true, |t| t.elapsed() >= RETRY) {
                tried = Some(Instant::now());
                if let Some(s) = sub.take() {
                    s.close();
                }
                if tcp_reachable(&self.host, LISTENER_PORT as i32, 1000) {
                    let me = Arc::downgrade(&self);
                    match Subscription::create(
                        (self.host.as_str(), LISTENER_PORT),
                        LISTENER,
                        rcf_lite::client::DEFAULT_CONNECT_TIMEOUT,
                        rcf_lite::client::DEFAULT_CALL_TIMEOUT,
                        move |fn_id, a| {
                            if let Some(m) = me.upgrade() {
                                m.on_event(fn_id, a);
                            }
                        },
                    ) {
                        Ok(s) => {
                            logi!("miniplayer: subscribed to the media player's tracks (USB, SD) on {}:{}", self.host, LISTENER_PORT);
                            sub = Some(s);
                            failing = false;
                            self.state.lock().unwrap().0 = true;
                        }
                        Err(e) => {
                            if !failing {
                                logv!("miniplayer: subscription failed: {}", errstr(&e));
                            }
                            failing = true;
                        }
                    }
                }
            }
            let refresh = {
                let mut st = self.state.lock().unwrap();
                if !st.0 && !st.1 {
                    st = self.cv.wait_timeout(st, RETRY).unwrap().0;
                }
                if st.1 {
                    break;
                }
                std::mem::take(&mut st.0)
            };
            if refresh {
                match self.refresh() {
                    Ok(()) => logv!("miniplayer: asked for the current track"),
                    Err(e) => logv!("miniplayer: refresh failed: {}", errstr(&e)),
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
    use rcf_lite::{Sf, Writer};

    #[test]
    fn a_track_and_a_play_state_change() {
        let w = UsbWin {
            title: "Get Lucky".into(),
            artist: "Daft Punk".into(),
            album: "RAM".into(),
            media_type: 2,
            btn: BtnStatus { state: 1, i24: 1, i20: 1, ..Default::default() },
            ..Default::default()
        };
        let mut b = Writer::new();
        w.put(&mut b);
        let back: UsbWin = Reader::new(&b.into_bytes()).get().unwrap();
        assert_eq!(back, w);
        assert_eq!(src_of(back.media_type), Some(Src::Usb));
        assert_eq!(track_of(&back), Some(Media { title: "Get Lucky".into(), artist: "Daft Punk".into(), album: "RAM".into(), app: String::new() }));
        let state_only = UsbWin { media_type: 1, btn: BtnStatus { state: 2, ..Default::default() }, ..Default::default() };
        assert_eq!(src_of(state_only.media_type), Some(Src::Sd));
        assert_eq!(track_of(&state_only), None, "a play-state change keeps the last track");
        assert_eq!(src_of(4), None, "Bluetooth: btmusic.rs");
    }
}
