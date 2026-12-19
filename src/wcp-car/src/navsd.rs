// SPDX-License-Identifier: GPL-3.0-or-later
//
// The cluster's route guidance: the FSG side of BAP Navigation_SD (LSG 0x32) in data format 3.0, the
// one a PQ cluster speaks (the RNS 315's layouts). The Rust port of a Python reference server whose
// "pq" format drew arrows, distances, the bargraph and roundabout exits in a car's cluster. The test
// vectors are that server's frames.
//
// Frames travel through the radio MCU's bridge (mcubridge.rs): ours go out on 0x67D, the cluster's
// come in from 0x67C. The protocol is the stock VW BAP stack's:
//   - at start, a Reset on BAP_Config;
//   - Get is answered with Status; GetAll with StatusAll on fct 1 (every property in function order,
//     the Int8 / fixed ones raw, every byte sequence as a 16-bit LE length and its bytes);
//   - ManeuverDescriptor (0x16) is an array: a change is announced with ChangedArray (opcode 3, its
//     3-byte header) and the cluster's GetArray is answered with StatusArray, the whole array;
//   - when nothing went out for 1 s, one HeartbeatStatus, the next property in turn;
//   - a request for a function it does not have gets no answer.
//
// The input is neutral: a ManeuverType (iAP2 route guidance's maneuver list, which livi-aa-stack's
// bridge also maps Android Auto's turn events to), a turn side, the roundabout angle or exit, and
// distances. So the same server takes CarPlay and (in the Android Auto add-on) Android Auto.

#![allow(dead_code)]

use std::collections::{BTreeMap, VecDeque};
use std::time::Duration;

use crate::bap;

pub const LSG: u8 = 0x32;
pub const TX_ID: u16 = 0x67D;
pub const RX_ID: u16 = 0x67C;

const GETALL: u8 = 1;
const BAP_CONFIG: u8 = 2;
const FUNCTION_LIST: u8 = 3;
const HEARTBEAT: u8 = 4;
const OP_STATE: u8 = 0x0F;
const COMPASS: u8 = 0x10;
const RG_STATUS: u8 = 0x11;
const DIST_NEXT: u8 = 0x12;
const POSITION: u8 = 0x13;
const TURN_TO: u8 = 0x14;
const DIST_TIME: u8 = 0x15;
const MANEUVER: u8 = 0x16; // an array in data format 3.0

const FUNCTIONS: [u8; 12] = [GETALL, BAP_CONFIG, FUNCTION_LIST, HEARTBEAT, OP_STATE, COMPASS, RG_STATUS, DIST_NEXT, POSITION, TURN_TO, DIST_TIME, MANEUVER];
const RAW: [u8; 5] = [BAP_CONFIG, HEARTBEAT, OP_STATE, COMPASS, RG_STATUS]; // raw in StatusAll
const SEGMENTED: [u8; 7] = [GETALL, FUNCTION_LIST, DIST_NEXT, POSITION, TURN_TO, DIST_TIME, MANEUVER];
const UPDATE_ORDER: [u8; 8] = [OP_STATE, COMPASS, RG_STATUS, TURN_TO, POSITION, DIST_NEXT, DIST_TIME, MANEUVER];
const STRING_MAX: usize = 74; // BSeq 75: a length byte and up to 74 bytes
const ARRAY_MAX: usize = 63;
const SIDESTREETS_MAX: usize = 16;

// ManeuverDescriptor MainElement (catalogue 13.2.1); PQ draws up to 0x1F.
pub const NO_SYMBOL: u8 = 0x00;
pub const ARRIVED: u8 = 0x03;
pub const FOLLOW: u8 = 0x0B;
pub const TURN: u8 = 0x0D;
pub const MAINROAD: u8 = 0x0E;
pub const EXIT_RIGHT: u8 = 0x0F;
pub const EXIT_LEFT: u8 = 0x10;
pub const FORK2: u8 = 0x13;
pub const ROUNDABOUT_RIGHT: u8 = 0x15;
pub const ROUNDABOUT_LEFT: u8 = 0x16;
pub const UTURN: u8 = 0x19;
// Direction: 360/256 per step, counter-clockwise from straight ahead.
pub const STRAIGHT: u8 = 0x00;
pub const LEFT: u8 = 0x40;
pub const RIGHT: u8 = 0xC0;

pub const METER: u8 = 0;
pub const KILOMETER: u8 = 1;
pub const YARD: u8 = 2;
pub const FEET: u8 = 3;
pub const MILE: u8 = 4;

