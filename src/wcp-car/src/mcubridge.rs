// SPDX-License-Identifier: GPL-3.0-or-later
//
// The radio MCU's CAN bridge (src/mcu-bridge/bridge.c, docs/radio-mcu.md), seen from Linux: the message
// codec and the session. The transport is canservice's pass-through: SendCanServiceMessage(id,
// bytes) reaches the MCU for 0x72E1..0x72FE, and the MCU's 0x73E1..0x73FE come back as
// OnCanServiceMessage(id, bytes) on the SVP_CanListener subscription carinfo.rs holds. A stock MCU
// never answers 0x72F2, so nothing here ever sends anything else to it.
//
//   SoC -> MCU   0x72F0 {id_hi, id_lo, dlc, data}   send a CAN frame (the MCU allows 0x67D only)
//                0x72F1 {n, ids...}                 forward these BAP-path frames (0x67C ...)
//                0x72F2 {}                          status
//                0x72F3 {n, ids...}                 forward these car frames (fuel, rpm, trip ...)
//                0x72F4 {on}                        forward the raw RDS bitstream
//   MCU -> SoC   0x73F0 {id_hi, id_lo, dlc, data}   a forwarded BAP-path frame
//                0x73F1 {code, id_hi, id_lo}        refused: 1 not allowed, 2 queue full, 3 bad length,
//                                                   4 BAP not running, 5 not a car frame of this image
//                0x73F2 {version, active, nsub, fwd(2), sent(2), dropped, features, held(2), ncar, rds}
//                0x73F3 {id_hi, id_lo, flags, dlc, data}   a car frame (flags bit 1: stale)
//                0x73F4 {n, (status u16 BE, 4 bytes of raw RDS bits) x n}
//
// The MCU clears its subscriptions at every BAP start (each ignition on), so the session reads the
// status every 10 s, compares it with what it wants and subscribes again; the RDS switch survives BAP
// starts.

#![allow(dead_code)]

use std::time::{Duration, Instant};

pub const CMD_TX: u16 = 0x72F0;
pub const CMD_SUB: u16 = 0x72F1;
pub const CMD_STATUS: u16 = 0x72F2;
pub const CMD_CAR: u16 = 0x72F3;
pub const CMD_RDS: u16 = 0x72F4;
pub const MSG_FRAME: u16 = 0x73F0;
pub const MSG_REFUSED: u16 = 0x73F1;
pub const MSG_STATUS: u16 = 0x73F2;
pub const MSG_CAR: u16 = 0x73F3;
pub const MSG_RDS: u16 = 0x73F4;

