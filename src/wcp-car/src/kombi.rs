// SPDX-License-Identifier: GPL-3.0-or-later
//
// The playing source's track in the instrument cluster: the radio's audio display there (VW BAP
// AudioSD, LSG 0x31, CAN 0x66C).
//
// The radio MCU (PQ SW0317) is AudioSD's server, and takes what it shows from SoC command 0x72DF
// (MCU 0x430a24). Its 99 bytes:
//     [0..48) text 1   [48..96) text 2   [96] length 1   [97] length 2   [98] mode
// The MCU publishes text 1 and 2 as CurrentStationInfo's infotext_1 / infotext_2, and the mode as
// FSG_OperationState and ActiveSource: 0 = no source (OperationState 1; what the stock radio shows
// outside calls), 1 = PHONE_INCOMING_CALL (0x12), 2..5 = PHONE (0x11). Stock, that is the phone's
// display: the cluster heads it PHONE and prints its own "Call" line. MODE_TRACK is 4, which the
// Bluetooth app never sends; the patched radio.bin (docs/radio-mcu.md, the bridge's feature bit 4)
// gives 4 a player source of its own: the cluster's AUDIO page, two lines of about 13 characters. So
// this runs only with the bridge, and shows texts only once the MCU says it has that page.
//
// The frame goes to devicemgr's SVP_RmtService::SendMessage, which writes it to /dev/mcu_spi as it
// is (idl/rmt.rs). Two things the MCU decides when it is sent:
//   * a 0x72DF before the MCU's BAP stack runs (KL15 on and the cluster's first frames) is dropped,
//     and every BAP restart (each ignition on) clears the texts;
//   so while texts are shown they are sent again every WCP_KOMBI_REFRESH_MS. Off goes out once when
//   they go (and once at the start, for a restart while texts were shown).
//
// The stock Bluetooth app writes 0x72DF too (canservice SetBapPhoneDataInfo type 15 = 0x72D0 + 15):
// while a call is up, the caller's name and number (modes 1, 2, 3, 5 by call state); otherwise both
// texts empty, mode 0, which it sends at its start and as calls end. So while btservice reports a
// call (OnCallStatusChanged != 0, btmusic.rs) nothing is sent and the app's caller display stays;
// CALL_SETTLE after the call the track goes out again, after the app's clear. Any other clear of the
// app's is painted over at the next refresh.
//
// Which source plays is sourcemgr's (speakers.rs). Its track:
//   fm       the station's RDS (rds.rs, through the bridge): its name, then "artist - title"
//            (RadioText+) or the radiotext
//   bt       Bluetooth music (btmusic.rs)
//   usb, sd  the media player, through the mini player service (miniplayer.rs)
//   carplay  CarPlay's now playing (cpnav.rs: wcpd for wireless, libwcp-cpnav for wired)
// With no track known nothing but off is sent, and the radio's own display stays.
//
// Settings (wcp.conf):
//   WCP_KOMBI=1                     0: the cluster's audio display is left alone
//   WCP_KOMBI_SOURCES=fm,bt,usb,sd,carplay   the sources whose track is shown
//   WCP_KOMBI_FM=1                  0: as leaving fm out of WCP_KOMBI_SOURCES
//   WCP_KOMBI_LINES=artist,title    the two lines, each one or more of title, artist, album, app
//                                   joined by "+" (shown with " - " between them; empty ones left out)
//   WCP_KOMBI_REFRESH_MS=5000       the resend interval while texts are shown
//   WCP_RMT_HOST=127.0.0.1 WCP_RMT_PORT=30101   devicemgr's remote service; port 0 disables
// One shot, for a test in the car (exits after the call):
//   wcp-car --kombi <mode> [text1 [text2]]

use std::io;
use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use rcf_lite::client::args;
use rcf_lite::{Client, Reader};

use std::sync::atomic::{AtomicBool, Ordering};

use crate::rds;
use crate::speakers::Speakers;
use crate::config::{env_int, env_or, errstr, MAX_PORT};
use crate::fold::Tally;
use crate::idl::rmt;
use crate::{log, logi, logw};

/// The cluster's audio line blanked: between every two texts as the source or the station
/// changes, 22 lines a drive (fold.rs). The first is logged, the rest summed up; texts are
/// logged as they change.
static BLANKS: Tally = Tally::new("kombi");

