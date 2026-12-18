//! The broker's decisions: which one phone may use the car, and what to do next. No I/O and no clock of its own: each
//! method takes the time and returns the effects for the caller (ui.rs `Hub`) to carry out once the broker's lock is
//! released, so every order of events can be replayed in a test (the car's timelines are at the end of this file).
//!
//! - **The car** (`car`): the session in use, with an id. Events name the session they belong to (its id, or the lease
//!   id of an Android Auto session), so an event that arrives late for a session already ended (a switch, a stop) is
//!   ignored instead of ending the next one.
//! - **Who may come** (`policy`): anyone (`Open`), only one phone (`Hold`: chosen on the screen, paired in the
//!   pairing window, or kept for the phone whose session ended by itself), or no one (`Quiet`, after Disconnect).
//! - **Phones switched away from** (`away`, their Wi-Fi addresses): they may stay on the access point, idle (nothing
//!   sends them off: the dongle's driver ignored hostapd's deny list, and a phone sent off rejoined 0.1 s later, car
//!   2026-12-12). So they are left out wherever stations are counted, and the Android Auto lease refuses them. A phone
//!   leaves the list when the broker lets it in again, when it is chosen, or when it is forgotten.
//! - **Reaching phones** (`reach`, `plan`): the reconnect loop's choices. Paging a phone holds the dongle's Bluetooth
//!   for up to 5.12 s, and meanwhile no phone can call the car; some iPhones never answer the car's call and only
//!   connect when they call it themselves (car, 2026-12-12: 68 pages out of 68 timed out). So pages are few and spaced,
//!   and a phone that has only ever called in is not paged at all.
//! - **The radio's power** (`power_on`): nothing is paged or let in while the radio is off (car, 2026-12-12: an iPhone
//!   started CarPlay 14 s after the ignition went off). A session that ends as the radio goes off keeps the car for
//!   its phone from the moment the radio is on again.
//! - **Pairing** (`pairing_open`): new pairings only while the pairing window is open (Add phone), or while no phone
//!   is known.
use crate::phones::{fmt_addr, ui_state_v1, Extra, Kind, Registry, State};
use std::collections::HashMap;
use std::time::{Duration, Instant};

pub type Addr = [u8; 6];

/// How long a phone chosen on the screen keeps the car while it does not come. It was 2 minutes, and then the phone
/// used before came back by itself: "my phone tries to connect at all times" (car, 2026-12-12).
pub const HOLD: Duration = Duration::from_secs(600);
/// How long a phone whose session ended by itself keeps the car (an iPhone that called the car itself did so 18 s
/// after its session ended: car, 2026-12-12).
pub const KEEP: Duration = Duration::from_secs(60);
/// A chosen phone that has not connected after this long is reported (`failed`); one just paired gets less.
pub const CHOSEN_TIMEOUT: Duration = Duration::from_secs(45);
pub const PAIRED_TIMEOUT: Duration = Duration::from_secs(30);
/// How long the pairing line stays in ui-state.
pub const NEW_PHONE_SHOWN: Duration = Duration::from_secs(300);
/// An iPhone's Bluetooth session that has not brought AirPlay up after this long is ended (one identified that never
/// asks for CarPlay, "Not now" or locked, held the car for good).
pub const IAP2_LIMIT: Duration = Duration::from_secs(90);
/// After the Bluetooth session of an iPhone sent the Wi-Fi details ends, how long it may take to start AirPlay.
pub const AIRPLAY_WAIT: Duration = Duration::from_secs(30);
/// An Android phone's set-up that has not put it on the access point after this long is closed.
pub const AA_SETUP_LIMIT: Duration = Duration::from_secs(60);
/// AirPlay still up for a session that has ended (the stop sent, its end not yet heard): given up after this.
pub const AIRPLAY_STALE: Duration = Duration::from_secs(10);
/// At least this between two pages or nudges, so phones that call the car get through.
pub const GAP: Duration = Duration::from_secs(2);
/// A held phone that did not answer is tried again after this.
pub const HELD_RETRY: Duration = Duration::from_secs(8);
/// A phone that did not answer is tried again after 30 s, 1, 2, then 5 minutes.
pub const BACKOFF: [u64; 4] = [30, 60, 120, 300];
/// A phone that called the car after this many unanswered pages in a row is taken to answer none.
pub const CALLS_IN_AFTER: u32 = 2;
/// Nudges in the background for an Android phone that never opens its set-up, before they stop (until it is chosen,
/// kept, or comes by itself): each opens its headset gateway for a moment.
pub const MAX_BACKGROUND_NUDGES: u32 = 6;
/// A session must have been live this long for its end to keep the car for its phone; shorter ones keep it at most
/// MAX_SHORT_KEEPS times in a row (until a user's choice or a lasting session), or a session that fails at once
/// would hold the car for its phone for ever.
pub const KEEP_EARNED: Duration = Duration::from_secs(20);
pub const MAX_SHORT_KEEPS: u32 = 2;
/// A phone calling the car this soon after a page it did not answer was there and deaf to pages ("calls in"); later,
/// it was simply away.
pub const CALLS_IN_WINDOW: Duration = Duration::from_secs(20);
/// A phone marked "calls in" is still paged this often, so a wrong mark heals.
pub const CALLS_IN_PROBE: Duration = Duration::from_secs(600);
/// The radio off this long (the user, or the car with the key out) ends Disconnect's quiet and forgets the phones
/// switched away from: a new drive starts fresh. An engine start's standby is about 0.5 s and leaves both.
pub const QUIET_ENDS_AFTER_OFF: Duration = Duration::from_secs(5);
/// After a restart of wcpd during Android Auto, its phone keeps the car this long and is nudged only after
/// RESTART_NUDGE_DELAY, so the shim can register its running session again first.
pub const RESTART_HOLD: Duration = Duration::from_secs(15);
pub const RESTART_NUDGE_DELAY: Duration = Duration::from_secs(6);
/// An Android phone on the access point with no lease after this long is not running Android Auto (the shim refused
/// it, or the receiver is down): its session ends. Only once a lease has been seen in this run (a shim that leases).
pub const AA_LEASE_WAIT: Duration = Duration::from_secs(45);
/// After AirPlay is up, the iAP2 Bluetooth link is released after this.
pub const IAP2_RELEASE_AFTER: Duration = Duration::from_secs(8);
/// After the lease is granted (the phone's Android Auto runs over Wi-Fi), its set-up link is released after this.
/// Kept open, the phone showed the dongle connected beside the car's own radio for the whole session (car
/// 2026-12-13); aa-proxy-rs closes it as soon as the phone's TCP session is up.
pub const AA_SETUP_RELEASE_AFTER: Duration = Duration::from_secs(3);
/// The page timeouts set on the dongle (HCI Write Page Timeout, 0.625 ms slots): the default 5.12 s, and 10.24 s for
/// the first page of a phone chosen on the screen (a phone that scans every 2.56 s may need more than one try's time).
pub const PAGE_NORMAL: u16 = 0x2000;
pub const PAGE_LONG: u16 = 0x4000;