pub const FEAT_TX: u8 = 0x01;
pub const FEAT_RX: u8 = 0x02;
pub const FEAT_CAR: u8 = 0x04;
pub const FEAT_RDS: u8 = 0x08;
pub const FEAT_AUDIO_SOURCE: u8 = 0x10;

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Status {
    pub version: u8,
    pub active: bool, // the MCU's BAP stack runs (ignition on)
    pub nsub: u8,
    pub forwarded: u16,
    pub sent: u16,
    pub dropped: u8,
    pub features: u8, // version 2 and later; version 1: TX + RX
    pub held: u16,
    pub ncar: u8,
    pub rds: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FromMcu {
    Frame { id: u16, data: Vec<u8> },
    Refused { code: u8, id: u16 },
    Status(Status),
    Car { id: u16, stale: bool, data: Vec<u8> },
    /// Raw RDS reads in order: (the tuner's status word, 32 bits, first bit = bit 7 of byte 0).
    Rds(Vec<(u16, [u8; 4])>),
}

pub fn parse(id: u16, d: &[u8]) -> Option<FromMcu> {
    let id16 = |i: usize| u16::from_be_bytes([d[i], d[i + 1]]);
    let le16 = |i: usize| u16::from_le_bytes([d[i], d[i + 1]]);
    match id {
        MSG_FRAME if d.len() >= 3 && d.len() >= 3 + (d[2] as usize).min(8) => {
            Some(FromMcu::Frame { id: id16(0), data: d[3..3 + (d[2] as usize).min(8)].to_vec() })
        }
        MSG_REFUSED if d.len() >= 3 => Some(FromMcu::Refused { code: d[0], id: id16(1) }),
        MSG_STATUS if d.len() >= 8 => Some(FromMcu::Status(Status {
            version: d[0],
            active: d[1] != 0,
            nsub: d[2],
            forwarded: le16(3),
            sent: le16(5),
            dropped: d[7],
            features: if d.len() >= 9 { d[8] } else { FEAT_TX | FEAT_RX },
            held: if d.len() >= 11 { le16(9) } else { 0 },
            ncar: d.get(11).copied().unwrap_or(0),
            rds: d.get(12).is_some_and(|&b| b != 0),
        })),
        MSG_CAR if d.len() >= 4 && d.len() >= 4 + (d[3] as usize).min(8) => Some(FromMcu::Car {
            id: id16(0),
            stale: d[2] & 2 != 0,
            data: d[4..4 + (d[3] as usize).min(8)].to_vec(),
        }),
        MSG_RDS if !d.is_empty() => {
            let n = (d[0] as usize).min((d.len() - 1) / 6);
            Some(FromMcu::Rds(
                (0..n)
                    .map(|i| {
                        let c = &d[1 + 6 * i..7 + 6 * i];
                        (u16::from_be_bytes([c[0], c[1]]), [c[2], c[3], c[4], c[5]])
                    })
                    .collect(),
            ))
        }
        _ => None,
    }
}

fn ids_cmd(cmd: u16, ids: &[u16]) -> (u16, Vec<u8>) {
    let mut v = vec![ids.len() as u8];
    for i in ids {
        v.extend_from_slice(&i.to_be_bytes());
    }
    (cmd, v)
}

pub fn cmd_tx(id: u16, frame: &[u8]) -> (u16, Vec<u8>) {
    let n = frame.len().min(8);
    let mut v = vec![(id >> 8) as u8, id as u8, n as u8];
    v.extend_from_slice(&frame[..n]);
    (CMD_TX, v)
}
pub fn cmd_subscribe(ids: &[u16]) -> (u16, Vec<u8>) {
    ids_cmd(CMD_SUB, ids)
}
pub fn cmd_car(ids: &[u16]) -> (u16, Vec<u8>) {
    ids_cmd(CMD_CAR, ids)
}
pub fn cmd_rds(on: bool) -> (u16, Vec<u8>) {
    (CMD_RDS, vec![on as u8])
}
pub fn cmd_status() -> (u16, Vec<u8>) {
    (CMD_STATUS, Vec::new())
}

/// What the session wants from the MCU, and what it last heard. Pure: the caller feeds it the MCU's
/// messages and the time, and sends the commands `tick` returns.
pub struct Session {
    pub want_bap: Vec<u16>,
    pub want_car: Vec<u16>,
    pub want_rds: bool,
    status: Option<(Status, Instant)>,
    asked: Option<Instant>,
    resent: Option<Instant>,
    poke: bool,
}

const ASK_EVERY: Duration = Duration::from_secs(2); // until the MCU answers
const STATUS_EVERY: Duration = Duration::from_secs(10); // once it does: an ignition cycle clears its lists
const RESEND_GAP: Duration = Duration::from_secs(2);

impl Session {
    pub fn new(want_bap: Vec<u16>, want_car: Vec<u16>, want_rds: bool) -> Self {
        Session { want_bap, want_car, want_rds, status: None, asked: None, resent: None, poke: true }
    }

    /// The last status, if the MCU ever answered: an extended MCU. None: stock, or not yet.
    pub fn status(&self) -> Option<&Status> {
        self.status.as_ref().map(|(s, _)| s)
    }

    pub fn has(&self, feature: u8) -> bool {
        self.status().is_some_and(|s| s.features & feature == feature)
    }

    /// Something changed on the car side (ignition, a BAP restart suspected): ask at the next tick.
    pub fn poke(&mut self) {
        self.poke = true;
    }

    pub fn on_msg(&mut self, m: &FromMcu, now: Instant) {
        if let FromMcu::Status(s) = m {
            self.status = Some((s.clone(), now));
        }
    }

    pub fn tick(&mut self, now: Instant) -> Vec<(u16, Vec<u8>)> {
        let mut out = Vec::new();
        let since = |t: Option<Instant>, d: Duration| t.map_or(true, |t| now.duration_since(t) >= d);
        let stale = match &self.status {
            None => true,
            Some((_, at)) => now.duration_since(*at) >= STATUS_EVERY,
        };
        if (self.poke || stale) && since(self.asked, if self.status.is_none() { ASK_EVERY } else { RESEND_GAP }) {
            out.push(cmd_status());
            self.asked = Some(now);
            self.poke = false;
        }
        let Some((s, _)) = &self.status else { return out };
        if !since(self.resent, RESEND_GAP) {
            return out;
        }
        let mut resent = false;
        if s.active && s.features & FEAT_RX != 0 && s.nsub as usize != self.want_bap.len() {
            out.push(cmd_subscribe(&self.want_bap));
            resent = true;
        }
        if s.active && s.features & FEAT_CAR != 0 && s.ncar as usize != self.want_car.len() {
            out.push(cmd_car(&self.want_car));
            resent = true;
        }
        if s.features & FEAT_RDS != 0 && s.rds != self.want_rds {
            out.push(cmd_rds(self.want_rds));
            resent = true;
        }
        if resent {
            self.resent = Some(now);
            out.push(cmd_status()); // read back what took
            self.asked = Some(now);
        }
        out
    }
}


// ---- the runtime ---------------------------------------------------------------------------------

use std::collections::{BTreeMap, HashMap, VecDeque};
use std::sync::mpsc::{channel, RecvTimeoutError, Sender};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;

use rcf_lite::client::args;
use rcf_lite::Client;

use crate::carframes::{self, CarData};
use crate::config::{errstr, Config};
use crate::idl::can;
use crate::navsd::{self, NavInput, NavSd};
use crate::rds;
use crate::{logi, logv, logw};

enum Event {
    Mcu(u16, Vec<u8>),
    Nav(NavInput),
    Poke,
    Stop,
}

/// SendCanServiceMessage's RCF method number on 0317 and 0394. Their libcan has
/// GetBapColorListValue at 30 (the client stubs pass 30 and 31); idl/can.rs keeps the 0358
/// numbering, where it is 30. A call to 30 on 0317 reaches GetBapColorListValue, which throws
/// (seen in the native-QEMU emulator). WCP_CAN_SEND_FN overrides it.
pub const SEND_FN_0317: i32 = 31;

/// What the worker needs from the configuration.
#[derive(Clone)]
pub struct BridgeCfg {
    pub can_host: String,
    pub can_port: u16,
    pub send_fn: i32,
    pub car_data: bool,
    pub rds: bool,
    pub tank_l: f64,
    pub cluster_nav: bool, // the cluster's route guidance (navsd.rs)
    pub nav_units: NavUnits,
    pub nav_feet: bool,     // imperial: feet below 0.1 mi (else miles, as the RNS 315)
    pub nav_idle: bool,     // the server stays on the bus without guidance (the cluster keeps its page)
    pub nav_linger: Duration, // after guidance ends, the server stays this long (RG_Status off), then leaves
}

/// Whose units the cluster's distances follow (WCP_NAV_UNITS).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NavUnits {
    Car,
    Phone,
    Metric,
    Imperial,
}

impl NavUnits {
    pub fn parse(s: &str) -> NavUnits {
        match s.trim() {
            "phone" => NavUnits::Phone,
            "metric" | "km" => NavUnits::Metric,
            "imperial" | "miles" => NavUnits::Imperial,
            _ => NavUnits::Car,
        }
    }
}

/// After the phone's guidance ends, the cluster server stays on the bus this long (so a gap, a
/// reroute or the arrival flag does not make the page come and go), then stops sending: the
/// cluster drops its navigation page within about 5 s (seen in a car).
pub const NAV_LINGER: Duration = Duration::from_secs(5);
/// While raw RDS reads arrive, a line on how decoding goes, this often.
const RDS_STATS_EVERY: Duration = Duration::from_secs(30);

/// Where the car-data lines go (carfile.rs); false: not taken.
pub type LineSink = Box<dyn Fn(&str) -> bool + Send>;
/// Told the MCU's features whenever they become known or change (kombi.rs: the AUDIO page).
pub type FeaturesFn = Box<dyn Fn(u8) + Send>;
/// Told the station's RDS when it changes; None when RDS goes quiet (kombi.rs: FM texts).
pub type StationFn = Box<dyn Fn(Option<&rds::Station>) + Send>;
/// RDS this long quiet: the station is forgotten (another band, a source change, a seek).
const RDS_QUIET: Duration = Duration::from_secs(6);

/// The bridge's worker: the session with the MCU, the car's frames, RDS.
pub struct McuBridge {
    tx: Mutex<Option<Sender<Event>>>,
    worker: Mutex<Option<JoinHandle<()>>>,
    features: Arc<Mutex<(Option<u8>, Vec<FeaturesFn>)>>, // the last known, and who wants them
    stations: Arc<Mutex<Vec<StationFn>>>,
}

impl McuBridge {
    /// None unless the configuration asks for it (WCP_MCU_BRIDGE=1) and canservice is there
    /// (WCP_CAN_PORT). `lines` takes the car's data (carframes.rs), one line at a time.
    pub fn new(cfg: Arc<Config>, lines: LineSink) -> Option<Arc<Self>> {
        if !cfg.mcu_bridge || cfg.can_port <= 0 {
            return None;
        }
        let bc = BridgeCfg {
            can_host: cfg.can_host.clone(),
            can_port: cfg.can_port as u16,
            send_fn: cfg.can_send_fn,
            car_data: cfg.car_data,
            rds: cfg.rds,
            tank_l: cfg.tank_l as f64,
            cluster_nav: cfg.cluster_nav,
            nav_units: NavUnits::parse(&cfg.nav_units),
            nav_feet: cfg.nav_feet,
            nav_idle: cfg.nav_idle,
            nav_linger: NAV_LINGER,
        };
        let sink: LineSink = if cfg.mcu_probe {
            Box::new(|l| {
                logi!("mcu: car data: {}", l);
                true
            })
        } else {
            lines
        };
        let me = Self::start(bc, sink);
        logi!("mcu: bridge on (status every 10 s; car data and RDS once the MCU says it has them)");
        Some(me)
    }