pub const CMD: u16 = 0x72DF;
pub const TEXT_MAX: usize = 48;
pub const PAYLOAD_LEN: usize = 2 * TEXT_MAX + 3;
pub const MODE_OFF: u8 = 0;
/// The stock MCU: PHONE, as 2, 3 and 5. Free of the Bluetooth app's frames (it sends 0, 1, 2, 3, 5).
pub const MODE_TRACK: u8 = 4;
/// devicemgr's RcfServer (rmt_idl.hpp kRmtServicePort).
pub const RMT_SERVICE_PORT: i32 = 30101;
const TICK: Duration = Duration::from_millis(500);
const RETRY: Duration = Duration::from_secs(2);
const FALLBACK: &str = "Android Auto";
/// Between the fields of one line; ASCII, as the cluster's character set is not known.
pub const SEP: &str = " - ";
pub const DEFAULT_LINES: &str = "artist+title,album";
/// With the MCU's AudioSD patch (the bridge's feature bit 4) mode 4 is a player of its own: the
/// cluster's AUDIO page, two lines of about 13 characters.
pub const AUDIO_PAGE_LINES: &str = "artist,title";
/// After a call ends: the Bluetooth app's clear goes first, then the track again.
pub const CALL_SETTLE: Duration = Duration::from_secs(2);

/// The calls' combined status (0: none) and when it last changed (BtPairing::call_state).
pub type CallState = Box<dyn Fn() -> (i32, Option<Instant>) + Send + Sync>;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Field {
    Title,
    Artist,
    Album,
    App,
}

impl Field {
    fn parse(s: &str) -> Option<Field> {
        match s.trim() {
            "title" => Some(Field::Title),
            "artist" => Some(Field::Artist),
            "album" => Some(Field::Album),
            "app" => Some(Field::App),
            _ => None,
        }
    }
}

/// A source whose track the cluster can show (WCP_KOMBI_SOURCES).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Src {
    Fm,
    Bt,
    Usb,
    Sd,
    CarPlay,
}

impl Src {
    const ALL: [Src; 5] = [Src::Fm, Src::Bt, Src::Usb, Src::Sd, Src::CarPlay];

    fn name(self) -> &'static str {
        match self {
            Src::Fm => "fm",
            Src::Bt => "bt",
            Src::Usb => "usb",
            Src::Sd => "sd",
            Src::CarPlay => "carplay",
        }
    }

    fn index(self) -> usize {
        self as usize
    }

    /// The source holding the speakers (source.conf's SIDs) as one of ours.
    pub fn of_holder(sid: i32) -> Option<Src> {
        match sid {
            crate::speakers::TUNER => Some(Src::Fm),
            9 => Some(Src::Bt),
            14 | 15 => Some(Src::Sd),
            16 | 17 => Some(Src::Usb),
            25 => Some(Src::CarPlay),
            _ => None,
        }
    }
}

/// "fm,bt,usb,sd,carplay" -> which take part (unknown names ignored).
pub fn parse_sources(s: &str) -> [bool; 5] {
    let mut on = [false; 5];
    for w in s.split(',') {
        if let Some(src) = Src::ALL.iter().find(|x| x.name() == w.trim()) {
            on[src.index()] = true;
        }
    }
    on
}

/// What the AUDIO page shows for another source's track: artist, then title; with only one of them,
/// it and the album (or the app); with neither, None (the radio's own display stays).
pub fn track_wanted(m: &Media) -> Option<Shown> {
    let (a, t) = (m.artist.trim(), m.title.trim());
    let second = if m.album.trim().is_empty() { m.app.trim() } else { m.album.trim() };
    let (l1, l2) = match (a.is_empty(), t.is_empty()) {
        (true, true) => return None,
        (false, false) => (a, t),
        (true, false) => (t, second),
        (false, true) => (a, second),
    };
    Some(Shown { mode: MODE_TRACK, text1: fit(l1, TEXT_MAX), text2: fit(l2, TEXT_MAX) })
}

/// One line of the cluster: the fields on it, in order.
pub type Line = Vec<Field>;

/// "artist+title,album" -> the two lines; anything else gives DEFAULT_LINES.
pub fn parse_lines(s: &str) -> [Line; 2] {
    let line = |l: &str| -> Option<Line> { l.split('+').map(Field::parse).collect() };
    let v: Vec<Option<Line>> = s.split(',').map(line).collect();
    match v.as_slice() {
        [Some(a), Some(b)] => [a.clone(), b.clone()],
        _ => [vec![Field::Artist, Field::Title], vec![Field::Album]],
    }
}

/// The phone's track, from the receiver's line `media <title>\t<artist>\t<album>\t<app>`.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Media {
    pub title: String,
    pub artist: String,
    pub album: String,
    pub app: String,
}

