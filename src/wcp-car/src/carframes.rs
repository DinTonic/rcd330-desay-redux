// SPDX-License-Identifier: GPL-3.0-or-later
//
// The car's own frames on the radio's CAN (a PQ car), as the MCU bridge forwards them (0x73F3,
// mcubridge.rs). Decoded against the cluster, VCDS and the cluster's unit switch in a car.
//
//   0x621  byte 3 = litres in the tank (46 = VCDS); bit 7 possibly the low-fuel warning (unconfirmed)
//   0x35B  bytes 1-2 LE / 4 = rpm; byte 3 * 0.75 - 48 = coolant C
//   0x527  byte 5 / 2 - 50 = the outside temperature the cluster shows (confirmed); byte 6 unfiltered?
//   0x629  bytes 0-1 current consumption; bytes 2-3 range; bytes 4-6 odometer (20 bits, unit bits 6-7
//          of byte 6)
//   0x62B  trip memory "since start": consumption, distance, minutes, average speed (16-bit LE each)
//   0x62D  trip memory "long term": the same layout
//   0x60E  byte 0: the unit settings (05 miles + mpg, 08 km + l/100 km, 00 km + km/l)
//   0x555  byte 7 maybe oil C (raw - 60), unconfirmed: logged only
// Fields: distance, range and speed carry a unit in bits 14-15 (01 km or km/h, 10 miles or mph) and the
// value in bits 0-13 (0x3FFF: invalid). Consumption carries a code in bits 12-15 (0 l/100 km, 1
// distance per volume: km/l with km, mpg with miles; 8 l/h, at a standstill) and the value in bits
// 0-11, in tenths (0xFFE/0xFFF: invalid). UK and US gallons are not flagged on the bus: a setting.

#![allow(dead_code)]

pub const IDS: [u16; 8] = [0x621, 0x35B, 0x60E, 0x527, 0x629, 0x62B, 0x62D, 0x555];
const KM_PER_MILE: f64 = 1.609344;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Dist {
    Km(f64),
    Miles(f64),
}