/// A BAP string: a length byte, then UTF-8 cut to `limit` bytes on a character boundary. Control
/// characters other than LF (the element separator) become spaces.
fn string(s: &str, limit: usize) -> Vec<u8> {
    let clean: String = s.chars().map(|c| if c != '\n' && c < ' ' { ' ' } else { c }).collect();
    let mut cut = clean.len().min(limit);
    while !clean.is_char_boundary(cut) {
        cut -= 1;
    }
    let mut v = vec![cut as u8];
    v.extend_from_slice(&clean.as_bytes()[..cut]);
    v
}

fn function_list(fcts: &[u8]) -> Vec<u8> {
    let mut b = vec![0u8; 8];
    for &f in fcts {
        b[(f / 8) as usize] |= 0x80 >> (f % 8);
    }
    b
}

/// What the cluster should show. Distances are (value x 10, unit) as the cluster draws them.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Guidance {
    pub active: bool,
    pub maneuvers: Vec<(u8, u8, u8)>, // MainElement, Direction, Z_LevelGuidance
    pub distance: Option<(i32, u8)>,
    pub bargraph: Option<u8>, // 0-100 %
    pub street: String,
    pub signpost: String,
    pub dest_distance: Option<(i32, u8)>,
    pub dest_minutes: Option<u32>,
}

fn dist_next(d: Option<(i32, u8)>, bargraph: Option<u8>) -> Vec<u8> {
    let Some((v, unit)) = d else {
        let mut b = (-1i32).to_le_bytes().to_vec();
        b.extend_from_slice(&[0xFF, 0, 0]);
        return b;
    };
    let mut b = v.to_le_bytes().to_vec();
    match bargraph {
        Some(p) => b.extend_from_slice(&[unit, 1, ((p.min(100) as u32 * 255 + 50) / 100) as u8]),
        None => b.extend_from_slice(&[unit, 0, 0]),
    }
    b
}

fn dist_time(dest: Option<(i32, u8)>, minutes: Option<u32>) -> Vec<u8> {
    let (v, unit) = dest.unwrap_or((-1, 0));
    let mut b = v.to_le_bytes().to_vec();
    b.push(unit);
    match minutes {
        None => b.extend_from_slice(&[0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]),
        Some(m) => b.extend_from_slice(&[0, (m % 60) as u8, (m / 60).min(254) as u8, 0xFF, 0xFF, 0xFF]),
    }
    b
}

/// The array's data: header [00, start 00, count], then per record MainElement, Direction,
/// Z_Level, sidestreets (none). One empty record clears.
fn maneuvers(recs: &[(u8, u8, u8)]) -> Vec<u8> {
    let recs: Vec<(u8, u8, u8)> = recs.iter().copied().filter(|r| r.0 != NO_SYMBOL).take(3).collect();
    let recs = if recs.is_empty() { vec![(NO_SYMBOL, 0, 0)] } else { recs };
    let mut body = Vec::new();
    for (main, dir, z) in &recs {
        let main = if *main <= 0x1F { *main } else { FOLLOW };
        if 3 + body.len() + 4 > ARRAY_MAX {
            break;
        }
        body.extend_from_slice(&[main, *dir, *z, 0]);
    }
    let mut v = vec![0, 0, recs.len() as u8];
    v.extend(body);
    v
}

impl Guidance {
    fn properties(&self) -> Vec<(u8, Vec<u8>)> {
        let on = self.active;
        let turn_to = if on {
            let text: Vec<&str> = [self.street.as_str(), self.signpost.as_str()].into_iter().filter(|t| !t.is_empty()).collect();
            string(&text.join("\n"), STRING_MAX)
        } else {
            string("", STRING_MAX)
        };
        vec![
            (OP_STATE, vec![0]),
            (COMPASS, vec![0xFF, 0xFF, 0xFF]),
            (RG_STATUS, vec![on as u8]),
            (POSITION, string("", STRING_MAX)),
            (TURN_TO, turn_to),
            (DIST_NEXT, if on { dist_next(self.distance, self.bargraph) } else { dist_next(None, None) }),
            (DIST_TIME, if on { dist_time(self.dest_distance, self.dest_minutes) } else { dist_time(None, None) }),
            (MANEUVER, if on { maneuvers(&self.maneuvers) } else { maneuvers(&[]) }),
        ]
    }
}

/// The FSG side of LSG 0x32: `feed` takes the cluster's payloads (0x67C), `poll` returns the BAP
/// messages due, each as CAN payloads for 0x67D. Time: any monotonic origin.
pub struct NavSd {
    rx: bap::Reassembler,
    queue: VecDeque<(u8, u8, Vec<u8>)>,
    props: BTreeMap<u8, Vec<u8>>,
    array: Vec<u8>,
    last_tx: Option<Duration>,
    hb_index: usize,
    heartbeat: Duration,
    pub requests: u64,
}