impl Media {
    /// What follows "media " on the line; missing fields are empty.
    pub fn parse(rest: &str) -> Media {
        let mut f = rest.split('\t').map(|s| s.trim().to_string());
        Media {
            title: f.next().unwrap_or_default(),
            artist: f.next().unwrap_or_default(),
            album: f.next().unwrap_or_default(),
            app: f.next().unwrap_or_default(),
        }
    }

    fn get(&self, f: Field) -> &str {
        match f {
            Field::Title => &self.title,
            Field::Artist => &self.artist,
            Field::Album => &self.album,
            Field::App => &self.app,
        }
    }

    /// `line`'s fields that are not empty, joined by SEP.
    fn text(&self, line: &[Field]) -> String {
        let parts: Vec<&str> = line.iter().map(|&f| self.get(f).trim()).filter(|t| !t.is_empty()).collect();
        parts.join(SEP)
    }
}

/// What the cluster is to show: one 0x72DF.
#[derive(Clone, Debug, PartialEq)]
pub struct Shown {
    pub mode: u8,
    pub text1: Vec<u8>,
    pub text2: Vec<u8>,
}

impl Shown {
    pub fn off() -> Shown {
        Shown { mode: MODE_OFF, text1: Vec::new(), text2: Vec::new() }
    }
}

/// UTF-8 bytes of `text`, control characters as spaces, trimmed, cut to `limit` bytes on a
/// character boundary (and trimmed again, so a cut leaves no space at the end).
pub fn fit(text: &str, limit: usize) -> Vec<u8> {
    let clean: String = text.chars().map(|c| if c.is_control() { ' ' } else { c }).collect();
    let mut out = Vec::new();
    for c in clean.trim().chars() {
        let mut b = [0u8; 4];
        let s = c.encode_utf8(&mut b).as_bytes();
        if out.len() + s.len() > limit {
            break;
        }
        out.extend_from_slice(s);
    }
    while out.last() == Some(&b' ') {
        out.pop();
    }
    out
}

/// The 0x72DF payload. Texts longer than TEXT_MAX are cut (as the MCU would).
pub fn payload(s: &Shown) -> [u8; PAYLOAD_LEN] {
    let mut p = [0u8; PAYLOAD_LEN];
    let t1 = &s.text1[..s.text1.len().min(TEXT_MAX)];
    let t2 = &s.text2[..s.text2.len().min(TEXT_MAX)];
    p[..t1.len()].copy_from_slice(t1);
    p[TEXT_MAX..TEXT_MAX + t2.len()].copy_from_slice(t2);
    p[2 * TEXT_MAX] = t1.len() as u8;
    p[2 * TEXT_MAX + 1] = t2.len() as u8;
    p[2 * TEXT_MAX + 2] = s.mode;
    p
}

/// The frame SVPRmtAdapter::SendCommand builds: [cmd>>8 & 7, cmd>>8, cmd & 0xff, len+1, 0, data].
pub fn rmt_frame(cmd: u16, data: &[u8]) -> Vec<u8> {
    let mut f = vec![((cmd >> 8) & 7) as u8, (cmd >> 8) as u8, cmd as u8, (data.len() + 1) as u8, 0];
    f.extend_from_slice(data);
    f
}

/// What to show for `m`: off unless AA's media has the speakers (`ours`); an empty line takes
/// the app's name, and with no title and no artist at all the lines are "Android Auto" and the app.
pub fn wanted(m: &Media, ours: bool, lines: &[Line; 2]) -> Shown {
    if !ours {
        return Shown::off();
    }
    if m.title.is_empty() && m.artist.is_empty() {
        return Shown { mode: MODE_TRACK, text1: fit(FALLBACK, TEXT_MAX), text2: fit(&m.app, TEXT_MAX) };
    }
    let mut t = [m.text(&lines[0]), m.text(&lines[1])];
    for i in 0..2 {
        if t[i].is_empty() && t[1 - i] != m.app && !lines[1 - i].contains(&Field::App) {
            t[i] = m.app.clone();
        }
    }
    Shown { mode: MODE_TRACK, text1: fit(&t[0], TEXT_MAX), text2: fit(&t[1], TEXT_MAX) }
}