    fn start(bc: BridgeCfg, sink: LineSink) -> Arc<Self> {
        let (tx, rx) = channel();
        let features: Arc<Mutex<(Option<u8>, Vec<FeaturesFn>)>> = Arc::default();
        let f2 = features.clone();
        let stations: Arc<Mutex<Vec<StationFn>>> = Arc::default();
        let s2 = stations.clone();
        let worker = std::thread::spawn(move || {
            let mut w = Worker::new(bc, sink);
            w.features = f2;
            w.stations = s2;
            loop {
                match rx.recv_timeout(w.wait()) {
                    Ok(Event::Mcu(id, data)) => w.on_mcu(id, &data),
                    Ok(Event::Nav(n)) => w.nav_input(n),
                    Ok(Event::Poke) => w.session.poke(),
                    Ok(Event::Stop) | Err(RecvTimeoutError::Disconnected) => break,
                    Err(RecvTimeoutError::Timeout) => {}
                }
                w.tick();
            }
        });
        Arc::new(McuBridge { tx: Mutex::new(Some(tx)), worker: Mutex::new(Some(worker)), features, stations })
    }

    /// An MCU message canservice passed through (OnCanServiceMessage); called on the subscription's
    /// thread.
    pub fn on_service_message(&self, id: u16, data: Vec<u8>) {
        if (0x73F0..=0x73FF).contains(&id) {
            if let Some(tx) = self.tx.lock().unwrap().as_ref() {
                let _ = tx.send(Event::Mcu(id, data));
            }
        }
    }

    /// `f` is told the MCU's features now if they are known, and whenever they change.
    pub fn on_features(&self, f: FeaturesFn) {
        let mut g = self.features.lock().unwrap();
        if let Some(v) = g.0 {
            f(v);
        }
        g.1.push(f);
    }

    /// `f` is told the station's RDS whenever it changes, and None when RDS goes quiet.
    pub fn on_station(&self, f: StationFn) {
        self.stations.lock().unwrap().push(f);
    }

    /// The phone's route guidance (CarPlay's, cpnav.rs), for the cluster.
    pub fn nav(&self, n: NavInput) {
        if let Some(tx) = self.tx.lock().unwrap().as_ref() {
            let _ = tx.send(Event::Nav(n));
        }
    }

    /// The ignition changed (the MCU's BAP stack restarts and drops its subscriptions).
    pub fn poke(&self) {
        if let Some(tx) = self.tx.lock().unwrap().as_ref() {
            let _ = tx.send(Event::Poke);
        }
    }

    pub fn stop(&self) {
        if let Some(tx) = self.tx.lock().unwrap().take() {
            let _ = tx.send(Event::Stop);
        }
        if let Some(t) = self.worker.lock().unwrap().take() {
            let _ = t.join();
        }
    }
}

struct Worker {
    cfg: BridgeCfg,
    sink: LineSink,
    client: Option<Client>,
    failing: bool,
    session: Session,
    car: CarData,
    sent_lines: HashMap<String, (String, Instant)>, // line key -> (line, when sent)
    rds: rds::Decoder,
    station: rds::Station,
    known: Option<u8>, // the features last logged
    nav: Option<Nav>,
    features: Arc<Mutex<(Option<u8>, Vec<FeaturesFn>)>>,
    stations: Arc<Mutex<Vec<StationFn>>>,
    last_rds: Option<Instant>,
    rds_stats: RdsStats,
    rds_on: Option<bool>, // the MCU's RDS forwarding as its status last said
}

/// How the raw RDS stream decodes, for the log (RDS_STATS_EVERY), in the current stretch and
/// in the whole run (from the first read to RDS_QUIET without one).
#[derive(Default)]
struct RdsStats {
    reads: u64,
    since: Option<Instant>,
    groups0: u64,
    errors0: u64,
    status: BTreeMap<u16, u32>, // the tuner's status words seen (at most 8 kept)
    sample: Vec<String>,        // the first reads after RDS (re)started, hex
    run: Option<Box<RdsStats>>, // the run so far, without this stretch (its since, groups0, errors0)
    stretches: u32,             // stretches logged in this run
}

impl RdsStats {
    fn count_status(&mut self, status: u16, n: u32) {
        if self.status.len() < 8 || self.status.contains_key(&status) {
            *self.status.entry(status).or_insert(0) += n;
        }
    }
}

/// The cluster's navigation server and what feeds it.
struct Nav {
    server: NavSd,
    mapper: navsd::Mapper,
    input: NavInput,
    running: bool,     // the MCU's BAP stack runs and the bridge sends: the server may go on the bus
    on_bus: bool,      // the server is on the bus (guidance, or NAV_LINGER after it, or nav_idle)
    off_since: Option<Instant>, // guidance ended (or the server started without it)
    units: Option<navsd::Units>, // what the guidance on the bus was drawn in
    sub_seen: bool,    // the MCU listed our 0x67C subscription since the server started
    nsub: u8,          // subscriptions in the MCU's last status
    t0: Instant,
    txq: VecDeque<Vec<u8>>,
    tokens: f64,
    refilled: Instant,
    sent: u64,
}

// Our own limit, below the MCU's (30 frames/s, a burst of 10): a bug shows in our log first.
const NAV_RATE: f64 = 25.0;
const NAV_BURST: f64 = 8.0;

impl Worker {
    fn new(cfg: BridgeCfg, sink: LineSink) -> Self {
        let car_ids = if cfg.car_data { carframes::IDS.to_vec() } else { Vec::new() };
        let want_rds = cfg.rds;
        let bap_ids = if cfg.cluster_nav { vec![navsd::RX_ID] } else { Vec::new() };
        let now = Instant::now();
        let nav = cfg.cluster_nav.then(|| Nav {
            server: NavSd::new(),
            mapper: navsd::Mapper::default(),
            input: NavInput::default(),
            running: false,
            on_bus: false,
            off_since: None,
            units: None,
            sub_seen: false,
            nsub: 0,
            t0: now,
            txq: VecDeque::new(),
            tokens: NAV_BURST,
            refilled: now,
            sent: 0,
        });
        let mut w = Worker {
            cfg,
            sink,
            client: None,
            failing: false,
            session: Session::new(bap_ids, car_ids, want_rds),
            car: CarData::default(),
            sent_lines: HashMap::new(),
            rds: rds::Decoder::new(),
            station: rds::Station::default(),
            known: None,
            nav: None,
            features: Arc::default(),
            stations: Arc::default(),
            last_rds: None,
            rds_stats: RdsStats::default(),
            rds_on: None,
        };
        w.nav = nav;
        w
    }