impl NavSd {
    pub fn new() -> Self {
        let mut props = BTreeMap::new();
        props.insert(BAP_CONFIG, vec![3, 0, LSG, 0, 3, 0]); // BAP 3.0, LSG class 0x32, data format 3.0
        props.insert(FUNCTION_LIST, function_list(&FUNCTIONS[1..])); // the RNS leaves GetAll out
        props.insert(HEARTBEAT, vec![10]); // 1000 ms
        let mut me = NavSd {
            rx: bap::Reassembler::new(),
            queue: VecDeque::new(),
            props,
            array: Vec::new(),
            last_tx: None,
            hb_index: 0,
            heartbeat: Duration::from_millis(1000),
            requests: 0,
        };
        for (f, v) in Guidance::default().properties() {
            if f == MANEUVER {
                me.array = v;
            } else {
                me.props.insert(f, v);
            }
        }
        me
    }

    fn put(&mut self, op: u8, fct: u8, data: Vec<u8>) {
        if op == bap::STATUS {
            self.queue.retain(|q| !(q.0 == bap::STATUS && q.1 == fct));
        }
        let item = (op, fct, data);
        if !self.queue.contains(&item) {
            self.queue.push_back(item);
        }
    }

    /// What a booting FSG sends: Reset on BAP_Config.
    pub fn start(&mut self) {
        let c = self.props[&BAP_CONFIG].clone();
        self.put(bap::RESET, BAP_CONFIG, c);
    }

    fn status_all(&self) -> Vec<u8> {
        let mut out = Vec::new();
        for (f, v) in &self.props {
            if RAW.contains(f) {
                out.extend_from_slice(v);
            } else {
                out.extend_from_slice(&(v.len() as u16).to_le_bytes());
                out.extend_from_slice(v);
            }
        }
        out
    }

    /// New guidance: Status for every property that changed (the switches first); a changed array
    /// is announced with ChangedArray.
    pub fn set_guidance(&mut self, g: &Guidance) {
        let new: BTreeMap<u8, Vec<u8>> = g.properties().into_iter().collect();
        for f in UPDATE_ORDER {
            let v = &new[&f];
            if f == MANEUVER {
                if *v != self.array {
                    self.array = v.clone();
                    let head = v[..3].to_vec();
                    self.put(bap::HEARTBEAT, f, head); // opcode 3 on an array: ChangedArray
                }
            } else if self.props.get(&f) != Some(v) {
                self.props.insert(f, v.clone());
                self.put(bap::STATUS, f, v.clone());
            }
        }
    }

    /// One payload from the cluster. Returns the request when one completed.
    pub fn feed(&mut self, payload: &[u8]) -> Option<bap::Msg> {
        let m = self.rx.feed(payload)?;
        if m.lsg != LSG {
            return None;
        }
        self.requests += 1;
        if m.op == bap::GET && m.fct == MANEUVER {
            let a = self.array.clone(); // GetArray: the whole array, whatever its header asks (as the RNS)
            self.put(bap::STATUS, MANEUVER, a);
        } else if m.op == bap::GET && m.data.is_empty() {
            if m.fct == GETALL {
                let all = self.status_all();
                self.put(bap::STATUS, GETALL, all);
            } else if let Some(v) = self.props.get(&m.fct).cloned() {
                self.put(bap::STATUS, m.fct, v);
            }
        }
        Some(m)
    }

    pub fn poll(&mut self, now: Duration) -> Vec<Vec<Vec<u8>>> {
        let mut out = Vec::new();
        while let Some((op, fct, data)) = self.queue.pop_front() {
            out.push(bap::encode(op, LSG, fct, &data, 0, SEGMENTED.contains(&fct)));
        }
        if out.is_empty() && self.last_tx.is_some_and(|t| now.saturating_sub(t) >= self.heartbeat) {
            let props: Vec<u8> = self.props.keys().copied().collect();
            let f = props[self.hb_index % props.len()];
            self.hb_index += 1;
            out.push(bap::encode(bap::HEARTBEAT, LSG, f, &self.props[&f], 0, SEGMENTED.contains(&f)));
        }
        if !out.is_empty() {
            self.last_tx = Some(now);
        }
        out
    }
}

// ---- the input: neutral route guidance ----------------------------------------------------------

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Side {
    Left,
    Right,
}