/// The cluster's FM lines for what the station has said: its name, then "artist - title" from
/// RadioText+ (or the one it has), else the radiotext. None before the name is known.
pub fn fm_texts(st: &rds::Station) -> Option<(String, String)> {
    let name = st.ps.clone().filter(|p| !p.trim().is_empty())?;
    let a = st.rtplus_artist.as_deref().unwrap_or("").trim();
    let t = st.rtplus_title.as_deref().unwrap_or("").trim();
    let second = match (a.is_empty(), t.is_empty()) {
        (false, false) => format!("{a}{SEP}{t}"),
        (true, false) => t.to_string(),
        (false, true) => a.to_string(),
        (true, true) => st.rt.clone().unwrap_or_default(),
    };
    Some((name.trim().to_string(), second.trim().to_string()))
}

/// What to show while the tuner has the speakers (`tuner`), on the AUDIO page (`page`).
pub fn fm_wanted(texts: Option<&(String, String)>, tuner: bool, page: bool) -> Option<Shown> {
    let (name, second) = texts.filter(|_| tuner && page)?;
    Some(Shown { mode: MODE_TRACK, text1: fit(name, TEXT_MAX), text2: fit(second, TEXT_MAX) })
}

/// Whether `want` goes out now: it differs from what the MCU was last given (or that is not
/// known), or texts are shown and the last send is `refresh` old. Off is sent once.
pub fn due(sent: Option<&Shown>, sent_at: Option<Instant>, want: &Shown, now: Instant, refresh: Duration) -> bool {
    match (sent, sent_at) {
        (Some(s), Some(at)) if s == want => want.mode != MODE_OFF && now >= at + refresh,
        _ => true,
    }
}

/// Whether the Bluetooth app has the cluster's audio display: a call is up (`status` != 0), or
/// one ended (`changed_at`) under CALL_SETTLE ago.
pub fn phone_holds(status: i32, changed_at: Option<Instant>, now: Instant) -> bool {
    status != 0 || changed_at.is_some_and(|t| now < t + CALL_SETTLE)
}

/// One SendMessage to devicemgr: true when it reports every byte written.
pub fn send(c: &mut Client, s: &Shown) -> io::Result<bool> {
    let frame = rmt_frame(CMD, &payload(s));
    let body = c.call(rmt::RMT_SERVICE_SEND_MESSAGE, &args(|a| {
        a.put(&frame);
    }))?;
    let r: i32 = Reader::new(&body).get()?;
    Ok(r == 1)
}

fn client(host: &str, port: i32) -> Client {
    let mut c = Client::new(host, port as u16, rmt::RMT_SERVICE);
    c.set_connect_timeout(Duration::from_millis(2000));
    c.set_call_timeout(Duration::from_millis(3000));
    c
}

/// `--kombi <mode> [text1 [text2]]`: one 0x72DF, then exit (0 sent, 1 not).
pub fn one_shot(rest: &[String]) -> i32 {
    let Some(mode) = rest.first().and_then(|m| m.parse::<u8>().ok()) else {
        eprintln!("usage: wcp-car --kombi <mode 0..5, 4 = ours> [text1 [text2]]");
        return 2;
    };
    let t = |i: usize| rest.get(i).map(|s| fit(s, TEXT_MAX)).unwrap_or_default();
    let s = Shown { mode, text1: t(1), text2: t(2) };
    let host = env_or("WCP_RMT_HOST", "127.0.0.1");
    let port = env_int("WCP_RMT_PORT", RMT_SERVICE_PORT, 1, MAX_PORT);
    match send(&mut client(&host, port), &s) {
        Ok(true) => {
            eprintln!("0x72DF sent: mode {} [{}] [{}]", mode, String::from_utf8_lossy(&s.text1), String::from_utf8_lossy(&s.text2));
            0
        }
        Ok(false) => {
            eprintln!("devicemgr did not write the frame to the MCU");
            1
        }
        Err(e) => {
            eprintln!("{}:{}: {}", host, port, errstr(&e));
            1
        }
    }
}

struct State {
    media: Media,
    sent: Option<Shown>,      // what the MCU was last given (None: not known)
    sent_at: Option<Instant>,
    retry_at: Option<Instant>,
    stop: bool,
}

pub struct Kombi {
    host: String,
    port: i32,
    lines: Mutex<[Line; 2]>,
    lines_fixed: bool, // WCP_KOMBI_LINES set: kept, whatever the MCU shows mode 4 as
    page: AtomicBool,  // mode 4 is the AUDIO page (the bridge's feature bit 4)
    fm: Mutex<Option<(String, String)>>, // the station's lines (rds.rs), while it has RDS
    tracks: Mutex<[Option<Media>; 5]>,   // the other sources' tracks (Src::index)
    sources: [bool; 5],                  // WCP_KOMBI_SOURCES
    speakers: Option<Arc<Speakers>>,     // who has the speakers (any source on)
    refresh: Duration,
    calls: CallState,
    state: Mutex<State>,
    cv: Condvar,
    worker: Mutex<Option<JoinHandle<()>>>,
}