    /// How long the loop may sleep: briefly while navigation frames wait for the rate limit.
    fn wait(&self) -> Duration {
        match &self.nav {
            Some(n) if !n.txq.is_empty() => Duration::from_millis(40),
            _ => Duration::from_millis(200),
        }
    }

    /// The units the cluster's distances are drawn in now (WCP_NAV_UNITS; "car": the car's own
    /// setting from 0x629/0x60E, the phone's until the car's is known).
    fn nav_units(&self) -> navsd::Units {
        use navsd::UnitSystem::{Imperial, Metric};
        let system = match self.cfg.nav_units {
            NavUnits::Car => self.car.imperial().map(|i| if i { Imperial } else { Metric }),
            NavUnits::Phone => None,
            NavUnits::Metric => Some(Metric),
            NavUnits::Imperial => Some(Imperial),
        };
        navsd::Units { system, feet: self.cfg.nav_feet }
    }

    fn nav_input(&mut self, n: NavInput) {
        let units = self.nav_units();
        let idle = self.cfg.nav_idle;
        let Some(nav) = self.nav.as_mut() else { return };
        if n.active != nav.input.active {
            logi!("nav: route guidance {} for the cluster", if n.active { "on" } else { "off" });
            nav.off_since = if n.active { None } else { Some(Instant::now()) };
        }
        nav.input = n;
        if nav.on_bus {
            Self::nav_draw(nav, units);
        } else if nav.running && (nav.input.active || idle) {
            Self::nav_start(nav, units, false);
        }
    }

    fn nav_draw(nav: &mut Nav, units: navsd::Units) {
        if nav.units != Some(units) && nav.input.active {
            logi!(
                "nav: distances in {} ({})",
                match units.system {
                    Some(navsd::UnitSystem::Imperial) => if units.feet { "miles and feet" } else { "miles" },
                    Some(navsd::UnitSystem::Metric) => "km and m",
                    None => "the phone's units",
                },
                if units.system.is_some() { "WCP_NAV_UNITS" } else { "the car's setting not known yet" }
            );
            nav.units = Some(units);
        }
        let g = nav.mapper.guidance_in(&nav.input, units);
        nav.server.set_guidance(&g);
    }

    /// The server goes on the bus: a Reset, then the guidance as it stands.
    fn nav_start(nav: &mut Nav, units: navsd::Units, restarted: bool) {
        nav.server = NavSd::new();
        nav.mapper = navsd::Mapper::default();
        nav.server.start();
        nav.units = None;
        Self::nav_draw(nav, units);
        nav.txq.clear();
        nav.on_bus = true;
        nav.sub_seen = nav.nsub > 0; // a drop after this start restarts it
        nav.off_since = if nav.input.active { None } else { Some(Instant::now()) };
        logi!(
            "nav: cluster server {} (BAP Navigation_SD, data format 3.0, on 0x{:03x}){}",
            if restarted { "restarted" } else { "started" },
            navsd::TX_ID,
            if nav.input.active { "" } else { ", no guidance" }
        );
    }

    /// The car's frames changed: its unit setting may have.
    fn nav_units_changed(&mut self) {
        let units = self.nav_units();
        if let Some(nav) = self.nav.as_mut() {
            if nav.on_bus && nav.input.active && nav.units != Some(units) {
                Self::nav_draw(nav, units);
            }
        }
    }

    /// The server may go on the bus once the MCU's BAP stack runs and the bridge can send and
    /// forward, and does while the phone guides (or always, with nav_idle); it starts again (Reset,
    /// the guidance as it stands) after the MCU dropped our subscription, which it does at every
    /// BAP start (an ignition cycle).
    fn nav_status(&mut self, s: &Status) {
        let units = self.nav_units();
        let idle = self.cfg.nav_idle;
        let Some(nav) = self.nav.as_mut() else { return };
        let can = s.active && s.features & (FEAT_TX | FEAT_RX) == (FEAT_TX | FEAT_RX);
        if !can {
            if nav.on_bus {
                logi!("nav: the MCU's BAP stack is down; the cluster server waits ({} frames sent)", nav.sent);
            }
            nav.running = false;
            nav.on_bus = false;
            nav.txq.clear();
            return;
        }
        let dropped = nav.on_bus && nav.sub_seen && s.nsub == 0;
        nav.running = true;
        nav.nsub = s.nsub;
        if dropped || (!nav.on_bus && (nav.input.active || idle)) {
            Self::nav_start(nav, units, dropped);
        }
        if s.nsub > 0 {
            nav.sub_seen = true;
        }
    }

    fn nav_tick(&mut self, now: Instant) {
        let (idle, linger) = (self.cfg.nav_idle, self.cfg.nav_linger);
        let Some(nav) = self.nav.as_mut() else { return };
        if !nav.running || !nav.on_bus {
            return;
        }
        if !idle && !nav.input.active && nav.off_since.is_some_and(|t| now.duration_since(t) >= linger) {
            nav.on_bus = false;
            nav.txq.clear();
            logi!(
                "nav: no route guidance for {} s: the cluster server stops ({} frames sent); the cluster drops its navigation page",
                linger.as_secs(),
                nav.sent
            );
            return;
        }
        for msg in nav.server.poll(now.duration_since(nav.t0)) {
            nav.txq.extend(msg);
        }
        nav.tokens = (nav.tokens + now.duration_since(nav.refilled).as_secs_f64() * NAV_RATE).min(NAV_BURST);
        nav.refilled = now;
        let mut out = Vec::new();
        while nav.tokens >= 1.0 {
            let Some(f) = nav.txq.pop_front() else { break };
            nav.tokens -= 1.0;
            out.push(cmd_tx(navsd::TX_ID, &f));
        }
        for (cmd, data) in out {
            if !self.send(cmd, &data) {
                break;
            }
            if let Some(n) = self.nav.as_mut() {
                n.sent += 1;
            }
        }
    }

    fn send(&mut self, cmd: u16, data: &[u8]) -> bool {
        let client = self.client.get_or_insert_with(|| {
            let mut c = Client::new(&self.cfg.can_host, self.cfg.can_port, can::CAN_SERVICE);
            c.set_connect_timeout(Duration::from_millis(2000));
            c.set_call_timeout(Duration::from_millis(2000));
            c
        });
        let body = args(|a| {
            a.put(&cmd);
            a.put(&data.to_vec());
        });
        match client.call(self.cfg.send_fn, &body) {
            Ok(_) => {
                if self.failing {
                    logi!("mcu: the CAN service takes commands again");
                }
                self.failing = false;
                true
            }
            Err(e) => {
                if !self.failing {
                    logw!("mcu: SendCanServiceMessage 0x{:04x} failed: {}", cmd, errstr(&e));
                }
                self.failing = true;
                self.client = None;
                false
            }
        }
    }