impl Dist {
    pub fn km(self) -> f64 {
        match self {
            Dist::Km(v) => v,
            Dist::Miles(v) => v * KM_PER_MILE,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Consumption {
    L100km(f64),
    KmPerL(f64),
    Mpg(f64), // gallons per the car's setting (not on the bus)
    LPerH(f64),
}

impl Consumption {
    /// In l/100 km (None for l/h, which is a standstill reading).
    pub fn l100km(self, uk_gallons: bool) -> Option<f64> {
        match self {
            Consumption::L100km(v) => Some(v),
            Consumption::KmPerL(v) if v > 0.0 => Some(100.0 / v),
            Consumption::Mpg(v) if v > 0.0 => Some(if uk_gallons { 282.481 } else { 235.215 } / v),
            _ => None,
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Trip {
    pub consumption: Option<Consumption>,
    pub distance: Option<Dist>,
    pub minutes: Option<u16>,
    pub speed: Option<Dist>, // per hour
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct CarData {
    pub fuel_l: Option<u8>,
    pub fuel_low_bit: Option<bool>, // unconfirmed
    pub rpm: Option<f64>,
    pub coolant_c: Option<f64>,
    pub outside_c: Option<f64>,
    pub current: Option<Consumption>,
    pub range: Option<Dist>,
    pub odometer: Option<Dist>,
    pub since_start: Trip,
    pub long_term: Trip,
    pub units: Option<u8>,
    pub oil_raw: Option<u8>, // unconfirmed
}

fn le16(d: &[u8], i: usize) -> Option<u16> {
    Some(u16::from_le_bytes([*d.get(i)?, *d.get(i + 1)?]))
}

/// bits 14-15 unit, bits 0-13 value.
fn dist_field(v: u16) -> Option<Dist> {
    let x = v & 0x3FFF;
    if x == 0x3FFF {
        return None;
    }
    match v >> 14 {
        1 => Some(Dist::Km(x as f64)),
        2 => Some(Dist::Miles(x as f64)),
        _ => None,
    }
}

/// bits 12-15 code, bits 0-11 tenths. `miles`: the distance unit, which tells km/l from mpg.
fn consumption_field(v: u16, miles: bool) -> Option<Consumption> {
    let x = v & 0xFFF;
    if x >= 0xFFE {
        return None;
    }
    let t = x as f64 / 10.0;
    match v >> 12 {
        0 => Some(Consumption::L100km(t)),
        1 if miles => Some(Consumption::Mpg(t)),
        1 => Some(Consumption::KmPerL(t)),
        8 => Some(Consumption::LPerH(t)),
        _ => None,
    }
}

fn trip(d: &[u8]) -> Trip {
    let dist = le16(d, 2).and_then(dist_field);
    let miles = matches!(dist, Some(Dist::Miles(_))) || le16(d, 2).is_some_and(|v| v >> 14 == 2);
    Trip {
        consumption: le16(d, 0).and_then(|v| consumption_field(v, miles)),
        distance: dist,
        minutes: le16(d, 4),
        speed: le16(d, 6).and_then(dist_field),
    }
}

impl CarData {
    /// Takes one forwarded frame. Returns false for an ID this does not know.
    pub fn feed(&mut self, id: u16, d: &[u8]) -> bool {
        match id {
            0x621 if d.len() >= 4 => {
                self.fuel_l = Some(d[3] & 0x7F);
                self.fuel_low_bit = Some(d[3] & 0x80 != 0);
            }
            0x35B if d.len() >= 4 => {
                self.rpm = le16(d, 1).map(|v| v as f64 / 4.0);
                self.coolant_c = Some(d[3] as f64 * 0.75 - 48.0);
            }
            0x527 if d.len() >= 6 => self.outside_c = Some(d[5] as f64 / 2.0 - 50.0),
            0x629 if d.len() >= 7 => {
                let range = le16(d, 2).and_then(dist_field);
                let miles = le16(d, 2).is_some_and(|v| v >> 14 == 2);
                self.current = le16(d, 0).and_then(|v| consumption_field(v, miles));
                self.range = range;
                let odo = d[4] as u32 | (d[5] as u32) << 8 | ((d[6] & 0x0F) as u32) << 16;
                self.odometer = match d[6] >> 6 {
                    1 => Some(Dist::Km(odo as f64)),
                    2 => Some(Dist::Miles(odo as f64)),
                    _ => None,
                };
            }
            0x62B if d.len() >= 8 => self.since_start = trip(d),
            0x62D if d.len() >= 8 => self.long_term = trip(d),
            0x60E if !d.is_empty() => self.units = Some(d[0]),
            0x555 if d.len() >= 8 => self.oil_raw = Some(d[7]),
            _ => return false,
        }
        true
    }

    /// Whether the car is set to miles: the odometer's or the range's unit bits (0x629), else the
    /// settings byte (0x60E: 05 miles, 08 or 00 km). None before either is known.
    pub fn imperial(&self) -> Option<bool> {
        match self.odometer.or(self.range) {
            Some(Dist::Miles(_)) => return Some(true),
            Some(Dist::Km(_)) => return Some(false),
            None => {}
        }
        match self.units {
            Some(0x05) => Some(true),
            Some(0x08 | 0x00) => Some(false),
            _ => None,
        }
    }

    /// The car-data lines (carfile.rs; the Android Auto add-on's receiver reads the same lines):
    ///   fuel <percent> <range_km> <low 0|1>   (FuelLevel; low: under 10 % of the tank)
    ///   odometer <km> [trip km]               (Odometer; the trip: the "since start" memory)
    ///   temp <C>                              (EnvironmentConditions, the outside temperature)
    ///   rpm <n>                               (RPM)
    pub fn receiver_lines(&self, tank_l: f64) -> Vec<String> {
        let mut out = Vec::new();
        if let Some(l) = self.fuel_l.filter(|&l| l > 0) {
            let pct = (l as f64 * 100.0 / tank_l).round().clamp(0.0, 100.0) as u32;
            let range = self.range.map(|r| r.km().round() as i64).unwrap_or(-1);
            out.push(format!("fuel {pct} {range} {}", (pct < 10) as u8));
        }
        if let Some(o) = self.odometer {
            match self.since_start.distance {
                Some(t) => out.push(format!("odometer {:.0} {:.1}", o.km(), t.km())),
                None => out.push(format!("odometer {:.0}", o.km())),
            }
        }
        if let Some(t) = self.outside_c {
            out.push(format!("temp {t:.1}"));
        }
        if let Some(r) = self.rpm {
            out.push(format!("rpm {r:.0}"));
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn unhex(s: &str) -> Vec<u8> {
        (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
    }

    #[test]
    fn fuel_rpm_coolant_and_outside_temperature_from_the_car() {
        let mut c = CarData::default();
        assert!(c.feed(0x621, &unhex("2001142e02320000")));
        assert!(c.feed(0x35B, &unhex("00300d7900180280")));
        assert!(c.feed(0x527, &unhex("1001004080808308")));
        assert_eq!(c.fuel_l, Some(46));
        assert_eq!(c.rpm, Some(844.0));
        assert_eq!(c.coolant_c, Some(42.75));
        assert_eq!(c.outside_c, Some(14.0)); // what the cluster showed
    }

    #[test]
    fn range_and_trip_memories_in_miles_and_after_the_switch_to_km() {
        let mut c = CarData::default();
        // miles + mpg (UK); the odometer bytes are synthetic
        c.feed(0x629, &unhex("fe1fd681341282fe"));
        c.feed(0x62D, &unhex("ae1112824d061380"));
        c.feed(0x62B, &unhex("fe1f00806400ffbf"));
        assert_eq!(c.range, Some(Dist::Miles(470.0)));
        assert_eq!(c.current, None); // stationary: invalid in mpg
        assert_eq!(c.odometer, Some(Dist::Miles((0x021234) as f64)));
        let lt = &c.long_term;
        assert_eq!((lt.consumption, lt.distance, lt.minutes, lt.speed),
                   (Some(Consumption::Mpg(43.0)), Some(Dist::Miles(530.0)), Some(0x064d), Some(Dist::Miles(19.0))));
        assert_eq!((c.since_start.distance, c.since_start.consumption, c.since_start.speed),
                   (Some(Dist::Miles(0.0)), None, None));
        // the same car after switching to km and l/100 km (current consumption shows l/h at idle)
        c.feed(0x629, &unhex("0880f842341243fe"));
        c.feed(0x62D, &unhex("410055434d062040"));
        assert_eq!(c.range, Some(Dist::Km(760.0)));
        assert_eq!(c.current, Some(Consumption::LPerH(0.8)));
        assert_eq!(c.odometer, Some(Dist::Km((0x031234) as f64)));
        assert_eq!((c.long_term.consumption, c.long_term.distance, c.long_term.speed),
                   (Some(Consumption::L100km(6.5)), Some(Dist::Km(853.0)), Some(Dist::Km(32.0))));
        // km/l with km
        c.feed(0x62D, &unhex("981055434e062040"));
        assert_eq!(c.long_term.consumption, Some(Consumption::KmPerL(15.2)));
    }

    #[test]
    fn every_consumption_reading_is_the_same_6_57_l_per_100_km() {
        for (v, uk) in [(Consumption::Mpg(43.0), true), (Consumption::Mpg(35.8), false), (Consumption::KmPerL(15.2), true)] {
            let l = v.l100km(uk).unwrap();
            assert!((l - 6.57).abs() < 0.05, "{v:?} -> {l}");
        }
    }

    #[test]
    fn lines_for_the_receiver() {
        let mut c = CarData::default();
        c.feed(0x621, &unhex("2001142e02320000"));
        c.feed(0x629, &unhex("fe1fd681341282fe"));
        c.feed(0x527, &unhex("1001004080808308"));
        c.feed(0x35B, &unhex("00300d7900180280"));
        let lines = c.receiver_lines(55.0);
        assert_eq!(lines[0], "fuel 84 756 0"); // 46 of 55 l; 470 mi
        assert!(lines.contains(&"temp 14.0".to_string()) && lines.contains(&"rpm 844".to_string()), "{lines:?}");
        assert!(lines.iter().any(|l| l.starts_with("odometer ")));
    }

    #[test]
    fn a_zero_fuel_reading_at_cluster_start_is_not_sent() {
        let mut c = CarData::default();
        c.feed(0x621, &unhex("0001140000320000"));
        assert!(c.receiver_lines(55.0).iter().all(|l| !l.starts_with("fuel")));
    }
}