impl Kombi {
    /// From the environment; `enabled` false (fake mode) leaves the cluster alone. `calls` says
    /// when a phone call has the display (the Bluetooth app shows it).
    pub fn new(calls: CallState, enabled: bool) -> Arc<Self> {
        let on = enabled && env_int("WCP_KOMBI", 1, 0, 1) != 0;
        let port = if on { env_int("WCP_RMT_PORT", RMT_SERVICE_PORT, 0, MAX_PORT) } else { 0 };
        let mut sources = parse_sources(&env_or("WCP_KOMBI_SOURCES", "fm,bt,usb,sd,carplay"));
        if env_int("WCP_KOMBI_FM", 1, 0, 1) == 0 {
            sources[Src::Fm.index()] = false;
        }
        let me = Arc::new(Kombi {
            host: env_or("WCP_RMT_HOST", "127.0.0.1"),
            port,
            lines: Mutex::new(parse_lines(&env_or("WCP_KOMBI_LINES", AUDIO_PAGE_LINES))),
            // wcp.conf ships the default value: only another choice is kept over the AUDIO page's
            lines_fixed: !matches!(env_or("WCP_KOMBI_LINES", "").as_str(), "" | AUDIO_PAGE_LINES),
            page: AtomicBool::new(false),
            fm: Mutex::new(None),
            tracks: Mutex::new(Default::default()),
            sources,
            speakers: (port > 0 && sources.iter().any(|&x| x)).then(|| {
                Speakers::new(
                    env_or("WCP_SOURCE_HOST", "127.0.0.1"),
                    env_int("WCP_SOURCE_LISTEN_PORT", crate::idl::SOURCE_LISTENER_PORT, 0, MAX_PORT),
                    env_int("WCP_SOURCE_PORT", crate::idl::SOURCE_SERVICE_PORT, 0, MAX_PORT),
                )
            }),
            refresh: Duration::from_millis(env_int("WCP_KOMBI_REFRESH_MS", 5000, 1000, 600000) as u64),
            calls,
            state: Mutex::new(State { media: Media::default(), sent: None, sent_at: None, retry_at: None, stop: false }),
            cv: Condvar::new(),
            worker: Mutex::new(None),
        });
        if port > 0 {
            let names: Vec<&str> = Src::ALL.iter().filter(|s| me.sources[s.index()]).map(|s| s.name()).collect();
            logi!(
                "kombi: tracks to the cluster's AUDIO page (0x72DF via {}:{}), lines {:?}, refresh {} ms, from {}",
                me.host,
                me.port,
                me.lines.lock().unwrap(),
                me.refresh.as_millis(),
                if names.is_empty() { "no source".to_string() } else { names.join(", ") }
            );
            let w = me.clone();
            *me.worker.lock().unwrap() = Some(std::thread::spawn(move || w.run()));
        }
        me
    }

    pub fn stop(&self) {
        if let Some(s) = &self.speakers {
            s.stop();
        }
        self.state.lock().unwrap().stop = true;
        self.cv.notify_all();
        if let Some(t) = self.worker.lock().unwrap().take() {
            let _ = t.join();
        }
    }

    /// What the radio MCU shows mode 4 as: the AUDIO page (the patched image) or PHONE (stock).
    /// Picks the lines for it, unless WCP_KOMBI_LINES chose them.
    pub fn audio_page(&self, on: bool) {
        self.page.store(on, Ordering::SeqCst);
        self.cv.notify_all();
        if self.lines_fixed {
            return;
        }
        let new = parse_lines(if on { AUDIO_PAGE_LINES } else { DEFAULT_LINES });
        let mut l = self.lines.lock().unwrap();
        if *l != new {
            logi!("kombi: the MCU shows our track on its {} page: lines {:?}", if on { "AUDIO" } else { "PHONE" }, new);
            *l = new;
            drop(l);
            self.cv.notify_all();
        }
    }

    /// The station's RDS as it stands (None: no RDS, or it went quiet), from the MCU bridge.
    pub fn fm(&self, st: Option<&rds::Station>) {
        let new = st.and_then(fm_texts);
        let mut f = self.fm.lock().unwrap();
        if *f != new {
            *f = new;
            drop(f);
            self.cv.notify_all();
        }
    }