/// Route guidance as the phone gives it. `maneuver` is iAP2 route guidance's ManeuverType
/// (livi-aa-stack nav_maneuver.rs: 1 left turn, 2 right turn, 28-46 roundabout exit 1-19, ...).
/// `side` is the side of the turn as Android Auto gives it: for a U-turn, the way it turns; for a
/// roundabout, Left = clockwise (left-hand traffic). Display distance: Android Auto's (value x 1000,
/// unit 1 m, 2-3 km, 4-5 mi, 6 ft, 7 yd), else metres.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct NavInput {
    pub active: bool,
    pub maneuver: Option<u32>,
    pub side: Option<Side>,
    pub angle: Option<u32>,
    pub exit: Option<u32>,
    pub dist_m: Option<u32>,
    pub display_e3: Option<u32>,
    pub display_unit: Option<u32>,
    pub dest_m: Option<u32>,
    pub time_s: Option<u32>,
    pub road: String,
}

impl NavInput {
    /// `nav <active> <maneuver> <side l|r> <angle> <exit> <dist_m> <display_e3> <display_unit>
    /// <dest_m> <time_s>\t<road>`, `-` for nothing; the road may hold spaces.
    pub fn parse(rest: &str) -> Option<NavInput> {
        let (nums, road) = rest.split_once('\t').unwrap_or((rest, ""));
        let w: Vec<&str> = nums.split_whitespace().collect();
        if w.len() != 10 {
            return None;
        }
        let num = |i: usize| -> Option<Option<u32>> {
            match w[i] {
                "-" => Some(None),
                v => v.parse::<u32>().ok().map(Some),
            }
        };
        Some(NavInput {
            active: match w[0] {
                "1" => true,
                "0" => false,
                _ => return None,
            },
            maneuver: num(1)?,
            side: match w[2] {
                "l" => Some(Side::Left),
                "r" => Some(Side::Right),
                "-" => None,
                _ => return None,
            },
            angle: num(3)?,
            exit: num(4)?,
            dist_m: num(5)?,
            display_e3: num(6)?,
            display_unit: num(7)?,
            dest_m: num(8)?,
            time_s: num(9)?,
            road: road.chars().filter(|c| !c.is_control()).collect::<String>().trim().to_string(),
        })
    }

    pub fn line(&self) -> String {
        let o = |v: Option<u32>| v.map_or("-".to_string(), |v| v.to_string());
        format!(
            "nav {} {} {} {} {} {} {} {} {} {}\t{}",
            self.active as u8,
            o(self.maneuver),
            match self.side {
                Some(Side::Left) => "l",
                Some(Side::Right) => "r",
                None => "-",
            },
            o(self.angle),
            o(self.exit),
            o(self.dist_m),
            o(self.display_e3),
            o(self.display_unit),
            o(self.dest_m),
            o(self.time_s),
            self.road
        )
    }

    fn imperial(&self) -> bool {
        matches!(self.display_unit, Some(4..=7))
    }
}