    fn tick(&mut self) {
        let now = Instant::now();
        for (cmd, data) in self.session.tick(now) {
            if !self.send(cmd, &data) {
                break;
            }
        }
        self.car_lines(now);
        self.nav_tick(now);
        if self.last_rds.is_some_and(|t| now.duration_since(t) >= RDS_QUIET) {
            self.rds_log(now, true);
            self.last_rds = None;
            self.rds = rds::Decoder::new();
            self.station = rds::Station::default();
            logi!("rds: quiet for {} s; the station is forgotten", RDS_QUIET.as_secs());
            for f in self.stations.lock().unwrap().iter() {
                f(None);
            }
        }
    }

    fn on_mcu(&mut self, id: u16, data: &[u8]) {
        let Some(m) = parse(id, data) else {
            logv!("mcu: unknown or short 0x{:04x} ({} bytes)", id, data.len());
            return;
        };
        self.session.on_msg(&m, Instant::now());
        match m {
            FromMcu::Status(s) => {
                self.nav_status(&s);
                if s.features & FEAT_RDS != 0 && self.rds_on != Some(s.rds) {
                    logi!("mcu: RDS forwarding {} (0x72F4)", if s.rds { "on" } else { "off" });
                    self.rds_on = Some(s.rds);
                }
                if self.known != Some(s.features) {
                    logi!(
                        "mcu: bridge version {} answers: features 0x{:02x}{}{}{}{}, BAP stack {}",
                        s.version,
                        s.features,
                        if s.features & FEAT_TX != 0 { " tx" } else { "" },
                        if s.features & FEAT_CAR != 0 { " car" } else { "" },
                        if s.features & FEAT_RDS != 0 { " rds" } else { "" },
                        if s.features & FEAT_AUDIO_SOURCE != 0 { " audio-source" } else { "" },
                        if s.active { "running" } else { "down" }
                    );
                    self.known = Some(s.features);
                    let mut g = self.features.lock().unwrap();
                    g.0 = Some(s.features);
                    for f in &g.1 {
                        f(s.features);
                    }
                }
            }
            FromMcu::Refused { code, id } => {
                logw!("mcu: the bridge refused (code {}) for 0x{:03x}", code, id);
                if code == 4 {
                    self.session.poke(); // BAP stopped or restarted: read the status again
                    if let Some(nav) = self.nav.as_mut() {
                        nav.running = false; // until the status says it runs (then a fresh start)
                        nav.on_bus = false;
                        nav.txq.clear();
                    }
                }
            }
            FromMcu::Car { id, stale, data } => {
                if !stale && self.car.feed(id, &data) {
                    self.car_lines(Instant::now());
                    self.nav_units_changed();
                }
            }
            FromMcu::Rds(reads) => {
                let now = Instant::now();
                if self.last_rds.is_none() {
                    self.rds_stats = RdsStats { since: Some(now), groups0: self.rds.groups, errors0: self.rds.block_errors, ..Default::default() };
                }
                for (status, bits) in reads {
                    self.rds.feed_read(bits);
                    let st = &mut self.rds_stats;
                    st.reads += 1;
                    st.count_status(status, 1);
                    if st.sample.len() < 8 {
                        st.sample.push(format!("{:04x}:{:02x}{:02x}{:02x}{:02x}", status, bits[0], bits[1], bits[2], bits[3]));
                        if st.sample.len() == 8 {
                            logi!("rds: raw reads arriving from the MCU; the first: {}", st.sample.join(" "));
                        }
                    }
                }
                self.last_rds = Some(now);
                self.rds_changes();
                self.rds_log(now, false);
            }
            FromMcu::Frame { id, data } => {
                if id == navsd::RX_ID {
                    if let Some(nav) = self.nav.as_mut() {
                        if nav.on_bus {
                            nav.server.feed(&data);
                        }
                    }
                }
            }
        }
    }

    /// The car-data lines that changed, or are due again (every 10 s, so a reader that restarted
    /// or a session that started since has them). The engine speed changes all the time: at most
    /// once a second; the outside temperature at most every 5 s.
    fn car_lines(&mut self, now: Instant) {
        if !self.cfg.car_data {
            return;
        }
        for line in self.car.receiver_lines(self.cfg.tank_l) {
            let key = line.split(' ').next().unwrap_or("").to_string();
            let gap = match key.as_str() {
                "rpm" => Duration::from_secs(1),
                "temp" => Duration::from_secs(5),
                _ => Duration::ZERO,
            };
            let due = match self.sent_lines.get(&key) {
                Some((l, t)) => {
                    let since = now.duration_since(*t);
                    (*l != line && since >= gap) || since >= Duration::from_secs(10)
                }
                None => true,
            };
            if due && (self.sink)(&line) {
                self.sent_lines.insert(key, (line, now));
            }
        }
    }

    /// Every RDS_STATS_EVERY while reads arrive, how decoding goes: logged for the first stretch of
    /// a run and for any that goes badly (not synced, no groups, more than a quarter of the blocks
    /// bad), the others at the debug level (once RDS worked, 23 lines a drive said the same); and
    /// as the reads stop, the whole run in one line. A stream that never syncs, or syncs with most
    /// blocks bad, says the reads are not consecutive bits.
    fn rds_log(&mut self, now: Instant, last: bool) {
        let st = &mut self.rds_stats;
        let Some(since) = st.since else { return };
        if !last && now.duration_since(since) < RDS_STATS_EVERY {
            return;
        }
        let synced = if self.rds.synced() { "yes" } else { "no" };
        let line = |reads: u64, from: Instant, groups: u64, errors: u64, status: &BTreeMap<u16, u32>| {
            let secs = now.duration_since(from).as_secs_f64();
            let status: Vec<String> = status.iter().map(|(k, v)| format!("{k:04x}x{v}")).collect();
            format!(
                "rds: {} reads in {:.0} s ({} bits/s), synced {}, {} groups, {} bad blocks, status words {}",
                reads,
                secs,
                (reads as f64 * 32.0 / secs.max(0.1)).round(),
                synced,
                groups,
                errors,
                status.join(" ")
            )
        };
        let groups = self.rds.groups - st.groups0;
        let errors = self.rds.block_errors - st.errors0;
        let bad = synced == "no" || groups == 0 || errors > groups;
        // The run so far, this stretch included.
        let mut run = st.run.take().map(|b| *b).unwrap_or(RdsStats { since: Some(since), groups0: st.groups0, errors0: st.errors0, ..Default::default() });
        run.reads += st.reads;
        for (k, v) in &st.status {
            run.count_status(*k, *v);
        }
        let stretches = st.stretches;
        if last {
            // A run of one stretch is said by the run's line alone.
            if stretches > 0 && bad {
                logi!("{}", line(st.reads, since, groups, errors, &st.status));
            }
            logi!(
                "{} (RDS stopped; the whole run)",
                line(run.reads, run.since.unwrap_or(since), self.rds.groups - run.groups0, self.rds.block_errors - run.errors0, &run.status)
            );
        } else if stretches == 0 || bad {
            logi!("{}", line(st.reads, since, groups, errors, &st.status));
        } else {
            logv!("{}", line(st.reads, since, groups, errors, &st.status));
        }
        *st = RdsStats {
            since: Some(now),
            groups0: self.rds.groups,
            errors0: self.rds.block_errors,
            sample: std::mem::take(&mut st.sample),
            run: Some(Box::new(run)),
            stretches: stretches + 1,
            ..Default::default()
        };
    }