    /// Whether `src`'s track is shown at all (the cluster texts on, the source in WCP_KOMBI_SOURCES).
    pub fn wants(&self, src: Src) -> bool {
        self.port > 0 && self.sources[src.index()]
    }

    /// Another source's track as it stands (None: none, or the link went).
    pub fn track(&self, src: Src, m: Option<Media>) {
        let mut t = self.tracks.lock().unwrap();
        if t[src.index()] != m {
            t[src.index()] = m;
            drop(t);
            self.cv.notify_all();
        }
    }

    /// What the source with the speakers shows, when it is one of ours, on and known, on the AUDIO
    /// page.
    fn source_shown(&self) -> Option<Shown> {
        if !self.page.load(Ordering::SeqCst) {
            return None;
        }
        let src = Src::of_holder(self.speakers.as_ref()?.holder())?;
        if !self.sources[src.index()] {
            return None;
        }
        match src {
            Src::Fm => fm_wanted(self.fm.lock().unwrap().as_ref(), true, true),
            _ => self.tracks.lock().unwrap()[src.index()].as_ref().and_then(track_wanted),
        }
    }

    fn run(&self) {
        let mut c = client(&self.host, self.port);
        let mut failing = false;
        let mut held = false;
        // What the log last said was shown. Sends after a call or a failure (sent forgotten, so
        // sent again) are not news when it is the same.
        let mut logged: Option<Shown> = None;
        let mut st = self.state.lock().unwrap();
        while !st.stop {
            let now = Instant::now();
            let (call, call_at) = (self.calls)();
            if phone_holds(call, call_at, now) {
                if !held {
                    logi!("kombi: a phone call (status {}): the Bluetooth app has the cluster's display", call);
                    held = true;
                }
                // Not known after the call: sent again then.
                st.sent = None;
                st.sent_at = None;
                st = self.cv.wait_timeout(st, TICK).unwrap().0;
                continue;
            }
            if held {
                logi!("kombi: the call is over; the display is ours again");
                held = false;
            }
            let lines = self.lines.lock().unwrap().clone();
            // The tuner, Bluetooth, USB, SD or CarPlay plays and its texts are known: them; else off.
            let want = self.source_shown().unwrap_or_else(|| wanted(&st.media, false, &lines));
            if due(st.sent.as_ref(), st.sent_at, &want, now, self.refresh) && st.retry_at.map_or(true, |t| now >= t) {
                let changed = logged.as_ref() != Some(&want);
                drop(st);
                let r = send(&mut c, &want);
                st = self.state.lock().unwrap();
                match r {
                    Ok(true) => {
                        if changed {
                            let line = format!(
                                "kombi: mode {} [{}] [{}]",
                                want.mode,
                                String::from_utf8_lossy(&want.text1),
                                String::from_utf8_lossy(&want.text2)
                            );
                            if want == Shown::off() {
                                BLANKS.note("off", log::INFO, line);
                            } else {
                                logi!("{}", line);
                            }
                            logged = Some(want.clone());
                        }
                        if failing {
                            logi!("kombi: devicemgr answers again");
                        }
                        failing = false;
                        st.sent = Some(want);
                        st.sent_at = Some(Instant::now());
                        st.retry_at = None;
                    }
                    Ok(false) | Err(_) => {
                        if !failing {
                            match r {
                                Err(e) => logw!("kombi: {}:{}: {}; trying again every {} s", self.host, self.port, errstr(&e), RETRY.as_secs()),
                                _ => logw!("kombi: devicemgr did not write 0x72DF to the MCU; trying again every {} s", RETRY.as_secs()),
                            }
                        }
                        failing = true;
                        st.sent = None;
                        st.retry_at = Some(Instant::now() + RETRY);
                    }
                }
                continue;
            }
            st = self.cv.wait_timeout(st, TICK).unwrap().0;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn media(t: &str, a: &str, al: &str, app: &str) -> Media {
        Media { title: t.into(), artist: a.into(), album: al.into(), app: app.into() }
    }

    #[test]
    fn payload_is_the_mcus_layout() {
        // The MCU's 99-byte layout for "Daft Punk", "Get Lucky".
        let s = Shown { mode: 2, text1: b"Daft Punk".to_vec(), text2: b"Get Lucky".to_vec() };
        let p = payload(&s);
        assert_eq!(p.len(), 99);
        assert_eq!(&p[..9], b"Daft Punk");
        assert!(p[9..48].iter().all(|&b| b == 0));
        assert_eq!(&p[48..57], b"Get Lucky");
        assert_eq!(&p[96..], &[9, 9, 2]);
        let f = rmt_frame(CMD, &p);
        assert_eq!(&f[..5], &[2, 0x72, 0xDF, 100, 0]);
        assert_eq!(f.len(), 104);
    }

    #[test]
    fn fit_cuts_utf8_on_a_character_boundary() {
        assert_eq!(fit(&"é".repeat(30), 48), "é".repeat(24).into_bytes());
        assert_eq!(fit("\tA\nB ", 48), b"A B".to_vec());
        assert_eq!(fit("🎵🎵", 7), "🎵".as_bytes().to_vec());
        // Cut after a space (as in the emulator run): no space at the end.
        assert_eq!(fit("Ace of Spades (Live at Hammersmith Odeon, 1981) – Remastered", 48), b"Ace of Spades (Live at Hammersmith Odeon, 1981)".to_vec());
        let long = payload(&Shown { mode: 2, text1: vec![b'x'; 60], text2: vec![] });
        assert_eq!(long[96], 48);
    }

    #[test]
    fn lines_follow_the_setting() {
        let m = media("Get Lucky", "Daft Punk", "RAM", "Spotify");
        let s = wanted(&m, true, &parse_lines("artist,title"));
        assert_eq!((s.mode, s.text1.as_slice(), s.text2.as_slice()), (4, &b"Daft Punk"[..], &b"Get Lucky"[..]));
        let s = wanted(&m, true, &parse_lines("title,album"));
        assert_eq!((s.text1.as_slice(), s.text2.as_slice()), (&b"Get Lucky"[..], &b"RAM"[..]));
        // The default: the phone display's one line has both (with the title).
        let s = wanted(&m, true, &parse_lines(DEFAULT_LINES));
        assert_eq!((s.text1.as_slice(), s.text2.as_slice()), (&b"Daft Punk - Get Lucky"[..], &b"RAM"[..]));
        let s = wanted(&media("The Wave", "Jungle", "", "Spotify"), true, &parse_lines(DEFAULT_LINES));
        assert_eq!((s.text1.as_slice(), s.text2.as_slice()), (&b"Jungle - The Wave"[..], &b"Spotify"[..]));
        let s = wanted(&m, true, &parse_lines("title+album+app,artist"));
        assert_eq!(s.text1.as_slice(), &b"Get Lucky - RAM - Spotify"[..]);
        for bad in ["nonsense", "artist", "artist+,title", "artist,title,album", ""] {
            assert_eq!(parse_lines(bad), [vec![Field::Artist, Field::Title], vec![Field::Album]], "{bad:?}");
        }
    }

    #[test]
    fn off_unless_ours_and_fallbacks() {
        let two = parse_lines("artist,title");
        let m = media("Get Lucky", "Daft Punk", "", "Spotify");
        assert_eq!(wanted(&m, false, &two), Shown::off());
        // A podcast without an artist: the app's name instead.
        let s = wanted(&media("Episode 12", "", "", "Pocket Casts"), true, &two);
        assert_eq!((s.text1.as_slice(), s.text2.as_slice()), (&b"Pocket Casts"[..], &b"Episode 12"[..]));
        // The same with the default lines: the title alone on the first, the app's name below.
        let s = wanted(&media("Episode 12", "", "", "Pocket Casts"), true, &parse_lines(DEFAULT_LINES));
        assert_eq!((s.text1.as_slice(), s.text2.as_slice()), (&b"Episode 12"[..], &b"Pocket Casts"[..]));
        // Nothing known yet.
        let s = wanted(&media("", "", "", "YouTube Music"), true, &two);
        assert_eq!((s.mode, s.text1.as_slice(), s.text2.as_slice()), (MODE_TRACK, &b"Android Auto"[..], &b"YouTube Music"[..]));
    }

    #[test]
    fn resends_texts_on_refresh_and_off_once() {
        let r = Duration::from_secs(5);
        let t0 = Instant::now();
        let song = Shown { mode: MODE_TRACK, text1: b"A".to_vec(), text2: b"T".to_vec() };
        assert!(due(None, None, &Shown::off(), t0, r)); // the first look: off once, at start
        assert!(!due(Some(&Shown::off()), Some(t0), &Shown::off(), t0 + r * 10, r));
        assert!(due(Some(&Shown::off()), Some(t0), &song, t0, r));
        assert!(!due(Some(&song), Some(t0), &song, t0 + r / 2, r));
        assert!(due(Some(&song), Some(t0), &song, t0 + r, r)); // the MCU may have dropped it
        assert!(due(Some(&song), Some(t0), &Shown::off(), t0, r));
    }

    #[test]
    fn a_call_holds_the_display_until_it_settles() {
        let t0 = Instant::now();
        assert!(!phone_holds(0, None, t0)); // no call seen yet
        assert!(phone_holds(1, Some(t0), t0)); // dialling
        assert!(phone_holds(4, Some(t0), t0 + Duration::from_secs(60))); // ringing, however long
        assert!(phone_holds(0, Some(t0), t0 + CALL_SETTLE / 2)); // just ended: the app's clear first
        assert!(!phone_holds(0, Some(t0), t0 + CALL_SETTLE));
    }

    #[test]
    fn fm_texts_from_rds() {
        let mut st = rds::Station { ps: Some("TESTFM".into()), rt: Some("Now: Jungle with The Wave".into()), ..Default::default() };
        assert_eq!(fm_texts(&st), Some(("TESTFM".into(), "Now: Jungle with The Wave".into())));
        st.rtplus_artist = Some("Jungle".into());
        st.rtplus_title = Some("The Wave".into());
        assert_eq!(fm_texts(&st), Some(("TESTFM".into(), "Jungle - The Wave".into())));
        st.ps = None;
        assert_eq!(fm_texts(&st), None, "no name, nothing");
        let t = ("TESTFM".to_string(), "Jungle - The Wave".to_string());
        let s = fm_wanted(Some(&t), true, true).unwrap();
        assert_eq!((s.mode, s.text1.as_slice(), s.text2.as_slice()), (MODE_TRACK, &b"TESTFM"[..], &b"Jungle - The Wave"[..]));
        assert_eq!(fm_wanted(Some(&t), false, true), None, "the tuner does not play");
        assert_eq!(fm_wanted(Some(&t), true, false), None, "stock MCU: mode 4 would be a phone call");
        assert_eq!(fm_wanted(None, true, true), None);
    }

    #[test]
    fn the_audio_page_shows_artist_and_title_on_two_lines() {
        let l = parse_lines(AUDIO_PAGE_LINES);
        let m = Media::parse("Get Lucky\tDaft Punk\tRandom Access Memories\tSpotify");
        let s = wanted(&m, true, &l);
        assert_eq!((s.mode, s.text1.as_slice(), s.text2.as_slice()), (MODE_TRACK, &b"Daft Punk"[..], &b"Get Lucky"[..]));
    }

    #[test]
    fn media_line_parses_tabs() {
        assert_eq!(Media::parse("Get Lucky\tDaft Punk\tRAM\tSpotify"), media("Get Lucky", "Daft Punk", "RAM", "Spotify"));
        assert_eq!(Media::parse("Only title"), media("Only title", "", "", ""));
    }

    #[test]
    fn other_sources_show_artist_and_title() {
        let m = |t: &str, a: &str, al: &str, app: &str| Media { title: t.into(), artist: a.into(), album: al.into(), app: app.into() };
        let s = track_wanted(&m("Get Lucky", "Daft Punk", "RAM", "")).unwrap();
        assert_eq!((s.mode, s.text1.as_slice(), s.text2.as_slice()), (MODE_TRACK, &b"Daft Punk"[..], &b"Get Lucky"[..]));
        let s = track_wanted(&m("Track 01", "", "", "Spotify")).unwrap();
        assert_eq!((s.text1.as_slice(), s.text2.as_slice()), (&b"Track 01"[..], &b"Spotify"[..]));
        let s = track_wanted(&m("", "Daft Punk", "RAM", "")).unwrap();
        assert_eq!((s.text1.as_slice(), s.text2.as_slice()), (&b"Daft Punk"[..], &b"RAM"[..]));
        assert_eq!(track_wanted(&m(" ", "", "RAM", "Music")), None, "no track: the radio's own display");
    }

    #[test]
    fn sources_by_the_speakers_holder() {
        assert_eq!(Src::of_holder(1), Some(Src::Fm));
        assert_eq!(Src::of_holder(9), Some(Src::Bt));
        assert_eq!((Src::of_holder(14), Src::of_holder(15)), (Some(Src::Sd), Some(Src::Sd)));
        assert_eq!((Src::of_holder(16), Src::of_holder(17)), (Some(Src::Usb), Some(Src::Usb)));
        assert_eq!(Src::of_holder(25), Some(Src::CarPlay));
        assert_eq!(Src::of_holder(34), None, "CarLife's media is not one of these");
        assert_eq!(parse_sources("fm,carplay, bt ,x"), [true, true, false, false, true]);
        assert_eq!(parse_sources(""), [false; 5]);
    }
}