/// (MainElement, Direction, Z_LevelGuidance) for a maneuver. As navsd.py's aa_arrow, from
/// AAtoKombi's car tests: Direction 0x80 is not drawn on the monochrome cluster, so a U-turn points
/// left or right; a roundabout points along the exit (angle 180 = straight across), or by the exit
/// number when there is no angle (1 right, 2 straight, 3 left).
pub fn arrow(maneuver: u32, side: Option<Side>, angle: Option<u32>, exit: Option<u32>) -> (u8, u8, u8) {
    let by_side = |mag: u8| match side {
        Some(Side::Left) => mag,
        Some(Side::Right) => mag.wrapping_neg(),
        None => STRAIGHT,
    };
    let roundabout = |angle: Option<u32>, exit: Option<u32>| {
        let angle = match (angle.filter(|&a| a > 0), exit) {
            (Some(a), _) => Some(a),
            (None, Some(n)) if n >= 1 => Some((90 + (n - 1) * 90).min(315)),
            _ => None,
        };
        let d = match angle {
            Some(a) if (1..=360).contains(&a) => (((a as i32 - 180) * 256 / 360) & 0xFF) as u8,
            _ => STRAIGHT,
        };
        if side == Some(Side::Left) { (ROUNDABOUT_LEFT, d.wrapping_neg(), 0) } else { (ROUNDABOUT_RIGHT, d, 0) }
    };
    match maneuver {
        1 => (TURN, LEFT, 0),
        2 => (TURN, RIGHT, 0),
        20 => (TURN, LEFT, 0),  // end of road, left
        21 => (TURN, RIGHT, 0), // end of road, right
        47 => (TURN, 0x60, 0),  // sharp left
        48 => (TURN, 0xA0, 0),  // sharp right
        49 => (TURN, 0x20, 0),  // slight left
        50 => (TURN, 0xE0, 0),  // slight right
        4 | 18 | 26 => (UTURN, if side == Some(Side::Right) { RIGHT } else { LEFT }, 0),
        13 => (FORK2, 0x20, 0), // keep left
        14 => (FORK2, 0xE0, 0), // keep right
        8 => match side {
            Some(Side::Left) => (EXIT_LEFT, 0x20, 0),
            _ => (EXIT_RIGHT, 0xE0, 0),
        },
        22 | 52 => (EXIT_LEFT, 0x20, 0),
        23 | 53 => (EXIT_RIGHT, 0xE0, 0),
        9 => match side {
            Some(Side::Left) => (EXIT_LEFT, 0x20, 0),
            Some(Side::Right) => (EXIT_RIGHT, 0xE0, 0),
            None => (MAINROAD, by_side(0x20), 0),
        },
        6 | 7 => roundabout(angle, exit),
        19 => roundabout(angle.or(Some(315)), None),
        28..=46 => roundabout(angle, exit.or(Some(maneuver - 27))),
        10 | 12 | 24 | 25 | 27 => (ARRIVED, STRAIGHT, 0),
        15 | 17 => (0x2C, STRAIGHT, 0), // ferry: above 0x1F, PQ draws FollowStreet
        _ => (FOLLOW, STRAIGHT, 0),     // no turn, straight, follow, proceed to route, exit ferry, change highway
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UnitSystem {
    Metric,
    Imperial,
}

/// The units the cluster gets. `system` None follows the phone (metric when it says nothing);
/// `feet` false keeps imperial distances in miles below 0.1 mi too, as the RNS 315 did.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Units {
    pub system: Option<UnitSystem>,
    pub feet: bool,
}

impl Units {
    pub const PHONE: Units = Units { system: None, feet: true };
}

const M_PER_MILE: f64 = 1609.344;
const FT_PER_M: f64 = 3.280_84;

/// Metres as the cluster draws them in `sys` (value x 10, unit). Metric: m below 1 km, then km
/// with one decimal (whole km from 10 km on, as the RNS 315). Imperial: miles with one decimal
/// (whole miles from 10 mi on); below 0.1 mi feet, in steps of 50 ft (10 ft below 100 ft), as
/// the phone shows them, or with `feet` false 0.1 mi / 0.0 mi.
pub fn in_units(m: u32, sys: UnitSystem, feet: bool) -> (i32, u8) {
    match sys {
        UnitSystem::Metric if m < 1000 => ((m * 10) as i32, METER),
        UnitSystem::Metric if m < 10_000 => (((m + 50) / 100) as i32, KILOMETER),
        UnitSystem::Metric => (((m + 500) / 1000 * 10) as i32, KILOMETER),
        UnitSystem::Imperial => {
            let mi = m as f64 / M_PER_MILE;
            if mi >= 10.0 {
                ((mi.round() * 10.0) as i32, MILE)
            } else if mi >= 0.095 || !feet {
                ((mi * 10.0).round() as i32, MILE)
            } else {
                let ft = m as f64 * FT_PER_M;
                let step = if ft < 100.0 { 10.0 } else { 50.0 };
                (((ft / step).round() * step * 10.0) as i32, FEET)
            }
        }
    }
}

/// (value x 10, unit) for the maneuver distance: the phone's own rounded figure when it is in the
/// wanted system, else the metres in it. AAtoKombi: raw metres show a tenth of the real distance.
pub fn distance(display_e3: Option<u32>, display_unit: Option<u32>, meters: Option<u32>, units: Units) -> Option<(i32, u8)> {
    let unit = match display_unit {
        Some(1) => Some(METER),
        Some(2 | 3) => Some(KILOMETER),
        Some(4 | 5) => Some(MILE),
        Some(6) => Some(FEET),
        Some(7) => Some(YARD),
        _ => None,
    };
    let phone = unit.map(|u| if matches!(u, MILE | FEET | YARD) { UnitSystem::Imperial } else { UnitSystem::Metric });
    let sys = units.system.or(phone).unwrap_or(UnitSystem::Metric);
    if let (Some(e3), Some(u)) = (display_e3, unit) {
        if phone == Some(sys) && (units.feet || u != FEET) {
            return Some((((e3 + 50) / 100) as i32, u));
        }
    }
    let m = meters?;
    Some(in_units(m, sys, units.feet))
}

/// Turns the phone's guidance into the cluster's, with the bargraph over the last 300 m of an
/// approach (the RNS: remaining / approach length, falling to 0 at the turn).
#[derive(Default)]
pub struct Mapper {
    key: Option<(Option<u32>, String)>,
    last_m: Option<u32>,
    approach: Option<u32>,
}

const APPROACH_M: u32 = 300;

impl Mapper {
    /// In the phone's units.
    pub fn guidance(&mut self, n: &NavInput) -> Guidance {
        self.guidance_in(n, Units::PHONE)
    }

    pub fn guidance_in(&mut self, n: &NavInput, units: Units) -> Guidance {
        if !n.active {
            *self = Mapper::default();
            return Guidance::default();
        }
        let m = n.maneuver.unwrap_or(0);
        let rec = arrow(m, n.side, n.angle, n.exit);
        let arrived = rec.0 == ARRIVED;
        let key = Some((n.maneuver, n.road.clone()));
        if self.key != key || matches!((self.last_m, n.dist_m), (Some(l), Some(d)) if d > l + 50) {
            self.approach = None;
        }
        self.key = key;
        self.last_m = n.dist_m;
        let bargraph = match n.dist_m {
            Some(d) if !arrived && d <= APPROACH_M => {
                let len = *self.approach.get_or_insert(d.max(30));
                Some((d * 100 / len).min(100) as u8)
            }
            _ => None,
        };
        let imperial = match units.system {
            Some(s) => s == UnitSystem::Imperial,
            None => n.imperial(),
        };
        let dest_distance = n.dest_m.map(|m| {
            if imperial {
                ((m as f64 / 160.9344).round() as i32, MILE)
            } else {
                (((m + 50) / 100) as i32, KILOMETER)
            }
        });
        Guidance {
            active: true,
            maneuvers: vec![rec],
            distance: if arrived { None } else { distance(n.display_e3, n.display_unit, n.dist_m, units) },
            bargraph,
            street: n.road.clone(),
            signpost: String::new(),
            dest_distance,
            dest_minutes: n.time_s.map(|s| (s + 30) / 60),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn unhex(s: &str) -> Vec<u8> {
        (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
    }
    fn hex(msgs: &[Vec<Vec<u8>>]) -> Vec<Vec<String>> {
        msgs.iter().map(|m| m.iter().map(|f| f.iter().map(|b| format!("{b:02x}")).collect()).collect()).collect()
    }
    fn want(m: &[&[&str]]) -> Vec<Vec<String>> {
        m.iter().map(|f| f.iter().map(|s| s.to_string()).collect()).collect()
    }
    fn ms(t: u64) -> Duration {
        Duration::from_millis(t)
    }

    // The reference NavSD server (Python, fmt="pq"), the same exchange
    // (scratch navsd_vectors.py): label, time ms, messages.
    const PY: &[(&str, u64, &[&[&str]])] = &[
        ("start", 0, &[&["0c82030032000300"]]),
        ("getall", 100, &[&["80324c8103003200", "c0030008003801fe", "c100000000000a00", "c2ffffff000700ff", "c3ffffffff000001", "c400000100000b00", "c5ffffffff0000ff", "c6ffffffff"]]),
        ("get-config", 200, &[&["4c82030032000300"]]),
        ("guidance", 300, &[&["4c9101"], &["800c4c940b4d6169", "c06e205374726565", "c174"], &["80074c92c4090000", "c0000166"], &["800b4c957b000000", "c001001100ffffff"], &["80033c96000001"]]),
        ("getarray", 400, &[&["80074c960000010d", "c0c00000"]]),
        ("quiet<1s", 1000, &[]),
        ("heartbeat1", 1450, &[&["3c82030032000300"]]),
        ("heartbeat2", 2500, &[&["80083c833801fe00", "c000000000"]]),
        ("roundabout-miles", 2600, &[&["800c4c940b52696e", "c06773747261c39f", "c165"], &["80074c9204000000", "c0040000"], &["800b4c957b000000", "c001001000ffffff"], &["80033c96000001"]]),
        ("off", 2700, &[&["4c9100"], &["80014c9400"], &["80074c92ffffffff", "c0ff0000"], &["800b4c95ffffffff", "c00000ffffffffff"], &["80033c96000001"]]),
        ("unknown-fct", 2800, &[]),
    ];

    #[test]
    fn the_same_frames_as_navsd_py() {
        let mut s = NavSd::new();
        let get = |fct: u8, data: &[u8]| bap::encode(bap::GET, LSG, fct, data, 0, false);
        let mut got = Vec::new();
        s.start();
        got.push(("start", s.poll(ms(0))));
        for f in get(GETALL, &[]) { s.feed(&f); }
        got.push(("getall", s.poll(ms(100))));
        for f in get(BAP_CONFIG, &[]) { s.feed(&f); }
        got.push(("get-config", s.poll(ms(200))));
        // AA turn right (arrow 0x0D, 0xC0), 250 m, bargraph 40 %, 12.3 km, 17 min
        s.set_guidance(&Guidance {
            active: true,
            maneuvers: vec![(TURN, RIGHT, 0)],
            distance: distance(None, None, Some(250), Units::PHONE),
            bargraph: Some(40),
            street: "Main Street".into(),
            signpost: String::new(),
            dest_distance: Some((123, KILOMETER)),
            dest_minutes: Some(17),
        });
        got.push(("guidance", s.poll(ms(300))));
        for f in get(MANEUVER, &[0, 0, 3]) { s.feed(&f); }
        got.push(("getarray", s.poll(ms(400))));
        got.push(("quiet<1s", s.poll(ms(1000))));
        got.push(("heartbeat1", s.poll(ms(1450))));
        got.push(("heartbeat2", s.poll(ms(2500))));
        s.set_guidance(&Guidance {
            active: true,
            maneuvers: vec![arrow(6, Some(Side::Right), Some(270), None)],
            distance: distance(Some(400), Some(4), None, Units::PHONE),
            bargraph: None,
            street: "Ringstraße".into(),
            signpost: String::new(),
            dest_distance: Some((123, KILOMETER)),
            dest_minutes: Some(16),
        });
        got.push(("roundabout-miles", s.poll(ms(2600))));
        s.set_guidance(&Guidance::default());
        got.push(("off", s.poll(ms(2700))));
        for f in get(0x30, &[]) { s.feed(&f); }
        got.push(("unknown-fct", s.poll(ms(2800))));
        for ((label, msgs), (plabel, _, pmsgs)) in got.iter().zip(PY) {
            assert_eq!(label, plabel);
            assert_eq!(hex(msgs), want(pmsgs), "{label}");
        }
    }

    #[test]
    fn arrows_as_navsd_py_draws_them() {
        // navsd.aa_arrow for the AA events the bridge maps to these maneuver types
        assert_eq!(arrow(1, Some(Side::Left), None, None), (TURN, 64, 0));
        assert_eq!(arrow(50, Some(Side::Right), None, None), (TURN, 224, 0));
        assert_eq!(arrow(47, Some(Side::Left), None, None), (TURN, 96, 0));
        assert_eq!(arrow(4, Some(Side::Left), None, None), (UTURN, 64, 0));
        assert_eq!(arrow(4, Some(Side::Right), None, None), (UTURN, 192, 0));
        assert_eq!(arrow(14, Some(Side::Right), None, None), (FORK2, 224, 0));
        assert_eq!(arrow(22, Some(Side::Left), None, None), (EXIT_LEFT, 32, 0));
        assert_eq!(arrow(12, None, None, None), (ARRIVED, 0, 0));
        assert_eq!(arrow(6, Some(Side::Right), None, Some(1)), (ROUNDABOUT_RIGHT, 192, 0));
        assert_eq!(arrow(6, Some(Side::Right), None, Some(3)), (ROUNDABOUT_RIGHT, 64, 0));
        assert_eq!(arrow(6, Some(Side::Left), Some(90), None), (ROUNDABOUT_LEFT, 64, 0));
        // iAP2's own roundabout exits (CarPlay): exit 2 is straight across
        assert_eq!(arrow(29, Some(Side::Right), None, None), (ROUNDABOUT_RIGHT, 0, 0));
    }

    #[test]
    fn the_nav_line_goes_both_ways() {
        let n = NavInput {
            active: true,
            maneuver: Some(2),
            side: Some(Side::Right),
            angle: None,
            exit: None,
            dist_m: Some(250),
            display_e3: Some(250_000),
            display_unit: Some(1),
            dest_m: Some(12_300),
            time_s: Some(1020),
            road: "Main Street".into(),
        };
        assert_eq!(n.line(), "nav 1 2 r - - 250 250000 1 12300 1020\tMain Street");
        assert_eq!(NavInput::parse(&n.line()[4..]), Some(n));
        assert_eq!(NavInput::parse("0 - - - - - - - - -"), Some(NavInput::default()));
        assert_eq!(NavInput::parse("1 2 r"), None);
    }

    #[test]
    fn the_bargraph_runs_over_the_last_300_m() {
        let mut m = Mapper::default();
        let at = |d: u32| NavInput { active: true, maneuver: Some(2), side: Some(Side::Right), dist_m: Some(d), road: "A".into(), ..Default::default() };
        assert_eq!(m.guidance(&at(800)).bargraph, None);
        assert_eq!(m.guidance(&at(250)).bargraph, Some(100)); // the approach starts where it is first seen
        assert_eq!(m.guidance(&at(125)).bargraph, Some(50));
        assert_eq!(m.guidance(&at(0)).bargraph, Some(0));
        // the next maneuver starts its own approach
        let next = NavInput { maneuver: Some(1), road: "B".into(), dist_m: Some(200), ..at(0) };
        assert_eq!(m.guidance(&next).bargraph, Some(100));
        let g = m.guidance(&NavInput { maneuver: Some(12), dist_m: Some(10), ..next.clone() });
        assert_eq!((g.maneuvers[0].0, g.distance, g.bargraph), (ARRIVED, None, None));
        assert_eq!(m.guidance(&NavInput::default()), Guidance::default());
    }

    #[test]
    fn destination_in_the_phones_units() {
        let mut m = Mapper::default();
        let g = m.guidance(&NavInput { active: true, maneuver: Some(5), dest_m: Some(12_345), time_s: Some(89), display_unit: Some(4), display_e3: Some(1500), ..Default::default() });
        assert_eq!(g.dest_distance, Some((77, MILE))); // 7.7 mi
        assert_eq!(g.distance, Some((15, MILE)));
        assert_eq!(g.dest_minutes, Some(1));
        let g = m.guidance(&NavInput { active: true, maneuver: Some(5), dest_m: Some(12_345), ..Default::default() });
        assert_eq!(g.dest_distance, Some((123, KILOMETER)));
    }

    #[test]
    fn strings_are_cut_on_a_character_boundary() {
        assert_eq!(string("ab\tc", 74), vec![4, b'a', b'b', b' ', b'c']);
        let s = "ä".repeat(40); // 80 bytes
        let v = string(&s, 74);
        assert_eq!(v[0], 74);
        assert!(std::str::from_utf8(&v[1..]).is_ok());
        let _ = unhex("00");
    }

    #[test]
    fn distances_follow_the_cars_units() {
        let car = |sys| Units { system: Some(sys), feet: true };
        // the phone says nothing about units (CarPlay without them): the car's system decides
        assert_eq!(distance(None, None, Some(250), Units::PHONE), Some((2500, METER)));
        assert_eq!(distance(None, None, Some(250), car(UnitSystem::Imperial)), Some((2, MILE)));
        assert_eq!(distance(None, None, Some(483), car(UnitSystem::Imperial)), Some((3, MILE)));
        assert_eq!(distance(None, None, Some(20_000), car(UnitSystem::Imperial)), Some((120, MILE)));
        assert_eq!(distance(None, None, Some(25), car(UnitSystem::Imperial)), Some((800, FEET)));
        // the phone in km, the car in miles: converted from the metres
        assert_eq!(distance(Some(1200), Some(2), Some(1200), car(UnitSystem::Imperial)), Some((7, MILE)));
        // the phone in miles and the car in miles: the phone's own figure
        assert_eq!(distance(Some(300), Some(4), Some(500), car(UnitSystem::Imperial)), Some((3, MILE)));
        assert_eq!(distance(Some(500_000), Some(6), Some(152), car(UnitSystem::Imperial)), Some((5000, FEET)));
        // the phone in miles, the car in km
        assert_eq!(distance(Some(300), Some(4), Some(483), car(UnitSystem::Metric)), Some((4830, METER)));
        assert_eq!(distance(None, None, Some(12_345), car(UnitSystem::Metric)), Some((120, KILOMETER)));
        // no feet: miles all the way down, as the RNS 315
        let miles = Units { system: Some(UnitSystem::Imperial), feet: false };
        assert_eq!(distance(None, None, Some(100), miles), Some((1, MILE)));
        assert_eq!(distance(None, None, Some(40), miles), Some((0, MILE)));
        assert_eq!(distance(Some(500_000), Some(6), Some(152), miles), Some((1, MILE)));
    }

    #[test]
    fn the_destination_distance_follows_the_cars_units() {
        let mut m = Mapper::default();
        let n = NavInput { active: true, maneuver: Some(2), dist_m: Some(800), dest_m: Some(16_093), ..Default::default() };
        let g = m.guidance_in(&n, Units { system: Some(UnitSystem::Imperial), feet: true });
        assert_eq!(g.dest_distance, Some((100, MILE)));
        assert_eq!(g.distance, Some((5, MILE)));
        let g = m.guidance_in(&n, Units::PHONE);
        assert_eq!(g.dest_distance, Some((161, KILOMETER)));
        assert_eq!(g.distance, Some((8000, METER)));
    }
}