    fn rds_changes(&mut self) {
        let s = &self.rds.station;
        let shown = |x: &rds::Station| (x.pi, x.pty, x.ps.clone(), x.rt.clone(), x.rtplus_artist.clone(), x.rtplus_title.clone());
        if shown(s) != shown(&self.station) {
            for f in self.stations.lock().unwrap().iter() {
                f(Some(s));
            }
        }
        if s.ps != self.station.ps {
            logi!("rds: PI {:04x} PS \"{}\" PTY {}", s.pi.unwrap_or(0), s.ps.as_deref().unwrap_or(""), s.pty.unwrap_or(0));
        }
        if s.rt != self.station.rt {
            logi!("rds: RT \"{}\"", s.rt.as_deref().unwrap_or(""));
        }
        if (s.rtplus_artist.clone(), s.rtplus_title.clone()) != (self.station.rtplus_artist.clone(), self.station.rtplus_title.clone()) {
            logi!("rds: RT+ artist \"{}\" title \"{}\"", s.rtplus_artist.as_deref().unwrap_or(""), s.rtplus_title.as_deref().unwrap_or(""));
        }
        if s.clock != self.station.clock {
            if let Some(c) = s.clock {
                let (y, mo, d) = c.date();
                logi!("rds: CT {:04}-{:02}-{:02} {:02}:{:02} UTC, local offset {:+} h", y, mo, d, c.hour, c.minute, c.offset_half_hours as f32 / 2.0);
            }
        }
        self.station = s.clone();
    }
}