fn log(m: &str) {
    println!("[broker] {m}");
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Link {
    Iap2,
    AaSetup,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Session {
    pub sid: u64,
    pub phone: Addr,
    pub kind: Kind,
    /// Its Bluetooth link is open: the iAP2 session, or the Android Auto set-up.
    pub link: bool,
    /// AirPlay is up, or the Android phone is on the access point.
    pub live: bool,
    /// The shim's Android Auto lease (ui.sock `aa-session`), while it is open.
    pub lease: Option<u64>,
    pub since: Instant,
    /// The iAP2 link ended after the Wi-Fi details were sent: AirPlay is awaited until AIRPLAY_WAIT after this.
    pub awaiting_airplay: Option<Instant>,
    /// Fallback without a lease: polls that did not find the Android phone on the access point.
    pub misses: u32,
    /// When it went live (AirPlay up, or the Android phone on the access point).
    pub live_since: Option<Instant>,
    /// The CarPlay hook's number for this session (`start`'s `ok GEN`): AirPlay's events are credited by it.
    pub token: Option<u64>,
    /// The phone waits on a question on its own screen (an iPhone asking "Use CarPlay?" after pairing): the Phones
    /// screen says to check the phone (ui-state `confirm=`).
    pub asking: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Why {
    Chosen,
    Paired,
    Kept,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Hold {
    pub phone: Addr,
    /// None: the radio is off, and the time starts when it is on again.
    pub until: Option<Instant>,
    pub why: Why,
    /// The first page of a chosen phone, with the long page timeout, has gone out.
    pub long_paged: bool,
    /// The one page a kept phone that only calls in still gets has gone out.
    pub probed: bool,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Policy {
    Open,
    Hold(Hold),
    Quiet,
}

#[derive(Clone, Debug)]
struct Chosen {
    addr: Addr,
    at: Instant,
    timeout: Duration,
    answered: bool,
    android: bool,
}

#[derive(Clone, Debug)]
pub struct NewPhone {
    pub addr: Addr,
    pub code: Option<u32>,
    pub name: String,
    pub paired: bool,
    pub at: Instant,
}

/// What the reconnect loop knows about reaching a phone.
#[derive(Clone, Debug, Default)]
pub struct Reach {
    pub next_try: Option<Instant>,
    /// Unanswered pages in a row, and when the last one was.
    pub timeouts: u32,
    pub last_no_answer: Option<Instant>,
    /// Pages that failed otherwise (an empty SDP answer, an error) in a row: their back-off.
    pub fails: u32,
    /// It answers no page: it connects only by calling the car (kept in /storage/data/wcp/calls-in).
    pub calls_in: bool,
    /// Its SDP has no iAP2 record: an Android phone, nudged instead of paged.
    pub android: bool,
    /// Background nudges that brought no set-up.
    pub nudges: u32,
    /// When its Android Auto set-up last arrived.
    pub arrived: Option<Instant>,
}

/// How a page went.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Paged {
    /// iAP2 opened (the link is then offered with `link_in`).
    Opened,
    /// No answer: the page timed out ("Host is down").
    NoAnswer,
    /// It answered without an iAP2 service record.
    NoIap2,
    /// Any other error.
    Failed,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Effect {
    /// Write ui-state.
    Publish,
    /// Write the phones file.
    Save,
    /// Write the broker's state for a restarted wcpd (/tmp/run/wcp/broker).
    Persist,
    /// Write the calls-in list.
    SaveCallsIn,
    /// A phone was forgotten: the access point gets a new name and password at its next start
    /// (/storage/data/wcp/ap.renew, wcp-init), so the forgotten phone cannot rejoin it. The phones kept are given
    /// the new ones at their next session, over Bluetooth, as always.
    RenewWifi,
    /// End this session's iAP2 Bluetooth link.
    StopIap2(u64),
    /// The session runs over Wi-Fi: end its Bluetooth link after this long (`release_due`): CarPlay's iAP2 link once
    /// AirPlay is up, an Android phone's set-up link once its lease is granted. The phone then keeps Bluetooth only
    /// with the car's own radio, for calls.
    ReleaseLinkLater(u64, Duration),
    /// carplay.sock `stop GEN` (None: `stop`, whichever session runs).
    StopCarplay(Option<u64>),
    /// Close this session's Android Auto set-up link.
    CloseAaSetup(u64),
    /// `end WHY` on this Android Auto lease: the shim ends the session.
    EndLease(u64, String),
    Unpair(Addr),
    /// New pairings accepted (bondable, discoverable) or not.
    PairingOpen(bool),
    ResolveName(Addr),
    ResolveNewPhoneName(Addr),
    /// Cut the reconnect loop's wait short.
    Wake,
    /// Send this Wi-Fi address off the access point (hostapd DEAUTHENTICATE): an Android phone whose session the
    /// screen ended. Left on, Android Auto keeps the car's Wi-Fi and waits to resume the old session, and the next
    /// nudge does not start a new one (car 2026-12-13: 0 of 3 nudges worked with the phone still on, against 3 of 4
    /// on 2026-12-12 when every switch sent the old phone off). An iPhone is left on: it rejoined at once anyway.
    /// Carried out 1.5 s later (ui.rs), after the session's own end has reached the phone.
    SendOffWifi(Addr),
}

/// The reconnect loop's next step.
#[derive(Clone, Debug, PartialEq)]
pub enum Action {
    Wait(Duration),
    Page { phone: Addr, timeout: u16 },
    Nudge { phone: Addr, chosen: bool },
}

#[derive(Clone, Debug)]
pub struct Settings {
    pub btname: String,
    /// The pairing window's length.
    pub window: Duration,
    /// Wireless Android Auto is on.
    pub android: bool,
    /// The car is open to new pairings for `window` after each start too (WCP_PAIR_AT_START).
    pub pair_at_start: bool,
}

pub struct Broker {
    pub reg: Registry,
    pub car: Option<Session>,
    /// The session AirPlay is up for, and since when.
    pub airplay: Option<(u64, Instant)>,
    pub policy: Policy,
    pub away: Vec<Addr>,
    chosen: Option<Chosen>,
    pub failed: Option<(Addr, &'static str)>,
    pub window: Option<Instant>,
    pub new_phone: Option<NewPhone>,
    pub bt_ready: bool,
    pub power_on: bool,
    pub reach: HashMap<Addr, Reach>,
    /// Since when the radio has been off.
    pub off_since: Option<Instant>,
    /// Sessions in a row that ended by themselves before KEEP_EARNED.
    pub short_sessions: u32,
    /// Phones whose Wi-Fi address came from a lease (the ARP table of a phone talking to the receiver), not a guess.
    pub confirmed: Vec<Addr>,
    /// A shim that leases has been seen in this run.
    pub lease_seen: bool,
    last_action: Option<Instant>,
    next_id: u64,
    pub cfg: Settings,
}

/// The station that joined last (the smallest connected_time; the first of equals), away ones left out.
pub fn newest(stations: &[(Addr, u64)], away: &[Addr]) -> Option<Addr> {
    stations.iter().filter(|(a, _)| !away.contains(a)).min_by_key(|(_, t)| *t).map(|(a, _)| *a)
}

fn backoff(n: u32) -> Duration {
    Duration::from_secs(BACKOFF[(n.max(1) as usize - 1).min(BACKOFF.len() - 1)])
}

impl Broker {
    pub fn new(reg: Registry, cfg: Settings, calls_in: &[Addr], now: Instant) -> Broker {
        let mut reach = HashMap::new();
        for p in &reg.phones {
            reach.insert(p.addr, Reach { next_try: Some(now), calls_in: calls_in.contains(&p.addr), ..Reach::default() });
        }
        let window = (cfg.pair_at_start && !reg.phones.is_empty()).then(|| now + cfg.window);
        Broker {
            reg, car: None, airplay: None, policy: Policy::Open, away: Vec::new(), chosen: None, failed: None, window,
            new_phone: None, bt_ready: false, power_on: true, reach, off_since: None, short_sessions: 0, confirmed: Vec::new(),
            lease_seen: false, last_action: None, next_id: 1, cfg,
        }
    }

    fn id(&mut self) -> u64 {
        self.next_id += 1;
        self.next_id
    }

    fn label(&self, a: &Addr) -> String {
        self.reg.label(a)
    }

    fn reach(&mut self, a: Addr) -> &mut Reach {
        self.reach.entry(a).or_default()
    }

    fn wifi_of(&self, a: &Addr) -> Option<Addr> {
        self.reg.get(a).and_then(|p| p.wifi)
    }

    /// New pairings are accepted now: the pairing window is open, or no phone is known.
    pub fn pairing_open(&self, now: Instant) -> bool {
        self.reg.phones.is_empty() || self.window.is_some_and(|w| now < w)
    }

    pub fn held(&self) -> Option<Addr> {
        match &self.policy {
            Policy::Hold(h) => Some(h.phone),
            _ => None,
        }
    }

    /// The calls-in list, for its file.
    pub fn calls_in_text(&self) -> String {
        let mut v: Vec<&Addr> = self.reach.iter().filter(|(a, r)| r.calls_in && self.reg.get(a).is_some()).map(|(a, _)| a).collect();
        v.sort();
        v.iter().map(|a| format!("{}\n", fmt_addr(a))).collect()
    }

    // ---- who may use the car ------------------------------------------------------------------------------------

    /// Why `phone` may not use the car now, if it may not. A phone the car has not paired with gets in only while new
    /// pairings are open: its link is authenticated (the listeners ask for it), so it has just paired in the window.
    fn refusal(&self, now: Instant, phone: &Addr) -> Option<String> {
        if self.reg.get(phone).is_none() && !self.pairing_open(now) {
            return Some("not paired with this car".into());
        }
        if !self.power_on {
            return Some("the radio is off".into());
        }
        if self.policy == Policy::Quiet {
            return Some("Disconnect was chosen: no phone until one is chosen".into());
        }
        if let Some(s) = &self.car {
            if s.phone != *phone {
                return Some(format!("another phone is in use ({})", fmt_addr(&s.phone)));
            }
        }
        if let Policy::Hold(h) = &self.policy {
            if h.phone != *phone {
                return Some(format!("another phone is in use or was chosen on the screen (the car waits for {})", fmt_addr(&h.phone)));
            }
        }
        None
    }

    /// A phone's Bluetooth link arrived (`inbound`: it called the car; else the car's page or nudge). Admitted: the
    /// session's id, and the phone is now in use. The check and the claim are one step, so two links arriving together
    /// can't both get in.
    pub fn link_in(&mut self, now: Instant, phone: Addr, link: Link, inbound: bool) -> (Result<u64, String>, Vec<Effect>) {
        let kind = if link == Link::Iap2 { Kind::CarPlay } else { Kind::AndroidAuto };
        if let Some(why) = self.refusal(now, &phone) {
            return (Err(why), vec![]);
        }
        let mut fx = vec![Effect::Publish, Effect::Persist];
        if let Some(s) = &mut self.car {
            // The same phone again, between its set-up and its session (it closed its link before joining the Wi-Fi):
            // the link joins the session it has. Not once the session runs: a second iAP2 session would start CarPlay
            // again in the middle of it.
            if s.kind != kind || s.link || s.live {
                return (Err("it is already connected".into()), vec![]);
            }
            s.link = true;
            s.awaiting_airplay = None;
            return (Ok(s.sid), fx);
        }
        if self.reg.get(&phone).is_none() {
            // Paired in the window, its link here before the pairing's key was reported (paired()).
            log(&format!("{} is new: it paired in the pairing window", fmt_addr(&phone)));
            if let Some(d) = self.reg.add(&phone) {
                self.reach.remove(&d);
                fx.push(Effect::Unpair(d));
            }
        }
        let sid = self.id();
        self.car = Some(Session { sid, phone, kind, link: true, live: false, lease: None, since: now, awaiting_airplay: None, misses: 0, live_since: None, token: None, asking: false });
        self.back(&phone);
        self.reg.touch(&phone);
        self.reg.set_kind(&phone, kind);
        fx.extend([Effect::Save, Effect::ResolveName(phone)]);
        if let Some(c) = self.chosen.as_mut().filter(|c| c.addr == phone) {
            c.answered = true;
            c.android |= kind == Kind::AndroidAuto;
        }
        if let Policy::Hold(h) = &mut self.policy {
            if h.phone == phone {
                log(&format!("{} connected as the car waited for it", fmt_addr(&phone)));
                h.until = h.until.map(|u| u.max(now + Duration::from_secs(30)));
            }
        }
        let calls_in = {
            let r = self.reach(phone);
            if link == Link::AaSetup {
                r.android = true;
                r.nudges = 0;
                r.arrived = Some(now);
            }
            // Deaf to pages, not away: it called the car soon after a page it did not answer. A phone that connects at
            // any other time was simply away when it was paged.
            let deaf = r.last_no_answer.is_some_and(|t| now.duration_since(t) <= CALLS_IN_WINDOW);
            let newly = inbound && link == Link::Iap2 && r.timeouts >= CALLS_IN_AFTER && deaf && !r.calls_in;
            if newly {
                r.calls_in = true;
            }
            r.timeouts = 0;
            r.fails = 0;
            newly
        };
        if calls_in {
            log(&format!("{} called the car after {} unanswered pages: it is not paged from now on", fmt_addr(&phone), CALLS_IN_AFTER));
            fx.push(Effect::SaveCallsIn);
        }
        (Ok(sid), fx)
    }

    /// A phone's Wi-Fi address off the switched-away list: it is chosen, let in, or forgotten.
    fn back(&mut self, phone: &Addr) {
        if let Some(w) = self.wifi_of(phone) {
            self.away.retain(|d| *d != w);
        }
    }

    /// End the session in use from the screen (a switch, Disconnect, Forget): its links close, and (`away`) its phone
    /// goes on the switched-away list. It leaves `car` at once; its late events are then ignored.
    fn end_by_screen(&mut self, away: bool, why: &str) -> Vec<Effect> {
        let Some(s) = self.car.take() else { return vec![] };
        log(&format!("{}'s session ended on the screen: {why}", fmt_addr(&s.phone)));
        let mut fx = Vec::new();
        if let Some(w) = self.wifi_of(&s.phone).filter(|w| away && !self.away.contains(w)) {
            self.away.push(w);
        }
        if s.kind == Kind::AndroidAuto {
            if let Some(w) = self.wifi_of(&s.phone) {
                fx.push(Effect::SendOffWifi(w));
            }
        }
        if s.link {
            fx.push(match s.kind {
                Kind::AndroidAuto => Effect::CloseAaSetup(s.sid),
                _ => Effect::StopIap2(s.sid),
            });
        }
        if let Some(l) = s.lease {
            fx.push(Effect::EndLease(l, why.into()));
        }
        if s.kind == Kind::CarPlay {
            fx.push(Effect::StopCarplay(s.token));
        }
        fx
    }

    /// The session ended by itself (not by the screen): with no hold or quiet in force, its phone keeps the car for
    /// KEEP, from now or, with the radio off, from when it is on again. Only a session that lasted earns it; short
    /// ones get it MAX_SHORT_KEEPS times in a row, so a phone whose sessions fail at once cannot hold the car for ever.
    fn ended_by_itself(&mut self, now: Instant, s: &Session, why: &str) -> Vec<Effect> {
        let lived = s.live_since.map(|t| now.duration_since(t));
        log(&format!("{}'s session ended by itself: {why}{}", fmt_addr(&s.phone),
            lived.map(|d| format!(" (live {} s)", d.as_secs())).unwrap_or_default()));
        let fx = vec![Effect::Publish, Effect::Persist, Effect::Wake];
        let earned = lived.is_some_and(|d| d >= KEEP_EARNED);
        if earned {
            self.short_sessions = 0;
        } else {
            self.short_sessions += 1;
        }
        if self.policy != Policy::Open || self.reg.get(&s.phone).is_none() {
            return fx;
        }
        if !earned && self.short_sessions > MAX_SHORT_KEEPS {
            log(&format!("no keep: {} short sessions in a row; any phone may come", self.short_sessions));
            return fx;
        }
        let until = self.power_on.then(|| now + KEEP);
        log(&format!("{} keeps the car for {} s{}", fmt_addr(&s.phone), KEEP.as_secs(),
            if until.is_none() { " from when the radio is on again" } else { "" }));
        self.policy = Policy::Hold(Hold { phone: s.phone, until, why: Why::Kept, long_paged: false, probed: false });
        self.reach(s.phone).next_try = Some(now);
        fx
    }

    /// A session's Bluetooth link closed: the iAP2 session (`sent_wifi`: CarPlayStartSession went out) or the Android
    /// set-up.
    pub fn link_closed(&mut self, now: Instant, sid: u64, sent_wifi: bool) -> Vec<Effect> {
        let Some(s) = self.car.as_mut().filter(|s| s.sid == sid) else { return vec![] };
        s.link = false;
        if s.live || s.lease.is_some() {
            return vec![Effect::Publish];
        }
        if s.kind == Kind::CarPlay && sent_wifi {
            // The phone may leave Bluetooth before it has joined the access point.
            s.awaiting_airplay = Some(now);
            return vec![];
        }
        let s = self.car.take().unwrap();
        log(&format!("{}: its Bluetooth link closed before a session started", fmt_addr(&s.phone)));
        let mut fx = vec![Effect::Publish, Effect::Persist, Effect::Wake];
        if s.kind == Kind::CarPlay {
            fx.push(Effect::StopCarplay(s.token));
        }
        fx
    }

    /// The CarPlay hook numbered session `sid`'s CarPlay `gen` (its `start` answered `ok GEN`).
    pub fn carplay_token(&mut self, sid: u64, gen: u64) -> Vec<Effect> {
        if let Some(s) = self.car.as_mut().filter(|s| s.sid == sid) {
            s.token = Some(gen);
            return vec![];
        }
        // A session already ended (the screen chose another phone while it was starting): its CarPlay goes.
        log(&format!("CarPlay {gen} was started for a session already over: stopped"));
        vec![Effect::StopCarplay(Some(gen))]
    }

    /// Session `sid`'s phone waits on its user (`asking`), or no longer does (session.rs, ASK_AFTER).
    pub fn phone_asking(&mut self, sid: u64, asking: bool) -> Vec<Effect> {
        match self.car.as_mut() {
            Some(s) if s.sid == sid && s.asking != asking => {
                s.asking = asking;
                log(&format!("{} {}", fmt_addr(&s.phone), if asking { "asks its user before CarPlay can start" } else { "no longer asks its user" }));
                vec![Effect::Publish]
            }
            _ => vec![],
        }
    }

    /// The session runs over Wi-Fi (`ReleaseLinkLater`): its Bluetooth link is no longer needed.
    pub fn release_due(&mut self, sid: u64) -> Vec<Effect> {
        match &self.car {
            Some(s) if s.sid == sid && s.live && s.link && s.kind == Kind::AndroidAuto && s.lease.is_some() => {
                log("releasing the Android Auto set-up link: the phone's session runs over Wi-Fi");
                vec![Effect::CloseAaSetup(sid)]
            }
            Some(s) if s.sid == sid && s.live && s.link && s.kind == Kind::CarPlay => {
                log("releasing the Bluetooth iAP2 link");
                vec![Effect::StopIap2(sid)]
            }
            _ => vec![],
        }
    }

    /// AirPlay up or down (carplay.sock `event iap`), for the hook's session `token` (None: an older hook). AirPlay is
    /// credited only to the CarPlay session that started it; up for any other is stopped.
    pub fn airplay(&mut self, now: Instant, on: bool, token: Option<u64>) -> Vec<Effect> {
        let ours = |s: &Session| s.kind == Kind::CarPlay && (token.is_none() || s.token.is_none() || s.token == token);
        if on {
            let Some(s) = self.car.as_mut().filter(|s| ours(s)) else {
                log(&format!("AirPlay is up for no session of ours ({})", token.map(|t| t.to_string()).unwrap_or("no number".into())));
                self.airplay = Some((0, now));
                return token.map(|t| vec![Effect::StopCarplay(Some(t))]).unwrap_or_default();
            };
            s.live = true;
            s.live_since = Some(now);
            s.awaiting_airplay = None;
            s.token = s.token.or(token);
            let (sid, phone, link) = (s.sid, s.phone, s.link);
            self.airplay = Some((sid, now));
            let mut fx = vec![Effect::Publish, Effect::Persist];
            fx.extend(self.started(phone, "its session started"));
            if link {
                fx.push(Effect::ReleaseLinkLater(sid, IAP2_RELEASE_AFTER));
            }
            return fx;
        }
        let owner = self.airplay.map(|(sid, _)| sid);
        let mine = self.car.as_ref().filter(|s| ours(s) && (token.is_some() || Some(s.sid) == owner)).cloned();
        let Some(s) = mine.filter(|s| s.live) else {
            // The end of a session already ended (the screen stopped it): its stop was sent then. One with an old
            // number while AirPlay is up for the session in use is that old session's: the one in use keeps AirPlay
            // (it once lost it here, and its own end without a number would then have gone unheard).
            let in_use_owns = self.car.as_ref().is_some_and(|c| c.live && Some(c.sid) == owner);
            if token.is_some() && in_use_owns {
                log("AirPlay ended for a session already over (its number); AirPlay stays with the session in use");
                return vec![];
            }
            self.airplay = None;
            // The car is free now: the reconnect loop, which saw AirPlay still up after the switch and waits 15 s, is
            // woken (car 2026-12-13: three switches between iPhones took 15 to 18 s for that).
            log("AirPlay ended for a session already over");
            return if owner.is_some() { vec![Effect::Wake] } else { vec![] };
        };
        self.airplay = None;
        self.car = None;
        let mut fx = vec![Effect::StopCarplay(s.token)];
        if s.link {
            fx.push(Effect::StopIap2(s.sid));
        }
        fx.extend(self.ended_by_itself(now, &s, "AirPlay ended"));
        fx
    }

    /// The phone in use is in session: its hold has done its job, and its report is cleared.
    fn started(&mut self, phone: Addr, why: &str) -> Vec<Effect> {
        if self.chosen.as_ref().is_some_and(|c| c.addr == phone) {
            self.chosen = None;
        }
        if self.failed.is_some_and(|(a, _)| a == phone) {
            self.failed = None;
        }
        if self.held() == Some(phone) {
            log(&format!("hold for {} ended: {why}", fmt_addr(&phone)));
            self.policy = Policy::Open;
        }
        vec![Effect::Publish]
    }

    /// The Android phone reported itself on the access point (WifiConnectStatus 0).
    pub fn aa_joined(&mut self, now: Instant, sid: u64, stations: &[(Addr, u64)]) -> Vec<Effect> {
        let Some(s) = self.car.as_mut().filter(|s| s.sid == sid) else { return vec![] };
        s.live = true;
        s.live_since = s.live_since.or(Some(now));
        s.misses = 0;
        let (phone, leased) = (s.phone, s.lease.is_some());
        let mut fx = vec![Effect::Publish, Effect::Persist];
        if !leased {
            // Its Wi-Fi address until the lease names it: the station that joined last (another may be on, away).
            if let Some(w) = newest(stations, &self.away) {
                if self.reg.set_wifi(&phone, w) {
                    self.confirmed.retain(|c| *c != phone); // a guess now, until a lease names it
                    fx.push(Effect::Save);
                }
            }
        }
        fx.extend(self.started(phone, "the chosen phone's session started"));
        fx
    }

    /// The shim asks whether the phone at a Wi-Fi address (`mac`, from the ARP table; None when not found) may run
    /// Android Auto. Granted: the lease's id and the phone's Bluetooth address. The address a lease names is the
    /// phone's for certain (`confirmed`); one only guessed (the newest station) never refuses another phone.
    pub fn aa_lease(&mut self, now: Instant, mac: Option<Addr>) -> (Result<(u64, Addr), String>, Vec<Effect>) {
        self.lease_seen = true;
        if !self.power_on {
            return (Err("off the radio is off".into()), vec![]);
        }
        if self.policy == Policy::Quiet {
            return (Err("quiet Disconnect was chosen".into()), vec![]);
        }
        if let Some(m) = mac {
            if self.away.contains(&m) {
                return (Err(format!("away {} was switched away from", fmt_addr(&m))), vec![]);
            }
        }
        let owner_of = |b: &Broker, m: Addr| b.reg.phones.iter().find(|p| p.wifi == Some(m)).map(|p| p.addr);
        let phone = match self.car.clone() {
            Some(s) if s.kind == Kind::AndroidAuto => {
                if s.lease.is_some() {
                    return (Err("busy another Android Auto session runs".into()), vec![]);
                }
                let other = mac.and_then(|m| owner_of(self, m)).filter(|o| *o != s.phone && self.confirmed.contains(o));
                if let Some(other) = other {
                    return (Err(format!("other that Wi-Fi address is {}'s", fmt_addr(&other))), vec![]);
                }
                if mac.is_none() {
                    log(&format!("Android Auto from an address not in the ARP table: taken for {}, whose set-up runs", fmt_addr(&s.phone)));
                }
                s.phone
            }
            Some(s) => return (Err(format!("inuse {} uses the car", fmt_addr(&s.phone))), vec![]),
            None => {
                // No set-up running: a phone back on its own (after wcpd restarted, or its TCP reconnecting). Only a
                // phone whose Wi-Fi address is on record, or, with none on record, the phone the car is held for.
                let held = match &self.policy {
                    Policy::Hold(h) if mac.is_some() && self.wifi_of(&h.phone).is_none() => Some(h.phone),
                    _ => None,
                };
                let Some(phone) = mac.and_then(|m| owner_of(self, m)).or(held) else {
                    return (Err("unknown not a phone this car set up".into()), vec![]);
                };
                if let Some(why) = self.refusal(now, &phone) {
                    return (Err(format!("held {why}")), vec![]);
                }
                let sid = self.id();
                log(&format!("{} runs Android Auto without a set-up first", fmt_addr(&phone)));
                self.car = Some(Session { sid, phone, kind: Kind::AndroidAuto, link: false, live: false, lease: None, since: now, awaiting_airplay: None, misses: 0, live_since: None, token: None, asking: false });
                self.reg.touch(&phone);
                phone
            }
        };
        let id = self.id();
        let s = self.car.as_mut().unwrap();
        s.lease = Some(id);
        s.live = true;
        s.live_since = s.live_since.or(Some(now));
        let mut fx = vec![Effect::Publish, Effect::Persist, Effect::Save];
        if s.link {
            fx.push(Effect::ReleaseLinkLater(s.sid, AA_SETUP_RELEASE_AFTER));
        }
        if let Some(m) = mac {
            self.reg.set_wifi(&phone, m);
            if !self.confirmed.contains(&phone) {
                self.confirmed.push(phone);
            }
        }
        fx.extend(self.started(phone, "its Android Auto session started"));
        (Ok((id, phone)), fx)
    }

    /// The shim refused the phone at `mac` for a reason of its own (a session runs, no bring-up, Android Auto over
    /// Wi-Fi off): that phone's set-up is over, with no keep, and its nudges back off.
    pub fn aa_refused(&mut self, now: Instant, mac: Option<Addr>, why: &str) -> Vec<Effect> {
        let Some(s) = self.car.clone().filter(|s| s.kind == Kind::AndroidAuto && s.lease.is_none()) else {
            log(&format!("the shim refused {} ({why}); no Android Auto set-up of ours", mac.map(|m| fmt_addr(&m)).unwrap_or("?".into())));
            return vec![];
        };
        if mac.is_some_and(|m| self.wifi_of(&s.phone).is_some_and(|w| w != m)) {
            log(&format!("the shim refused {} ({why}), not {}'s address", fmt_addr(&mac.unwrap()), fmt_addr(&s.phone)));
            return vec![];
        }
        log(&format!("the shim refused {} ({why}): its set-up is over", fmt_addr(&s.phone)));
        self.car = None;
        let r = self.reach(s.phone);
        r.nudges += 1;
        r.next_try = Some(now + backoff(r.nudges));
        let mut fx = vec![Effect::Publish, Effect::Persist, Effect::Wake];
        if s.link {
            fx.push(Effect::CloseAaSetup(s.sid));
        }
        fx
    }

    /// The shim's lease closed: its Android Auto session is over.
    pub fn aa_lease_ended(&mut self, now: Instant, id: u64) -> Vec<Effect> {
        let Some(s) = self.car.as_ref().filter(|s| s.lease == Some(id)).cloned() else { return vec![] };
        self.car = None;
        let mut fx = Vec::new();
        if s.link {
            fx.push(Effect::CloseAaSetup(s.sid));
        }
        fx.extend(self.ended_by_itself(now, &s, "the Android Auto session ended"));
        fx
    }

    /// The Wi-Fi address to look for on the access point, when the Android Auto session has no lease (an older shim):
    /// its end is then taken from the phone leaving the access point.
    pub fn aa_poll_wanted(&self) -> Option<Option<Addr>> {
        let s = self.car.as_ref()?;
        (s.kind == Kind::AndroidAuto && s.live && s.lease.is_none() && !s.link).then(|| self.wifi_of(&s.phone))
    }

    /// The fallback's poll: is the phone on the access point? Two misses in a row end the session.
    pub fn aa_poll(&mut self, now: Instant, present: bool) -> Vec<Effect> {
        let Some(s) = self.car.as_mut().filter(|s| s.kind == Kind::AndroidAuto && s.live && s.lease.is_none() && !s.link) else { return vec![] };
        if present {
            s.misses = 0;
            return vec![];
        }
        s.misses += 1;
        if s.misses < 2 {
            return vec![];
        }
        let s = self.car.take().unwrap();
        self.ended_by_itself(now, &s, "off the access point")
    }

    // ---- the screen ---------------------------------------------------------------------------------------------

    /// Hand the car to `phone` (the screen's `select`).
    pub fn select(&mut self, now: Instant, phone: Addr) -> (Result<(), String>, Vec<Effect>) {
        self.choose(now, phone, Why::Chosen)
    }

    fn choose(&mut self, now: Instant, phone: Addr, why: Why) -> (Result<(), String>, Vec<Effect>) {
        if self.reg.get(&phone).is_none() {
            return (Err("unknown phone".into()), vec![]);
        }
        self.failed = None;
        let mut fx = vec![Effect::Publish, Effect::Persist, Effect::Wake];
        if self.policy == Policy::Quiet {
            log("quiet ended: a phone was chosen");
            self.policy = Policy::Open;
        }
        // The chosen phone counts again (choosing a phone twice once left it out, car 2026-12-12).
        self.back(&phone);
        self.short_sessions = 0; // the user's choice: its keeps start afresh
        match self.car.as_ref().filter(|s| s.phone == phone) {
            Some(s) if s.live => return (Ok(()), fx),
            // Stuck connecting: tapping it again starts again.
            Some(_) => fx.extend(self.end_by_screen(false, "chosen again while connecting: starting again")),
            None => {}
        }
        let timeout = if why == Why::Paired { PAIRED_TIMEOUT } else { CHOSEN_TIMEOUT };
        self.chosen = Some(Chosen { addr: phone, at: now, timeout, answered: false, android: false });
        fx.extend(self.end_by_screen(true, "another phone was chosen"));
        log(&format!("switching to {} ({})", self.label(&phone), fmt_addr(&phone)));
        self.reg.touch(&phone);
        fx.push(Effect::Save);
        self.policy = Policy::Hold(Hold { phone, until: Some(now + HOLD), why, long_paged: false, probed: false });
        self.reach(phone).next_try = Some(now);
        (Ok(()), fx)
    }

    /// End the session in use and keep quiet: no phone is tried or let in until one is chosen.
    pub fn disconnect(&mut self, _now: Instant) -> Vec<Effect> {
        self.chosen = None;
        self.failed = None;
        let mut fx = self.end_by_screen(true, "Disconnect");
        self.policy = Policy::Quiet;
        log("disconnected on the screen: no phone is tried until one is chosen");
        fx.extend([Effect::Publish, Effect::Persist]);
        fx
    }

    /// Remove `phone` from the car: its session ends, its pairing and record go; with no phone left the pairing window
    /// opens.
    pub fn forget(&mut self, now: Instant, phone: Addr) -> (Result<(), String>, Vec<Effect>) {
        if self.reg.get(&phone).is_none() {
            return (Err("unknown phone".into()), vec![]);
        }
        log(&format!("forgetting {} ({})", self.label(&phone), fmt_addr(&phone)));
        let mut fx = Vec::new();
        if self.car.as_ref().is_some_and(|s| s.phone == phone) {
            fx.extend(self.end_by_screen(false, "the phone was forgotten"));
        }
        if self.held() == Some(phone) {
            log(&format!("hold for {} ended: the phone was forgotten", fmt_addr(&phone)));
            self.policy = Policy::Open;
        }
        self.back(&phone);
        if self.chosen.as_ref().is_some_and(|c| c.addr == phone) {
            self.chosen = None;
        }
        if self.failed.is_some_and(|(a, _)| a == phone) {
            self.failed = None;
        }
        if self.new_phone.as_ref().is_some_and(|p| p.addr == phone) {
            self.new_phone = None;
        }
        if self.reach.remove(&phone).is_some_and(|r| r.calls_in) {
            fx.push(Effect::SaveCallsIn);
        }
        self.reg.remove(&phone);
        fx.extend([Effect::Unpair(phone), Effect::RenewWifi, Effect::Save, Effect::Publish, Effect::Persist, Effect::Wake]);
        if self.reg.phones.is_empty() {
            fx.extend(self.pair(now));
        }
        (Ok(()), fx)
    }

    /// Open the pairing window: the car is visible and accepts new pairings for its length. A phone paired in it
    /// takes the car.
    pub fn pair(&mut self, now: Instant) -> Vec<Effect> {
        self.window = Some(now + self.cfg.window);
        self.new_phone = None;
        log(&format!("pairing window open for {} s", self.cfg.window.as_secs()));
        vec![Effect::PairingOpen(true), Effect::Publish]
    }

    /// Close the pairing window now (Cancel, or the screen left). With no phone known the car stays open to pairing.
    pub fn pair_stop(&mut self, now: Instant) -> Vec<Effect> {
        let mut fx = vec![Effect::Publish];
        if self.window.take().is_some() {
            log("pairing window closed");
            fx.push(Effect::PairingOpen(self.pairing_open(now)));
        }
        fx
    }

    /// A new pairing (link key) was stored. A phone paired while the window is open takes the car at once: the
    /// session in use ends without a question (the Pair screen's one switch that does not ask).
    pub fn paired(&mut self, now: Instant, addr: Addr) -> Vec<Effect> {
        let was_open = self.pairing_open(now);
        let dropped = self.reg.add(&addr);
        self.reach.entry(addr).or_insert(Reach { next_try: Some(now), ..Reach::default() });
        match self.new_phone.as_mut().filter(|p| p.addr == addr) {
            Some(p) => p.paired = true,
            None => self.new_phone = Some(NewPhone { addr, code: None, name: String::new(), paired: true, at: now }),
        }
        let mut fx = vec![Effect::Save, Effect::Publish, Effect::ResolveName(addr)];
        if let Some(d) = dropped {
            // The ninth phone: the least recently used one goes, its pairing with it.
            log(&format!("{} forgotten to make room for a new phone", fmt_addr(&d)));
            self.reach.remove(&d);
            fx.push(Effect::Unpair(d));
        }
        if self.window.is_some_and(|w| now < w) {
            log(&format!("{} paired in the pairing window: it takes the car", fmt_addr(&addr)));
            fx.extend(self.choose(now, addr, Why::Paired).1);
        } else if was_open && !self.pairing_open(now) {
            // The first phone: from now on, new pairings only from the pairing window.
            fx.push(Effect::PairingOpen(false));
        }
        fx
    }

    /// A new link key from the kernel is kept only for a phone the car knows, or while new pairings are open.
    pub fn accepts_key(&self, now: Instant, addr: &Addr) -> bool {
        self.reg.get(addr).is_some() || self.pairing_open(now)
    }

    /// The pairing agent saw a phone start pairing, with the code it shows.
    pub fn pairing_seen(&mut self, now: Instant, addr: Addr, code: Option<u32>) -> Vec<Effect> {
        self.new_phone = Some(NewPhone { addr, code, name: String::new(), paired: false, at: now });
        vec![Effect::Publish, Effect::ResolveNewPhoneName(addr)]
    }

    pub fn named(&mut self, addr: Addr, name: &str) -> Vec<Effect> {
        if self.reg.set_name(&addr, name) {
            log(&format!("{} is \"{}\"", fmt_addr(&addr), self.label(&addr)));
            return vec![Effect::Save, Effect::Publish];
        }
        vec![]
    }

    pub fn new_phone_named(&mut self, addr: Addr, name: String) -> Vec<Effect> {
        match self.new_phone.as_mut().filter(|p| p.addr == addr) {
            Some(p) => {
                p.name = name;
                vec![Effect::Publish]
            }
            None => vec![],
        }
    }

    // ---- time, power, Bluetooth ---------------------------------------------------------------------------------

    pub fn bluetooth_ready(&mut self, now: Instant) -> Vec<Effect> {
        self.bt_ready = true;
        vec![Effect::Publish, Effect::PairingOpen(self.pairing_open(now))]
    }

    /// The radio's power (the CarPlay hook's `event power`, and /tmp/run/wcp/power): nothing is paged or let in while
    /// it is off. Going off pauses a keep (its time starts when the radio is on again) and ends a session still
    /// setting up; off for QUIET_ENDS_AFTER_OFF ends Disconnect's quiet (tick).
    pub fn power(&mut self, now: Instant, on: bool) -> Vec<Effect> {
        if on == self.power_on {
            return vec![];
        }
        self.power_on = on;
        log(if on { "radio on" } else { "radio off: no phone is tried or let in until it is on again" });
        if on {
            self.off_since = None;
            if let Policy::Hold(h) = &mut self.policy {
                if h.until.is_none() {
                    h.until = Some(now + KEEP);
                    log(&format!("{} keeps the car for {} s from now", fmt_addr(&h.phone), KEEP.as_secs()));
                }
                let p = h.phone;
                self.reach(p).next_try = Some(now);
            }
            return vec![Effect::Persist, Effect::Wake];
        }
        self.off_since = Some(now);
        let mut fx = vec![Effect::Persist];
        if let Policy::Hold(h) = &mut self.policy {
            if h.why == Why::Kept && h.until.is_some() {
                h.until = None;
                log(&format!("{} keeps the car from when the radio is on again", fmt_addr(&h.phone)));
            }
        }
        if let Some(s) = self.car.clone().filter(|s| !s.live) {
            log(&format!("{}: its set-up ended, the radio went off", fmt_addr(&s.phone)));
            self.car = None;
            fx.extend([Effect::Publish, Effect::Wake]);
            if s.link {
                fx.push(if s.kind == Kind::CarPlay { Effect::StopIap2(s.sid) } else { Effect::CloseAaSetup(s.sid) });
            }
            if s.kind == Kind::CarPlay {
                fx.push(Effect::StopCarplay(s.token));
            }
        }
        fx
    }

    /// Every second: holds, reports, the pairing window and the sessions' time limits.
    pub fn tick(&mut self, now: Instant) -> Vec<Effect> {
        let mut fx = Vec::new();
        if self.off_since.is_some_and(|t| now.duration_since(t) >= QUIET_ENDS_AFTER_OFF) && (self.policy == Policy::Quiet || !self.away.is_empty()) {
            log("the radio was switched off: Disconnect's quiet and the phones switched away from are over");
            if self.policy == Policy::Quiet {
                self.policy = Policy::Open;
            }
            self.away.clear();
            fx.extend([Effect::Publish, Effect::Persist]);
        }
        if let Policy::Hold(h) = &self.policy {
            if h.until.is_some_and(|u| now >= u) {
                log(&format!("hold for {} ended: time is up", fmt_addr(&h.phone)));
                self.policy = Policy::Open;
                fx.extend([Effect::Publish, Effect::Persist, Effect::Wake]);
            }
        }
        if let Some(c) = self.chosen.clone() {
            if self.car.as_ref().is_some_and(|s| s.phone == c.addr && s.live) {
                self.chosen = None;
            } else if now.duration_since(c.at) >= c.timeout {
                self.chosen = None;
                let android = c.android || self.reg.kind(&c.addr) == Kind::AndroidAuto;
                fx.extend(self.report(c.addr, if c.answered && android { "nosetup" } else { "noanswer" }));
            }
        }
        if self.window.is_some_and(|w| now >= w) {
            self.window = None;
            log("pairing window closed: time is up");
            fx.extend([Effect::Publish, Effect::PairingOpen(self.pairing_open(now))]);
        }
        if self.new_phone.as_ref().is_some_and(|p| now.duration_since(p.at) >= NEW_PHONE_SHOWN) {
            self.new_phone = None;
            fx.push(Effect::Publish);
        }
        if let Some((sid, since)) = self.airplay {
            if self.car.as_ref().map(|s| s.sid) != Some(sid) && now.duration_since(since) >= AIRPLAY_STALE {
                log("no end heard for a stopped AirPlay session: taken as over");
                self.airplay = None;
                fx.push(Effect::Wake);
            }
        }
        if let Some(s) = self.car.clone() {
            let over = match s.kind {
                Kind::CarPlay if s.awaiting_airplay.is_some_and(|t| now.duration_since(t) >= AIRPLAY_WAIT) => Some("it did not start AirPlay"),
                Kind::CarPlay if s.link && !s.live && now.duration_since(s.since) >= IAP2_LIMIT => Some("no CarPlay session after its Bluetooth set-up"),
                Kind::AndroidAuto if s.link && !s.live && now.duration_since(s.since) >= AA_SETUP_LIMIT => Some("its Android Auto set-up did not finish"),
                Kind::AndroidAuto if self.lease_seen && s.live && s.lease.is_none()
                    && s.live_since.is_some_and(|t| now.duration_since(t) >= AA_LEASE_WAIT) => Some("on the access point, but no Android Auto session came"),
                _ => None,
            };
            if let Some(why) = over {
                log(&format!("{}: {why}", fmt_addr(&s.phone)));
                self.car = None;
                fx.extend([Effect::Publish, Effect::Persist, Effect::Wake]);
                if s.link {
                    fx.push(if s.kind == Kind::CarPlay { Effect::StopIap2(s.sid) } else { Effect::CloseAaSetup(s.sid) });
                }
                if s.kind == Kind::CarPlay {
                    fx.push(Effect::StopCarplay(s.token));
                }
            }
        }
        fx
    }

    fn report(&mut self, addr: Addr, why: &'static str) -> Vec<Effect> {
        log(&format!("{} chosen but not connected: {why}", fmt_addr(&addr)));
        self.failed = Some((addr, why));
        vec![Effect::Publish]
    }

    /// A chosen phone that did not answer is reported at once.
    fn attempt(&mut self, addr: Addr, answered: bool, android: bool) -> Vec<Effect> {
        let Some(c) = self.chosen.as_mut().filter(|c| c.addr == addr) else { return vec![] };
        c.android |= android;
        if answered {
            c.answered = true;
            return vec![];
        }
        if c.answered {
            return vec![];
        }
        self.chosen = None;
        self.report(addr, "noanswer")
    }

    // ---- reaching the phones ------------------------------------------------------------------------------------

    fn is_android(&self, a: &Addr) -> bool {
        self.reach.get(a).is_some_and(|r| r.android) || self.reg.kind(a) == Kind::AndroidAuto
    }

    /// What `plan` waits on. Whenever a step changes it, the reconnect loop is woken (Hub::step), so a wait taken
    /// while the car was busy never outlasts the reason for it.
    pub fn plan_inputs(&self) -> (bool, bool, bool, bool, bool, Option<Addr>, bool) {
        (self.bt_ready, self.power_on, self.car.is_some(), self.airplay.is_some(), self.policy == Policy::Quiet,
            self.held(), self.window.is_some())
    }

    /// The reconnect loop's next step. `links_busy`: a link of an ended session is still closing.
    ///
    /// - A held phone is tried whatever else is going on (a phone just paired in the window needs its page and its
    ///   nudge while the window is still open).
    /// - A phone that only calls in gets one page per hold (a chosen one a long page), then the car listens for it;
    ///   with the car free, one page every CALLS_IN_PROBE, so a wrong mark heals.
    /// - Background pages wait while the pairing window is open: phones pairing need the dongle listening.
    pub fn plan(&mut self, now: Instant, links_busy: bool) -> Action {
        let wait = Action::Wait;
        if !self.bt_ready || !self.power_on {
            return wait(Duration::from_secs(2));
        }
        if self.car.is_some() || self.airplay.is_some() || self.policy == Policy::Quiet {
            return wait(Duration::from_secs(15));
        }
        if links_busy {
            return wait(Duration::from_secs(1));
        }
        if let Some(t) = self.last_action {
            if now < t + GAP {
                return wait(t + GAP - now);
            }
        }
        let due = |r: Option<&Reach>| r.and_then(|r| r.next_try).map_or(true, |t| t <= now);
        let window = self.window.is_some_and(|w| now < w);
        let target = match &self.policy {
            Policy::Hold(h) => {
                let r = self.reach.get(&h.phone);
                let calls_in = r.is_some_and(|r| r.calls_in) && !self.is_android(&h.phone);
                let skip = calls_in && if h.why == Why::Kept { h.probed } else { h.long_paged };
                (!skip && due(r)).then_some((h.phone, true))
            }
            _ if window => None,
            _ => self.reg.by_recent().iter().map(|p| p.addr).find(|a| {
                let r = self.reach.get(a);
                due(r) && !(self.is_android(a) && r.is_some_and(|r| r.nudges >= MAX_BACKGROUND_NUDGES))
            }).map(|a| (a, false)),
        };
        let Some((phone, held)) = target else {
            if window {
                return wait(Duration::from_secs(1));
            }
            let next = self.reach.values().filter_map(|r| r.next_try).filter(|t| *t > now).min();
            return wait(next.map(|t| t - now).unwrap_or(Duration::from_secs(30)).min(Duration::from_secs(30)));
        };
        self.last_action = Some(now);
        let calls_in = self.reach.get(&phone).is_some_and(|r| r.calls_in);
        let retry = if calls_in { CALLS_IN_PROBE } else if held { HELD_RETRY } else { backoff(1) };
        self.reach(phone).next_try = Some(now + retry);
        if self.cfg.android && self.is_android(&phone) {
            return Action::Nudge { phone, chosen: held };
        }
        let mut timeout = PAGE_NORMAL;
        if let Policy::Hold(h) = &mut self.policy {
            if held {
                h.probed = true;
                if h.why != Why::Kept && !h.long_paged {
                    h.long_paged = true;
                    timeout = PAGE_LONG;
                }
            }
        }
        Action::Page { phone, timeout }
    }

    /// How a page went.
    pub fn paged(&mut self, now: Instant, phone: Addr, result: Paged) -> Vec<Effect> {
        self.last_action = Some(now);
        let held = self.held() == Some(phone);
        let kind = self.reg.kind(&phone);
        let android_on = self.cfg.android;
        let mut fx = Vec::new();
        let r = self.reach(phone);
        match result {
            Paged::Opened => {
                r.timeouts = 0;
                r.fails = 0;
                if r.calls_in {
                    r.calls_in = false;
                    log(&format!("{} answered a page: paged again from now on", fmt_addr(&phone)));
                    fx.push(Effect::SaveCallsIn);
                }
            }
            Paged::NoAnswer => {
                r.timeouts += 1;
                r.last_no_answer = Some(now);
                r.next_try = Some(now + if r.calls_in { CALLS_IN_PROBE } else if held { HELD_RETRY } else { backoff(r.timeouts) });
            }
            // One empty answer must not make an iPhone an Android phone for the whole run; nor, with Android Auto off,
            // may an Android phone be paged every 30 s for ever.
            Paged::NoIap2 if kind == Kind::CarPlay || !android_on => {
                log(&format!("{}: no iAP2 service in its answer this time", fmt_addr(&phone)));
                r.fails += 1;
                r.next_try = Some(now + if held { HELD_RETRY } else { backoff(r.fails) });
            }
            Paged::NoIap2 => {
                log(&format!("{} has no iAP2 service: an Android phone", fmt_addr(&phone)));
                r.android = true;
                r.fails = 0;
                r.next_try = Some(now);
            }
            Paged::Failed => {
                r.fails += 1;
                r.next_try = Some(now + if held { HELD_RETRY } else { backoff(r.fails) });
            }
        }
        let answered = result != Paged::NoAnswer && result != Paged::Failed;
        fx.extend(self.attempt(phone, answered, result == Paged::NoIap2 && android_on && kind != Kind::CarPlay));
        fx
    }

    /// How a nudge went: `reached` the phone's headset gateway opened; `came` its set-up arrived in time.
    pub fn nudged(&mut self, now: Instant, phone: Addr, reached: bool, came: bool) -> Vec<Effect> {
        self.last_action = Some(now);
        let held = self.held() == Some(phone);
        let r = self.reach(phone);
        if came {
            r.nudges = 0;
        } else {
            if !held {
                r.nudges += 1;
            }
            r.next_try = Some(now + if held { HELD_RETRY } else { backoff(r.nudges) });
        }
        self.attempt(phone, reached, true)
    }

    // ---- what others read ---------------------------------------------------------------------------------------

    /// ui-state (src/wcp/fixtures/README.md). `mono`: CLOCK_MONOTONIC's seconds at `now`.
    pub fn render(&self, now: Instant, mono: u64) -> String {
        let state = match &self.car {
            None => State::Idle,
            Some(s) if s.live => State::Connected,
            Some(_) => State::Connecting,
        };
        let current = self.car.as_ref().map(|s| s.phone);
        let visible_until = self.window.and_then(|w| w.checked_duration_since(now)).map(|left| mono + left.as_secs());
        let np = self.new_phone.as_ref().filter(|p| now.duration_since(p.at) < NEW_PHONE_SHOWN);
        let np_name = np.map(|p| if p.name.is_empty() && self.reg.get(&p.addr).is_some() { self.label(&p.addr) } else { p.name.clone() });
        let pairing = np.map(|p| (p.addr, p.code, np_name.as_deref().unwrap_or(""), p.paired));
        let extra = Extra {
            btname: &self.cfg.btname,
            visible_until,
            pairing,
            failed: self.failed,
            quiet: self.policy == Policy::Quiet,
            starting: !self.bt_ready,
            held: self.held(),
            confirm: self.car.as_ref().filter(|s| s.asking && !s.live).map(|s| s.phone),
        };
        ui_state_v1(&self.reg, state, current, &extra)
    }

    /// The state a restarted wcpd takes back (/tmp/run/wcp/broker, in RAM: until the radio restarts).
    pub fn snapshot(&self, now: Instant, mono: u64) -> String {
        let mut s = String::new();
        match &self.policy {
            Policy::Open => s += "policy=open\n",
            Policy::Quiet => s += "policy=quiet\n",
            Policy::Hold(h) => {
                let until = h.until.map(|u| (mono + u.saturating_duration_since(now).as_secs()).to_string()).unwrap_or_else(|| "paused".into());
                let why = match h.why { Why::Chosen => "chosen", Why::Paired => "paired", Why::Kept => "kept" };
                s += &format!("policy=hold {} {until} {why}\n", fmt_addr(&h.phone));
            }
        }
        if !self.away.is_empty() {
            s += &format!("away={}\n", self.away.iter().map(fmt_addr).collect::<Vec<_>>().join(" "));
        }
        if let Some(c) = &self.car {
            s += &format!("car={} {}\n", fmt_addr(&c.phone), c.kind.token());
        }
        s
    }

    /// Take back a snapshot: wcpd was restarted while the radio ran (a crash, or the control socket's timeout). The
    /// policy and the phones switched away from come back. The phone that had the car comes back first: the CarPlay
    /// hook ended its CarPlay session when wcpd went, so a CarPlay phone keeps the car as after any session that ended
    /// by itself; an Android phone's session may still run, so the car waits RESTART_HOLD for the shim to register it
    /// again, and nudges the phone only after RESTART_NUDGE_DELAY.
    pub fn restore(&mut self, text: &str, now: Instant, mono: u64) {
        let mut car = None;
        for l in text.lines() {
            let Some((k, v)) = l.split_once('=') else { continue };
            let w: Vec<&str> = v.split_whitespace().collect();
            match (k, w.as_slice()) {
                ("policy", ["quiet"]) => self.policy = Policy::Quiet,
                ("policy", ["hold", a, until, why]) => {
                    let Some(phone) = crate::phones::parse_addr(a).filter(|p| self.reg.get(p).is_some()) else { continue };
                    let until = match *until {
                        "paused" => None,
                        t => match t.parse::<u64>() {
                            Ok(t) if t > mono => Some(now + Duration::from_secs(t - mono)),
                            _ => continue,
                        },
                    };
                    let why = match *why { "paired" => Why::Paired, "kept" => Why::Kept, _ => Why::Chosen };
                    self.policy = Policy::Hold(Hold { phone, until, why, long_paged: true, probed: true });
                }
                ("away", addrs) => {
                    for a in addrs.iter().filter_map(|a| crate::phones::parse_addr(a)) {
                        if !self.away.contains(&a) {
                            self.away.push(a);
                        }
                    }
                }
                ("car", [a, k]) => car = crate::phones::parse_addr(a).filter(|p| self.reg.get(p).is_some()).map(|a| (a, Kind::parse(k))),
                _ => {}
            }
        }
        if !text.is_empty() {
            log(&format!("taken back: {}", text.trim().replace('\n', "; ")));
        }
        let Some((phone, kind)) = car else { return };
        if self.policy != Policy::Open && self.held() != Some(phone) {
            return;
        }
        let (until, nudge_at) = if kind == Kind::AndroidAuto { (RESTART_HOLD, now + RESTART_NUDGE_DELAY) } else { (KEEP, now) };
        log(&format!("{} had the car when wcpd stopped: it keeps it for {} s", fmt_addr(&phone), until.as_secs()));
        self.policy = Policy::Hold(Hold { phone, until: Some(now + until), why: Why::Kept, long_paged: true, probed: false });
        self.reach(phone).next_try = Some(nudge_at);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::phones::Phone;

    // Made-up addresses (kernel order, as everywhere in wcpd).
    const A: Addr = [0x01, 0x00, 0x00, 0x00, 0x0a, 0x02]; // an iPhone that answers pages
    const M: Addr = [0x02, 0x00, 0x00, 0x00, 0x0a, 0x02]; // an iPhone that only calls in
    const P: Addr = [0x03, 0x00, 0x00, 0x00, 0x0a, 0x02]; // an Android phone
    const WA: Addr = [0x11, 0x00, 0x00, 0x00, 0x0b, 0x02];
    const WM: Addr = [0x12, 0x00, 0x00, 0x00, 0x0b, 0x02];
    const WP: Addr = [0x13, 0x00, 0x00, 0x00, 0x0b, 0x02];

    fn broker(t: Instant) -> Broker {
        let mut reg = Registry::default();
        for (i, (a, k, n)) in [(P, Kind::AndroidAuto, "Pixel"), (M, Kind::CarPlay, "Second iPhone"), (A, Kind::CarPlay, "First iPhone")].iter().enumerate() {
            reg.phones.push(Phone { addr: *a, order: i as u64 + 1, wifi: None, name: n.to_string(), kind: *k });
        }
        let mut b = Broker::new(reg, Settings { btname: "RCD330 AIR".into(), window: Duration::from_secs(300), android: true, pair_at_start: false }, &[], t);
        b.bluetooth_ready(t);
        b
    }
    fn s(n: u64) -> Duration {
        Duration::from_secs(n)
    }
    fn st(w: Addr) -> Vec<(Addr, u64)> {
        vec![(w, 1)]
    }
    /// A CarPlay session from the iPhone's link to AirPlay; returns its id.
    fn carplay(b: &mut Broker, t: Instant, phone: Addr, wifi: Addr) -> u64 {
        let sid = b.link_in(t, phone, Link::Iap2, true).0.unwrap();
        b.reg.set_wifi(&phone, wifi);
        b.airplay(t + s(5), true, None);
        b.link_closed(t + s(13), sid, true);
        sid
    }

    #[test]
    fn one_phone_at_a_time_and_the_claim_is_atomic() {
        let t = Instant::now();
        let mut b = broker(t);
        assert!(b.link_in(t, A, Link::Iap2, true).0.is_ok());
        let (r, fx) = b.link_in(t, P, Link::AaSetup, true);
        assert!(r.unwrap_err().contains("another phone is in use"));
        assert!(fx.is_empty());
        assert_eq!(b.car.as_ref().unwrap().phone, A);
    }

    /// Car, 2026-12-12: an iPhone's session ended as the engine started (the radio's brief standby), the iPhone did
    /// not answer the car's call, and the other iPhone took the car 20 s later.
    #[test]
    fn a_session_that_ends_by_itself_keeps_the_car_for_its_phone() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, M, WM);
        let fx = b.airplay(t + s(100), false, None);
        assert!(fx.contains(&Effect::StopCarplay(None)));
        assert_eq!(b.held(), Some(M));
        assert!(b.link_in(t + s(110), A, Link::Iap2, true).0.is_err(), "the other iPhone waits");
        assert!(b.link_in(t + s(118), M, Link::Iap2, true).0.is_ok(), "the kept phone gets in when it calls");
    }

    #[test]
    fn the_keep_runs_out() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, M, WM);
        b.airplay(t + s(100), false, None);
        b.tick(t + s(100) + KEEP);
        assert_eq!(b.policy, Policy::Open);
        assert!(b.link_in(t + s(161), A, Link::Iap2, true).0.is_ok());
    }

    /// Car, 2026-12-12: the ignition went off, and 14 s later the car started a new CarPlay session on the dark radio.
    #[test]
    fn nothing_while_the_radio_is_off_and_the_keep_waits_for_it() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        b.power(t + s(50), false);
        b.airplay(t + s(51), false, None);
        assert_eq!(b.policy, Policy::Hold(Hold { phone: A, until: None, why: Why::Kept, long_paged: false, probed: false }));
        assert!(b.link_in(t + s(65), A, Link::Iap2, true).0.unwrap_err().contains("radio is off"));
        assert_eq!(b.plan(t + s(65), false), Action::Wait(s(2)));
        b.tick(t + s(500));
        assert_eq!(b.held(), Some(A), "no time passes for the keep while the radio is off");
        b.power(t + s(600), true);
        assert!(matches!(b.plan(t + s(600), false), Action::Page { phone: A, .. }));
        b.tick(t + s(600) + KEEP);
        assert_eq!(b.policy, Policy::Open);
    }

    /// A switch: the old session leaves at once, its late events are ignored, and its phone is left out of the count.
    #[test]
    fn a_switch_ignores_the_old_sessions_late_events() {
        let t = Instant::now();
        let mut b = broker(t);
        let old = carplay(&mut b, t, A, WA);
        let (r, fx) = b.select(t + s(60), M);
        assert!(r.is_ok());
        assert!(fx.contains(&Effect::StopCarplay(None)));
        assert_eq!(b.away, vec![WA]);
        assert!(b.car.is_none());
        // The chosen phone calls in while the old session is still ending: it gets in (it waited 30 s in a car test before this).
        let new = b.link_in(t + s(61), M, Link::Iap2, true).0.unwrap();
        // The old session's end arrives late: it must not end the new one, or stop CarPlay again (it only wakes the
        // reconnect loop: the car's AirPlay is free).
        assert_eq!(b.airplay(t + s(62), false, None), vec![Effect::Wake]);
        assert!(b.airplay.is_none());
        assert!(b.link_closed(t + s(62), old, true).is_empty());
        assert_eq!(b.car.as_ref().unwrap().sid, new);
        assert!(b.release_due(old).is_empty());
        // The old phone calling in is refused, and it is on the switched-away list.
        assert!(b.link_in(t + s(63), A, Link::Iap2, true).0.is_err());
        assert_eq!(b.away, vec![WA]);
    }

    #[test]
    fn a_screen_stop_gives_no_keep() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        b.disconnect(t + s(30));
        b.airplay(t + s(31), false, None);
        assert_eq!(b.policy, Policy::Quiet);
        assert!(b.link_in(t + s(40), A, Link::Iap2, true).0.is_err());
        assert!(b.link_in(t + s(40), M, Link::Iap2, true).0.is_err());
        assert_eq!(b.plan(t + s(40), false), Action::Wait(s(15)));
        assert!(b.select(t + s(50), M).0.is_ok());
        assert_eq!(b.held(), Some(M));
    }

    /// Car, 2026-12-12: the Pixel's session ended with an idle iPhone on the network; the iPhone must not take the car.
    #[test]
    fn an_android_session_that_ends_by_itself_keeps_the_car_and_nudges_its_phone() {
        let t = Instant::now();
        let mut b = broker(t);
        let sid = b.link_in(t, P, Link::AaSetup, false).0.unwrap();
        b.aa_joined(t + s(2), sid, &st(WP));
        let (lease, fx) = b.aa_lease(t + s(4), Some(WP));
        let (id, phone) = lease.unwrap();
        assert_eq!(phone, P);
        assert!(fx.contains(&Effect::Publish));
        b.link_closed(t + s(5), sid, false);
        assert!(b.render(t + s(6), 100).contains("state=connected"));
        b.aa_lease_ended(t + s(300), id);
        assert_eq!(b.held(), Some(P));
        assert_eq!(b.plan(t + s(300), false), Action::Nudge { phone: P, chosen: true });
        assert!(b.link_in(t + s(301), A, Link::Iap2, true).0.is_err());
    }

    #[test]
    fn the_lease_follows_the_broker() {
        let t = Instant::now();
        let mut b = broker(t);
        // No session and an unknown address: no.
        assert!(b.aa_lease(t, Some(WP)).0.unwrap_err().starts_with("unknown"));
        // After Disconnect: no, whoever it is.
        b.reg.set_wifi(&P, WP);
        b.disconnect(t);
        assert!(b.aa_lease(t, Some(WP)).0.unwrap_err().starts_with("quiet"));
        // During a CarPlay session: no.
        b.select(t, A);
        carplay(&mut b, t, A, WA);
        assert!(b.aa_lease(t + s(20), Some(WP)).0.unwrap_err().starts_with("inuse"));
        // A phone switched away from rejoins and reconnects its TCP first: refused, its Wi-Fi is away.
        b.select(t + s(30), P);
        b.airplay(t + s(31), false, None);
        let mut c = broker(t);
        c.reg.set_wifi(&P, WP);
        c.reg.set_wifi(&A, WA);
        let sid = c.link_in(t, P, Link::AaSetup, false).0.unwrap();
        c.aa_joined(t, sid, &st(WP));
        c.select(t + s(10), A);
        assert!(c.aa_lease(t + s(11), Some(WP)).0.unwrap_err().starts_with("away"));
    }

    #[test]
    fn the_screen_ends_an_android_auto_session_through_its_lease() {
        let t = Instant::now();
        let mut b = broker(t);
        let sid = b.link_in(t, P, Link::AaSetup, false).0.unwrap();
        let (id, _) = b.aa_lease(t + s(3), Some(WP)).0.unwrap();
        let fx = b.select(t + s(60), A).1;
        assert!(fx.contains(&Effect::EndLease(id, "another phone was chosen".into())));
        assert!(fx.contains(&Effect::CloseAaSetup(sid)));
        assert!(!fx.contains(&Effect::StopCarplay(None)));
        // The lease closing afterwards is not a session ending by itself: the hold stays the chosen phone's.
        b.aa_lease_ended(t + s(61), id);
        assert_eq!(b.held(), Some(A));
    }

    /// Seen in the car: the chosen iPhone never answered (68 pages out of 68), and connected only when it called the car.
    #[test]
    fn a_phone_that_only_calls_in_is_not_paged() {
        let t = Instant::now();
        let mut b = broker(t);
        b.select(t, M);
        assert_eq!(b.plan(t, false), Action::Page { phone: M, timeout: PAGE_LONG });
        b.paged(t + s(10), M, Paged::NoAnswer);
        assert_eq!(b.failed, Some((M, "noanswer")), "reported at once: the screen says to tap the car on the phone");
        assert_eq!(b.plan(t + s(12), false), Action::Wait(s(6)));
        assert_eq!(b.plan(t + s(18), false), Action::Page { phone: M, timeout: PAGE_NORMAL });
        b.paged(t + s(23), M, Paged::NoAnswer);
        let sid = b.link_in(t + s(30), M, Link::Iap2, true).0.unwrap();
        assert!(b.reach[&M].calls_in);
        // Later its session ends by itself: the car pages it once, then listens for it.
        b.airplay(t + s(35), true, None);
        b.link_closed(t + s(43), sid, true);
        b.airplay(t + s(200), false, None);
        assert_eq!(b.held(), Some(M));
        assert_eq!(b.plan(t + s(200), false), Action::Page { phone: M, timeout: PAGE_NORMAL });
        b.paged(t + s(205), M, Paged::NoAnswer);
        assert!(matches!(b.plan(t + s(207), false), Action::Wait(_)));
        assert!(matches!(b.plan(t + s(230), false), Action::Wait(_)));
        // In the background it is paged only every 10 minutes; the other phone is paged as usual.
        b.tick(t + s(261));
        assert!(matches!(b.plan(t + s(262), false), Action::Page { phone: A, .. }));
        // A page it does answer makes it a phone that is paged again.
        b.paged(t + s(263), M, Paged::Opened);
        assert!(!b.reach[&M].calls_in);
    }

    #[test]
    fn background_pages_are_few_and_spaced() {
        let t = Instant::now();
        let mut b = broker(t);
        // At the start, each phone once, the most recent first, 2 s apart (the Android phone is nudged).
        assert_eq!(b.plan(t, false), Action::Page { phone: A, timeout: PAGE_NORMAL });
        b.paged(t + s(5), A, Paged::NoAnswer);
        assert_eq!(b.plan(t + s(5), false), Action::Wait(s(2)), "2 s after a page ends, for phones calling in");
        assert_eq!(b.plan(t + s(7), false), Action::Page { phone: M, timeout: PAGE_NORMAL });
        b.paged(t + s(12), M, Paged::NoAnswer);
        assert_eq!(b.plan(t + s(14), false), Action::Nudge { phone: P, chosen: false });
        b.nudged(t + s(20), P, true, false);
        // Then nothing until the first back-off is over (30 s after its page).
        assert!(matches!(b.plan(t + s(22), false), Action::Wait(_)));
        assert_eq!(b.plan(t + s(35), false), Action::Page { phone: A, timeout: PAGE_NORMAL });
        // An idle phone on the access point no longer holds a nudge up (the car waits while a session runs anyway).
        let mut c = broker(t);
        c.reach.get_mut(&A).unwrap().next_try = Some(t + s(999));
        c.reach.get_mut(&M).unwrap().next_try = Some(t + s(999));
        assert_eq!(c.plan(t, false), Action::Nudge { phone: P, chosen: false });
    }

    #[test]
    fn one_empty_sdp_answer_does_not_make_an_iphone_android() {
        let t = Instant::now();
        let mut b = broker(t);
        b.paged(t, A, Paged::NoIap2);
        assert!(!b.is_android(&A));
        let mut reg_new = b.reg.clone();
        reg_new.add(&[9; 6]);
        b.reg = reg_new;
        b.paged(t, [9; 6], Paged::NoIap2);
        assert!(b.is_android(&[9; 6]), "a phone never used with no iAP2 service is an Android phone");
    }

    #[test]
    fn stuck_sessions_end() {
        let t = Instant::now();
        let mut b = broker(t);
        // An iPhone identified that never asks for CarPlay.
        let sid = b.link_in(t, A, Link::Iap2, false).0.unwrap();
        let fx = b.tick(t + IAP2_LIMIT);
        assert!(fx.contains(&Effect::StopIap2(sid)));
        assert!(b.car.is_none());
        // An iPhone sent the Wi-Fi details that never starts AirPlay.
        let sid = b.link_in(t + s(100), A, Link::Iap2, false).0.unwrap();
        b.link_closed(t + s(110), sid, true);
        assert!(b.car.is_some());
        assert!(b.tick(t + s(110) + AIRPLAY_WAIT).contains(&Effect::StopCarplay(None)));
        assert!(b.car.is_none());
        // An Android set-up that never gets the phone onto the access point.
        let sid = b.link_in(t + s(200), P, Link::AaSetup, false).0.unwrap();
        assert!(b.tick(t + s(200) + AA_SETUP_LIMIT).contains(&Effect::CloseAaSetup(sid)));
    }

    #[test]
    fn pairing_only_in_the_window_once_a_phone_is_known() {
        let t = Instant::now();
        let mut b = broker(t);
        assert!(!b.pairing_open(t));
        assert_eq!(b.pair(t), vec![Effect::PairingOpen(true), Effect::Publish]);
        assert!(b.pairing_open(t + s(299)));
        assert!(b.tick(t + s(300)).contains(&Effect::PairingOpen(false)));
        // The last phone forgotten: open again, for good.
        for a in [A, M, P] {
            b.forget(t + s(400), a);
        }
        assert!(b.pairing_open(t + s(10_000)));
        // The first phone paired outside a window closes it.
        b.window = None;
        assert!(b.paired(t + s(10_000), A).contains(&Effect::PairingOpen(false)));
    }

    #[test]
    fn a_phone_paired_in_the_window_takes_the_car() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        b.pair(t + s(30));
        let n: Addr = [7; 6];
        let fx = b.paired(t + s(60), n);
        assert!(fx.contains(&Effect::StopCarplay(None)));
        assert_eq!(b.held(), Some(n));
    }

    #[test]
    fn forget_lets_its_wifi_go_and_ends_its_hold() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        b.select(t + s(20), M);
        assert_eq!(b.away, vec![WA]);
        let fx = b.forget(t + s(30), A).1;
        assert!(fx.contains(&Effect::RenewWifi), "a new Wi-Fi password at the next start");
        assert!(b.away.is_empty());
        b.forget(t + s(31), M);
        assert_eq!(b.policy, Policy::Open);
    }

    #[test]
    fn a_restarted_wcpd_takes_its_state_back() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        b.select(t + s(20), M);
        let snap = b.snapshot(t + s(21), 1000);
        assert!(snap.contains("policy=hold 02:0A:00:00:00:02 1599 chosen"));
        let mut c = broker(t + s(30));
        c.restore(&snap, t + s(30), 1009);
        assert_eq!(c.held(), Some(M));
        assert_eq!(c.away, vec![WA]);
        // The phone that had the car before the restart keeps it: CarPlay for KEEP (the hook ended its session), Android
        // Auto for RESTART_HOLD, nudged only after RESTART_NUDGE_DELAY so the shim can register its session again.
        let mut d = broker(t);
        d.restore("policy=open\ncar=02:0A:00:00:00:01 cp\n", t, 0);
        assert_eq!(d.held(), Some(A));
        assert!(d.airplay(t, true, None).is_empty(), "AirPlay up with no session of ours is no session");
        assert!(d.car.is_none());
        let mut f = broker(t);
        f.restore("policy=open\ncar=02:0A:00:00:00:03 aa\n", t, 0);
        assert_eq!(f.held(), Some(P));
        assert!(matches!(f.plan(t + s(1), false), Action::Wait(_)));
        assert!(f.aa_lease(t + s(2), Some(WP)).0.is_ok(), "its lease registered again: no Wi-Fi on record, the held phone");
        assert!(f.link_in(t + s(3), A, Link::Iap2, true).0.is_err());
        // The keep paused by the radio's standby, taken back.
        let mut e = broker(t);
        e.restore("policy=hold 02:0A:00:00:00:01 paused kept\n", t, 0);
        assert_eq!(e.policy, Policy::Hold(Hold { phone: A, until: None, why: Why::Kept, long_paged: true, probed: true }));
        // wcpd started after a long standby, with the radio on: the keep counts from now, and runs out.
        e.power_on = false;
        e.power(t, true);
        e.tick(t + KEEP);
        assert_eq!(e.policy, Policy::Open);
    }

    /// H1: a device the car never paired gets nothing; while the pairing window is open, a phone whose link arrives
    /// before its key was reported is the one pairing now, and becomes a phone.
    #[test]
    fn an_unknown_phone_is_refused_outside_the_pairing_window() {
        let t = Instant::now();
        let mut b = broker(t);
        let x: Addr = [0x77; 6];
        assert!(b.link_in(t, x, Link::Iap2, true).0.unwrap_err().contains("not paired"));
        assert!(b.link_in(t, x, Link::AaSetup, true).0.unwrap_err().contains("not paired"));
        assert!(b.reg.get(&x).is_none());
        b.pair(t);
        assert!(b.link_in(t + s(1), x, Link::Iap2, true).0.is_ok());
        assert!(b.reg.get(&x).is_some());
        assert!(!b.accepts_key(t + s(400), &[0x78; 6]), "no key kept for an unknown phone outside the window");
        assert!(b.accepts_key(t + s(400), &x));
    }

    /// H2: a phone paired in the window is paged and nudged while the window is still open.
    #[test]
    fn a_phone_paired_in_the_window_is_reached_at_once() {
        let t = Instant::now();
        let mut b = broker(t);
        b.pair(t);
        assert_eq!(b.plan(t, false), Action::Wait(s(1)), "no background page while phones pair");
        let n: Addr = [0x55; 6];
        b.paired(t + s(20), n);
        assert_eq!(b.plan(t + s(20), false), Action::Page { phone: n, timeout: PAGE_LONG });
        b.paged(t + s(21), n, Paged::NoIap2);
        assert_eq!(b.plan(t + s(23), false), Action::Nudge { phone: n, chosen: true });
    }

    /// H3: the radio going off just before or just after the session's end: the keep waits for the radio either way,
    /// and a set-up under way when it goes off is ended.
    #[test]
    fn the_radio_going_off_pauses_the_keep_in_either_order() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        b.airplay(t + s(60), false, None);
        assert!(matches!(&b.policy, Policy::Hold(h) if h.until.is_some()));
        b.power(t + s(60), false);
        assert!(matches!(&b.policy, Policy::Hold(h) if h.until.is_none()), "paused when the power came second");
        assert_eq!(b.plan(t + s(61), false), Action::Wait(s(2)));
        let mut c = broker(t);
        c.link_in(t, M, Link::Iap2, true).0.unwrap();
        let fx = c.power(t + s(5), false);
        assert!(c.car.is_none() && fx.contains(&Effect::StopCarplay(None)), "a set-up under way ends");
    }

    /// H4: sessions that fail at once keep the car for their phone twice in a row, then any phone may come.
    #[test]
    fn a_session_that_fails_at_once_does_not_keep_the_car_for_ever() {
        let t = Instant::now();
        let mut b = broker(t);
        for i in 0..3u64 {
            let at = t + s(100 * i);
            b.policy = Policy::Open;
            let sid = b.link_in(at, A, Link::Iap2, true).0.unwrap();
            b.airplay(at + s(1), true, None);
            b.link_closed(at + s(2), sid, true);
            b.airplay(at + s(4), false, None);
            assert_eq!(b.held().is_some(), i < 2, "session {i}");
        }
        assert!(matches!(b.plan(t + s(300), false), Action::Page { .. }));
        // A lasting session, or the user's choice, starts the count again.
        b.select(t + s(400), A);
        assert_eq!(b.short_sessions, 0);
    }

    /// H5: a phone that was away (no page answered, then it connected an hour later) is not marked; one that calls
    /// the car seconds after a page it ignored is.
    #[test]
    fn a_phone_that_was_away_is_not_taken_for_one_that_never_answers() {
        let t = Instant::now();
        let mut b = broker(t);
        b.paged(t, A, Paged::NoAnswer);
        b.paged(t + s(40), A, Paged::NoAnswer);
        b.link_in(t + s(3600), A, Link::Iap2, true).0.unwrap();
        assert!(!b.reach[&A].calls_in);
        assert_eq!(b.reach[&A].timeouts, 0, "it connected: its count starts again");
    }

    /// D2: the radio off for a while ends Disconnect's quiet and the switched-away list; an engine start does not.
    #[test]
    fn the_radio_going_off_ends_the_quiet_but_an_engine_start_does_not() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        b.disconnect(t + s(20));
        b.power(t + s(30), false);
        b.power(t + s(30) + Duration::from_millis(600), true);
        b.tick(t + s(40));
        assert_eq!(b.policy, Policy::Quiet, "an engine start's dip");
        b.power(t + s(50), false);
        b.tick(t + s(54));
        assert_eq!(b.policy, Policy::Quiet);
        b.tick(t + s(55));
        assert_eq!(b.policy, Policy::Open);
        assert!(b.away.is_empty());
    }

    /// L1 and L12: no second iAP2 session inside a running one; tapping a phone stuck connecting starts it again.
    #[test]
    fn second_links_and_taps_on_a_stuck_phone() {
        let t = Instant::now();
        let mut b = broker(t);
        carplay(&mut b, t, A, WA);
        assert!(b.link_in(t + s(20), A, Link::Iap2, true).0.is_err());
        let mut c = broker(t);
        let sid = c.link_in(t, M, Link::Iap2, true).0.unwrap();
        let fx = c.select(t + s(30), M).1;
        assert!(fx.contains(&Effect::StopIap2(sid)) && c.car.is_none() && c.held() == Some(M));
    }

    /// The session token: AirPlay is credited only to the session whose start it was; a late start for a session
    /// already over is stopped by its number.
    #[test]
    fn airplay_is_credited_by_its_token() {
        let t = Instant::now();
        let mut b = broker(t);
        let old = b.link_in(t, A, Link::Iap2, true).0.unwrap();
        b.carplay_token(old, 4);
        b.select(t + s(5), M);
        assert_eq!(b.carplay_token(old, 4), vec![Effect::StopCarplay(Some(4))]);
        let new = b.link_in(t + s(6), M, Link::Iap2, true).0.unwrap();
        b.carplay_token(new, 5);
        assert_eq!(b.airplay(t + s(7), true, Some(4)), vec![Effect::StopCarplay(Some(4))], "the old one's AirPlay");
        assert!(b.car.as_ref().is_some_and(|s| !s.live));
        b.airplay(t + s(8), true, Some(5));
        assert!(b.car.as_ref().is_some_and(|s| s.live && s.phone == M));
        assert!(b.airplay(t + s(9), false, Some(4)).is_empty(), "the old one's end changes nothing");
        assert!(b.car.as_ref().is_some_and(|s| s.live));
        assert!(b.airplay.is_some(), "AirPlay stays with the session in use");
        // ... so the new one's end without a number is still heard.
        let fx = b.airplay(t + s(10), false, None);
        assert!(fx.contains(&Effect::StopCarplay(Some(5))) && b.car.is_none());
    }

    /// M4: the shim's own refusal ends the set-up; an Android phone joined with no lease ends after AA_LEASE_WAIT
    /// once a leasing shim has been seen.
    #[test]
    fn android_auto_refused_by_the_shim_or_never_leased() {
        let t = Instant::now();
        let mut b = broker(t);
        let sid = b.link_in(t, P, Link::AaSetup, false).0.unwrap();
        b.aa_joined(t + s(1), sid, &st(WP));
        let fx = b.aa_refused(t + s(2), Some(WP), "busy a session runs");
        assert!(b.car.is_none() && fx.contains(&Effect::CloseAaSetup(sid)) && b.held().is_none());
        b.lease_seen = true;
        let sid = b.link_in(t + s(100), P, Link::AaSetup, false).0.unwrap();
        b.aa_joined(t + s(101), sid, &st(WP));
        b.tick(t + s(140));
        assert!(b.car.is_some());
        b.tick(t + s(101) + AA_LEASE_WAIT);
        assert!(b.car.is_none());
    }

    /// An Android phone whose session the screen ends is sent off the Wi-Fi (switch, Disconnect, Forget); an
    /// iPhone is not.
    #[test]
    fn an_android_phone_switched_away_from_is_sent_off_the_wifi() {
        let t = Instant::now();
        let mut b = broker(t);
        let sid = b.link_in(t, P, Link::AaSetup, false).0.unwrap();
        b.aa_joined(t + s(1), sid, &st(WP));
        let (r, fx) = b.select(t + s(30), A);
        assert!(r.is_ok() && fx.contains(&Effect::SendOffWifi(WP)), "{fx:?}");
        // the iPhone's session ended by a switch: left on
        carplay(&mut b, t + s(40), A, WA);
        let (_, fx) = b.select(t + s(80), P);
        assert!(!fx.iter().any(|e| matches!(e, Effect::SendOffWifi(_))), "{fx:?}");
        // Disconnect and Forget too
        let sid = b.link_in(t + s(90), P, Link::AaSetup, false).0.unwrap();
        b.aa_joined(t + s(91), sid, &st(WP));
        assert!(b.disconnect(t + s(100)).contains(&Effect::SendOffWifi(WP)));
        b.select(t + s(110), P);
        let sid = b.link_in(t + s(111), P, Link::AaSetup, false).0.unwrap();
        b.aa_joined(t + s(112), sid, &st(WP));
        assert!(b.forget(t + s(120), P).1.contains(&Effect::SendOffWifi(WP)));
    }

    /// Once its Android Auto runs over Wi-Fi (the lease), a phone's set-up link is released, and the session
    /// goes on without it; CarPlay's iAP2 link as before.
    #[test]
    fn bluetooth_is_released_once_the_session_runs_over_wifi() {
        let t = Instant::now();
        let mut b = broker(t);
        let sid = b.link_in(t, P, Link::AaSetup, false).0.unwrap();
        b.aa_joined(t + s(1), sid, &st(WP));
        assert!(b.release_due(sid).is_empty(), "not before the lease");
        let (_, fx) = b.aa_lease(t + s(2), Some(WP));
        assert!(fx.contains(&Effect::ReleaseLinkLater(sid, AA_SETUP_RELEASE_AFTER)), "{fx:?}");
        assert_eq!(b.release_due(sid), vec![Effect::CloseAaSetup(sid)]);
        assert_eq!(b.link_closed(t + s(5), sid, false), vec![Effect::Publish]);
        assert!(b.car.as_ref().is_some_and(|s| s.sid == sid && s.live && !s.link));
        assert!(b.release_due(sid).is_empty(), "released once");
        // CarPlay: AirPlay up releases the iAP2 link
        b.select(t + s(10), A);
        let sid = b.link_in(t + s(11), A, Link::Iap2, true).0.unwrap();
        assert!(b.airplay(t + s(12), true, None).contains(&Effect::ReleaseLinkLater(sid, IAP2_RELEASE_AFTER)));
        assert_eq!(b.release_due(sid), vec![Effect::StopIap2(sid)]);
    }

    /// An iPhone asking "Use CarPlay?" on its own screen (session.rs ASK_AFTER): `confirm=` in ui-state while its
    /// session waits, gone once it answers or AirPlay is up; another session's word changes nothing.
    #[test]
    fn a_phone_asking_its_user_is_shown() {
        let t = Instant::now();
        let mut b = broker(t);
        b.select(t, A);
        let sid = b.link_in(t + s(1), A, Link::Iap2, true).0.unwrap();
        assert!(!b.render(t + s(1), 100).contains("confirm="));
        assert!(b.phone_asking(sid + 1, true).is_empty(), "not this session's");
        assert_eq!(b.phone_asking(sid, true), vec![Effect::Publish]);
        assert!(b.phone_asking(sid, true).is_empty(), "said once");
        assert!(b.render(t + s(2), 100).contains(&format!("confirm={}\n", fmt_addr(&A))));
        assert_eq!(b.phone_asking(sid, false), vec![Effect::Publish]);
        assert!(!b.render(t + s(3), 100).contains("confirm="));
        b.phone_asking(sid, true);
        b.airplay(t + s(4), true, None);
        assert!(!b.render(t + s(4), 100).contains("confirm="), "live: nothing left to ask");
    }

    /// L5: the ninth phone pushes out the least recently used one, and its pairing with it.
    #[test]
    fn a_ninth_phone_unpairs_the_oldest() {
        let t = Instant::now();
        let mut b = broker(t);
        for i in 0..5u8 {
            b.paired(t, [0x40 + i; 6]);
        }
        let fx = b.paired(t, [0x50; 6]);
        assert!(fx.iter().any(|e| matches!(e, Effect::Unpair(_))));
        assert_eq!(b.reg.phones.len(), crate::phones::MAX_PHONES);
    }

    /// A small random walk over the broker's calls, with its rules checked after every step.
    #[test]
    fn random_sequences_keep_the_rules() {
        let mut seed: u64 = 0x9e3779b97f4a7c15;
        let mut rnd = move |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        let phones = [A, M, P, [0x77; 6]];
        let wifis = [WA, WM, WP, [0x78; 6]];
        for run in 0..300 {
            let t0 = Instant::now();
            let mut b = broker(t0);
            let mut now = t0;
            let mut sids: Vec<u64> = Vec::new();
            let mut leases: Vec<u64> = Vec::new();
            for step in 0..60 {
                now += Duration::from_millis(rnd(40_000));
                let ph = phones[rnd(4) as usize];
                let fx = match rnd(16) {
                    0 | 1 => { let (r, fx) = b.link_in(now, ph, Link::Iap2, rnd(2) == 0); if let Ok(id) = r { sids.push(id) } fx }
                    2 => { let (r, fx) = b.link_in(now, ph, Link::AaSetup, true); if let Ok(id) = r { sids.push(id) } fx }
                    3 => { let id = sids.get(rnd(sids.len().max(1) as u64) as usize).copied().unwrap_or(0); b.link_closed(now, id, rnd(2) == 0) }
                    4 => { let tok = b.car.as_ref().and_then(|s| s.token).or(Some(rnd(5))); b.airplay(now, rnd(2) == 0, if rnd(3) == 0 { None } else { tok }) }
                    5 => { let id = sids.last().copied().unwrap_or(0); b.aa_joined(now, id, &[(wifis[rnd(4) as usize], 1)]) }
                    6 => { let (r, fx) = b.aa_lease(now, if rnd(4) == 0 { None } else { Some(wifis[rnd(4) as usize]) }); if let Ok((id, _)) = r { leases.push(id) } fx }
                    7 => { let id = leases.last().copied().unwrap_or(0); b.aa_lease_ended(now, id) }
                    8 => b.select(now, ph).1,
                    9 => b.disconnect(now),
                    10 => { if rnd(4) == 0 { b.forget(now, ph).1 } else { b.pair(now) } }
                    11 => b.power(now, rnd(3) != 0),
                    12 => { let _ = b.plan(now, rnd(5) == 0); b.paged(now, ph, [Paged::Opened, Paged::NoAnswer, Paged::NoIap2, Paged::Failed][rnd(4) as usize]) }
                    13 => { let id = sids.last().copied().unwrap_or(0); b.carplay_token(id, rnd(5)) }
                    14 => b.aa_refused(now, Some(wifis[rnd(4) as usize]), "test"),
                    _ => b.tick(now),
                };
                let ctx = format!("run {run} step {step}: car {:?} policy {:?} fx {fx:?}", b.car, b.policy);
                // The car's phone is a phone of the car's, and never on the switched-away list.
                if let Some(c) = &b.car {
                    assert!(b.reg.get(&c.phone).is_some(), "{ctx}");
                    if let Some(w) = b.reg.get(&c.phone).and_then(|p| p.wifi) {
                        assert!(!b.away.contains(&w), "{ctx}");
                    }
                }
                // Quiet admits no one; a hold only its phone.
                if b.policy == Policy::Quiet {
                    assert!(b.link_in(now, ph, Link::Iap2, true).0.is_err() || b.car.as_ref().is_some_and(|c| c.phone == ph), "{ctx}");
                }
                if let (Policy::Hold(h), None) = (&b.policy, &b.car) {
                    if ph != h.phone && b.reg.get(&ph).is_some() {
                        assert!(b.link_in(now, ph, Link::Iap2, true).0.is_err(), "{ctx}");
                    }
                }
                // A held phone is known.
                if let Some(h) = b.held() {
                    assert!(b.reg.get(&h).is_some(), "{ctx}");
                }
                // Nothing admitted while the radio is off.
                if !b.power_on && b.car.is_none() {
                    assert!(b.link_in(now, ph, Link::Iap2, true).0.is_err(), "{ctx}");
                }
            }
            // Left alone with the radio on, every hold runs out and no session stays stuck setting up.
            b.power(now, true);
            for k in 0..800u64 {
                b.tick(now + Duration::from_secs(k));
            }
            let end = now + Duration::from_secs(800);
            assert!(b.held().is_none() || matches!(&b.policy, Policy::Hold(h) if h.until.is_some_and(|u| u > end)), "run {run}: {:?}", b.policy);
            assert!(b.car.as_ref().map_or(true, |c| c.live), "run {run}: stuck {:?}", b.car);
        }
    }

    #[test]
    fn the_render_is_ui_state_version_1() {
        let t = Instant::now();
        let mut b = broker(t);
        b.select(t, M);
        let r = b.render(t, 0);
        assert!(r.starts_with("v=1\nbtname=RCD330 AIR\nheld=02:0A:00:00:00:02\nstate=idle\n"), "{r}");
    }
}