/// `wcp-car --mcu-probe [seconds]`: the bridge alone against the unit's
/// canservice (CarInfo holds the CAN listener subscription the MCU's messages come in on), for
/// the emulator and a first look in the car. With --probe-nav, a scripted route for the cluster:
/// follow, turn right with the bargraph, a roundabout's second exit, arrival, off.
pub fn probe(cfg: Arc<Config>, secs: u64) -> i32 {
    if !cfg.mcu_bridge {
        crate::loge!("mcu probe: no CAN service (WCP_CAN_PORT / WCP_CAN_LISTEN_PORT)");
        return 2;
    }
    let Some(mcu) = McuBridge::new(cfg.clone(), Box::new(|_| true)) else {
        crate::loge!("mcu probe: no CAN service (WCP_CAN_PORT)");
        return 2;
    };
    let listen = crate::canlisten::CanListen::start(cfg.clone(), mcu.clone());
    logi!("mcu probe: {} s against {}:{} (listener {}), cluster nav {}", secs, cfg.can_host, cfg.can_port, cfg.can_listen_port, cfg.cluster_nav as u8);
    let t0 = Instant::now();
    let end = t0 + Duration::from_secs(secs);
    let mut step = 0u32;
    while Instant::now() < end {
        std::thread::sleep(Duration::from_secs(1));
        if !cfg.cluster_nav {
            continue;
        }
        let m = &mcu;
        step += 1;
        let base = |maneuver: u32, dist: u32, road: &str| NavInput {
            active: true,
            maneuver: Some(maneuver),
            side: Some(navsd::Side::Right),
            dist_m: Some(dist),
            dest_m: Some(4000u32.saturating_sub(step * 60)),
            time_s: Some(600u32.saturating_sub(step * 8)),
            road: road.into(),
            ..Default::default()
        };
        let n = match step {
            0..=4 => NavInput::default(), // the cluster's GetAll first
            5..=9 => base(5, 1800 - (step - 5) * 300, "Hauptstrasse"),
            10..=17 => base(2, 300 - (step - 10) * 40, "Bahnhofstrasse"),
            18..=23 => NavInput { exit: Some(2), ..base(6, 250 - (step - 18) * 50, "Ringstrasse") },
            24..=27 => base(12, 0, "Am Markt 1"),
            _ => NavInput::default(),
        };
        m.nav(n);
    }
    if let Some(l) = listen {
        l.stop();
    }
    mcu.stop();
    logi!("mcu probe: done");
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    fn status_v4(active: bool, nsub: u8, ncar: u8, rds: bool) -> Vec<u8> {
        vec![4, active as u8, nsub, 0, 0, 0, 0, 0, 0x1F, 0, 0, ncar, rds as u8]
    }

    #[test]
    fn parses_every_message_the_bridge_sends() {
        assert_eq!(parse(MSG_FRAME, &[0x06, 0x7C, 2, 0x1C, 0x82]), Some(FromMcu::Frame { id: 0x67C, data: vec![0x1C, 0x82] }));
        assert_eq!(parse(MSG_REFUSED, &[5, 0x06, 0xDB]), Some(FromMcu::Refused { code: 5, id: 0x6DB }));
        let s = match parse(MSG_STATUS, &status_v4(true, 1, 8, true)) {
            Some(FromMcu::Status(s)) => s,
            other => panic!("{other:?}"),
        };
        assert_eq!((s.version, s.active, s.nsub, s.features, s.ncar, s.rds), (4, true, 1, 0x1F, 8, true));
        assert_eq!(
            parse(MSG_CAR, &[0x06, 0x21, 2, 8, 0x20, 1, 0x14, 0x2E, 2, 0x32, 0, 0]),
            Some(FromMcu::Car { id: 0x621, stale: true, data: vec![0x20, 1, 0x14, 0x2E, 2, 0x32, 0, 0] })
        );
        let rds = parse(MSG_RDS, &[2, 0x80, 0, 1, 2, 3, 4, 0x80, 0, 5, 6, 7, 8]);
        assert_eq!(rds, Some(FromMcu::Rds(vec![(0x8000, [1, 2, 3, 4]), (0x8000, [5, 6, 7, 8])])));
    }

    #[test]
    fn version_1_status_means_tx_and_rx_only() {
        match parse(MSG_STATUS, &[1, 1, 0, 0, 0, 0, 0, 0]) {
            Some(FromMcu::Status(s)) => assert_eq!((s.features, s.ncar, s.rds), (FEAT_TX | FEAT_RX, 0, false)),
            other => panic!("{other:?}"),
        }
    }

    #[test]
    fn commands_are_what_bridge_c_expects() {
        assert_eq!(cmd_tx(0x67D, &[0xA1, 0xA2]), (0x72F0, vec![0x06, 0x7D, 2, 0xA1, 0xA2]));
        assert_eq!(cmd_subscribe(&[0x67C]), (0x72F1, vec![1, 0x06, 0x7C]));
        assert_eq!(cmd_car(&[0x621, 0x35B]), (0x72F3, vec![2, 0x06, 0x21, 0x03, 0x5B]));
        assert_eq!(cmd_rds(true), (0x72F4, vec![1]));
        assert_eq!(cmd_status(), (0x72F2, vec![]));
    }

    #[test]
    fn a_stock_mcu_only_ever_gets_status_requests() {
        let t0 = Instant::now();
        let mut s = Session::new(vec![0x67C], vec![0x621], true);
        let mut sent = Vec::new();
        for k in 0..20 {
            sent.extend(s.tick(t0 + Duration::from_millis(500 * k)));
        }
        assert!(sent.iter().all(|(c, _)| *c == CMD_STATUS), "{sent:?}");
        assert!(sent.len() >= 4 && sent.len() <= 6, "every 2 s: {}", sent.len());
        assert!(!s.has(FEAT_CAR));
    }

    #[test]
    fn subscribes_after_a_bap_start_cleared_the_lists() {
        let t0 = Instant::now();
        let mut s = Session::new(vec![0x67C], vec![0x621, 0x35B], true);
        s.tick(t0);
        s.on_msg(&parse(MSG_STATUS, &status_v4(true, 0, 0, false)).unwrap(), t0);
        let out = s.tick(t0 + Duration::from_millis(100));
        let cmds: Vec<u16> = out.iter().map(|(c, _)| *c).collect();
        assert!(cmds.contains(&CMD_SUB) && cmds.contains(&CMD_CAR) && cmds.contains(&CMD_RDS), "{cmds:?}");
        // the MCU took them: nothing more until the next periodic check
        s.on_msg(&parse(MSG_STATUS, &status_v4(true, 1, 2, true)).unwrap(), t0 + Duration::from_millis(200));
        let later: Vec<u16> = (3..20).flat_map(|k| s.tick(t0 + Duration::from_secs(k))).map(|(c, _)| c).collect();
        assert!(later.iter().all(|c| *c == CMD_STATUS), "{later:?}");
    }

    #[test]
    fn rds_is_switched_even_with_the_bap_stack_down() {
        let t0 = Instant::now();
        let mut s = Session::new(vec![0x67C], vec![0x621], true);
        s.tick(t0);
        s.on_msg(&parse(MSG_STATUS, &status_v4(false, 0, 0, false)).unwrap(), t0);
        let cmds: Vec<u16> = s.tick(t0 + Duration::from_millis(100)).iter().map(|(c, _)| *c).collect();
        assert!(cmds.contains(&CMD_RDS) && !cmds.contains(&CMD_SUB) && !cmds.contains(&CMD_CAR), "{cmds:?}");
    }

    // ---- the worker against a stand-in canservice (an extended MCU behind it, or a stock one) ----

    use rcf_lite::{Reader, Server, Service, Writer};
    use std::net::TcpListener;
    use std::sync::Mutex as StdMutex;

    #[derive(Default)]
    struct Mcu {
        extended: bool,
        cmds: Vec<(u16, Vec<u8>)>,
        nsub: u8,
        ncar: u8,
        rds: bool,
        bridge: Option<Arc<McuBridge>>,
    }
    struct FakeCan(StdMutex<Mcu>);
    impl Service for FakeCan {
        fn interface(&self) -> &str {
            can::CAN_SERVICE
        }
        fn call(&self, fn_id: i32, a: &mut Reader, out: &mut Writer) -> std::io::Result<()> {
            if fn_id != SEND_FN_0317 {
                return Err(std::io::Error::other("only SendCanServiceMessage"));
            }
            let id: u16 = a.get()?;
            let d: Vec<u8> = a.get()?;
            let mut m = self.0.lock().unwrap();
            m.cmds.push((id, d.clone()));
            if m.extended {
                match id {
                    CMD_SUB => m.nsub = d[0],
                    CMD_CAR => m.ncar = d[0],
                    CMD_RDS => m.rds = d[0] != 0,
                    CMD_STATUS => {
                        let st = vec![4, 1, m.nsub, 0, 0, 0, 0, 0, 0x1F, 0, 0, m.ncar, m.rds as u8];
                        if let Some(b) = m.bridge.clone() {
                            b.on_service_message(MSG_STATUS, st);
                        }
                    }
                    _ => {}
                }
            }
            out.put(&0i32);
            out.put(&d);
            Ok(())
        }
    }

    type Rig = (Arc<FakeCan>, rcf_lite::ServerHandle, Arc<McuBridge>, Arc<StdMutex<Vec<String>>>);
    fn rig(extended: bool, nav: bool) -> Rig {
        let fake = Arc::new(FakeCan(StdMutex::new(Mcu { extended, ..Default::default() })));
        let l = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = l.local_addr().unwrap().port();
        let server = Arc::new(Server::new().bind(fake.clone())).start(l).unwrap();
        let lines = Arc::new(StdMutex::new(Vec::new()));
        let l2 = lines.clone();
        let cfg = BridgeCfg {
            can_host: "127.0.0.1".into(),
            can_port: port,
            send_fn: SEND_FN_0317,
            car_data: true,
            rds: true,
            tank_l: 55.0,
            cluster_nav: nav,
            nav_units: NavUnits::Car,
            nav_feet: true,
            nav_idle: false,
            nav_linger: Duration::from_millis(400),
        };
        let b = McuBridge::start(cfg, Box::new(move |s| {
            l2.lock().unwrap().push(s.to_string());
            true
        }));
        fake.0.lock().unwrap().bridge = Some(b.clone());
        (fake, server, b, lines)
    }

    fn unhex(s: &str) -> Vec<u8> {
        (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
    }
    fn car_msg(id: u16, data: &str) -> Vec<u8> {
        let d = unhex(data);
        let mut v = vec![(id >> 8) as u8, id as u8, 0, d.len() as u8];
        v.extend(d);
        v
    }

    #[test]
    fn worker_against_an_extended_mcu() {
        let (fake, _server, b, lines) = rig(true, false);
        std::thread::sleep(Duration::from_millis(700));
        {
            let m = fake.0.lock().unwrap();
            let ids: Vec<u16> = m.cmds.iter().map(|(c, _)| *c).collect();
            assert_eq!(ids[0], CMD_STATUS, "{ids:x?}");
            assert!(ids.contains(&CMD_CAR) && ids.contains(&CMD_RDS), "{ids:x?}");
            assert!(!ids.contains(&CMD_SUB), "nothing wants BAP frames yet: {ids:x?}");
            assert!(!ids.contains(&CMD_TX), "{ids:x?}");
            assert_eq!((m.ncar as usize, m.rds), (carframes::IDS.len(), true));
            let car = m.cmds.iter().find(|(c, _)| *c == CMD_CAR).unwrap();
            assert_eq!(car.1, cmd_car(&carframes::IDS).1);
        }
        // the car's frames as the MCU forwards them
        b.on_service_message(MSG_CAR, car_msg(0x621, "2001142e02320000"));
        b.on_service_message(MSG_CAR, car_msg(0x629, "fe1fd681341282fe"));
        b.on_service_message(MSG_CAR, car_msg(0x527, "1001004080808308"));
        b.on_service_message(MSG_CAR, car_msg(0x35B, "00300d7900180280"));
        let mut stale = car_msg(0x621, "2001140a02320000");
        stale[2] = 2; // stale: not used
        b.on_service_message(MSG_CAR, stale);
        std::thread::sleep(Duration::from_millis(400));
        let got = lines.lock().unwrap().clone();
        assert!(got.contains(&"fuel 84 756 0".to_string()), "{got:?}");
        assert!(got.contains(&"temp 14.0".to_string()) && got.contains(&"rpm 844".to_string()), "{got:?}");
        assert!(got.iter().any(|l| l.starts_with("odometer ")), "{got:?}");
        assert!(!got.iter().any(|l| l.starts_with("fuel 18 ")), "a stale frame was used: {got:?}");
        // the engine speed changes: at most one line a second
        for rpm in [0x3500u16, 0x3600, 0x3700] {
            let d = format!("00{:02x}{:02x}7900180280", rpm & 0xFF, rpm >> 8);
            b.on_service_message(MSG_CAR, car_msg(0x35B, &d));
        }
        std::thread::sleep(Duration::from_millis(300));
        let rpms = lines.lock().unwrap().iter().filter(|l| l.starts_with("rpm ")).count();
        assert_eq!(rpms, 1, "{:?}", lines.lock().unwrap());
        b.stop();
    }

    #[test]
    fn worker_against_a_stock_mcu_asks_for_the_status_only() {
        let (fake, _server, b, lines) = rig(false, true);
        std::thread::sleep(Duration::from_millis(2500));
        b.stop();
        let m = fake.0.lock().unwrap();
        assert!(m.cmds.iter().all(|(c, d)| *c == CMD_STATUS && d.is_empty()), "{:x?}", m.cmds);
        assert!((1..=2).contains(&m.cmds.len()), "every 2 s: {}", m.cmds.len());
        assert!(lines.lock().unwrap().is_empty());
    }

    #[test]
    fn the_cluster_gets_route_guidance_through_the_bridge() {
        let (fake, _server, b, _lines) = rig(true, true);
        let tx_frames = |fake: &FakeCan| -> Vec<Vec<u8>> {
            fake.0.lock().unwrap().cmds.iter().filter(|(c, d)| *c == CMD_TX && d[..2] == [0x06, 0x7D]).map(|(_, d)| d[3..].to_vec()).collect()
        };
        let cluster = |b: &McuBridge, frames: Vec<Vec<u8>>| {
            for f in frames {
                let mut v = vec![0x06, 0x7C, f.len() as u8];
                v.extend(f);
                b.on_service_message(MSG_FRAME, v);
            }
        };
        let reset = vec![0x0C, 0x82, 3, 0, 0x32, 0, 3, 0];
        let guidance = NavInput {
            active: true,
            maneuver: Some(2),
            side: Some(navsd::Side::Right),
            dist_m: Some(250),
            dest_m: Some(12_300),
            time_s: Some(1020),
            road: "Main Street".into(),
            ..Default::default()
        };
        std::thread::sleep(Duration::from_millis(500));
        {
            let m = fake.0.lock().unwrap();
            assert_eq!(m.nsub, 1, "subscribed to 0x67C");
            let sub = m.cmds.iter().find(|(c, _)| *c == CMD_SUB).unwrap();
            assert_eq!(sub.1, vec![1, 0x06, 0x7C]);
        }
        assert!(tx_frames(&fake).is_empty(), "no guidance, nothing on the bus: the cluster has no navigation page");
        // the phone starts guiding: the server goes on the bus with a Reset
        b.nav(guidance.clone());
        std::thread::sleep(Duration::from_millis(300));
        let first = tx_frames(&fake);
        assert_eq!(first.first(), Some(&reset), "the Reset first: {first:02x?}");
        // the cluster asks for everything
        cluster(&b, crate::bap::encode(crate::bap::GET, 0x32, 1, &[], 0, false));
        std::thread::sleep(Duration::from_millis(300));
        let all = tx_frames(&fake);
        let new = &all[first.len()..];
        assert_eq!((new[0][0], new[0][2], new[0][3]), (0x80, 0x4C, 0x81), "StatusAll (with the route): {new:02x?}");
        // the cluster fetches the arrow: turn right
        cluster(&b, crate::bap::encode(crate::bap::GET, 0x32, 0x16, &[0, 0, 3], 0, false));
        std::thread::sleep(Duration::from_millis(300));
        let all2 = tx_frames(&fake);
        assert!(all2[all.len()..].iter().any(|f| f[..8] == [0x80, 0x07, 0x4C, 0x96, 0, 0, 1, 0x0D]), "{:02x?}", &all2[all.len()..]);
        // an ignition cycle: the MCU drops the subscription, the server starts over with a Reset
        fake.0.lock().unwrap().nsub = 0;
        b.poke(); // a status at most every 2 s, even when poked (a refusal burst must not flood canservice)
        std::thread::sleep(Duration::from_millis(1800));
        let all3 = tx_frames(&fake);
        assert!(all3[all2.len()..].contains(&reset), "{:02x?}", &all3[all2.len()..]);
        assert_eq!(fake.0.lock().unwrap().nsub, 1, "subscribed again");
        // guidance ends: RG_Status off, then (rig: 400 ms later) the server leaves the bus
        b.nav(NavInput::default());
        std::thread::sleep(Duration::from_millis(250));
        let all4 = tx_frames(&fake);
        assert!(all4[all3.len()..].contains(&vec![0x4C, 0x91, 0x00]), "RG_Status off: {:02x?}", &all4[all3.len()..]);
        std::thread::sleep(Duration::from_millis(600));
        let gone = tx_frames(&fake).len();
        std::thread::sleep(Duration::from_millis(1500));
        assert_eq!(tx_frames(&fake).len(), gone, "no heartbeats once off the bus");
        // a new route: on the bus again, from a Reset
        b.nav(guidance);
        std::thread::sleep(Duration::from_millis(300));
        let all5 = tx_frames(&fake);
        assert_eq!(all5.get(gone), Some(&reset), "{:02x?}", &all5[gone..]);
        b.stop();
    }

    #[test]
    fn navigation_frames_keep_under_the_rate_limit() {
        let (fake, _server, b, _lines) = rig(true, true);
        std::thread::sleep(Duration::from_millis(300));
        let t0 = Instant::now();
        // a burst: many changes at once (each change is several frames)
        for d in 0..30u32 {
            b.nav(NavInput { active: true, maneuver: Some(1 + d % 2), dist_m: Some(900 - d * 20), road: format!("Street {d}"), ..Default::default() });
        }
        std::thread::sleep(Duration::from_millis(1000));
        let n = fake.0.lock().unwrap().cmds.iter().filter(|(c, _)| *c == CMD_TX).count();
        let secs = t0.elapsed().as_secs_f64() + 0.3;
        assert!(n as f64 <= NAV_BURST + 1.0 + NAV_RATE * secs, "{n} frames in {secs:.2} s");
        b.stop();
    }
}
