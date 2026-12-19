// SPDX-License-Identifier: GPL-3.0-or-later
//
// Fewer lines for events that repeat. A drive logged the same few events dozens of times each (a
// manual gearbox's neutral and drive at every stop, sourcemgr's statuses around every spoken
// prompt, a phone's Bluetooth profiles one by one), which buried the lines that said something
// and filled the card copy. Two ways to fold them:
//   * Tally: the first line of each kind (its key) is logged as it comes. Later ones of a kind
//     already seen go to the debug level only (WCP_CAR_VERBOSE) and are
//     counted; the counts come out in one line a minute while they come, at a session's end and
//     when wcp-car stops: "<what>: 12 more in 60 s (drive x6, neutral x6), the last drive".
//     forget() starts it over (sourcemgr's statuses, at each session's start).
//   * Burst: events that come together (a phone's four profiles connecting) are joined into one
//     line, logged once 2 s pass without another, or once it holds 8.
// Each registers itself at its first event; a ticker thread looks at them every second
// (start_ticker), and flush_all(true) writes out whatever is pending. A Tally's counting is a Fold,
// which a caller with a logger of its own can own and print from itself (the receiver's driving
// status, livi-aa-headless ctl.rs).

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

use crate::log;

const SUMMARY_EVERY: Duration = Duration::from_secs(60);
const BURST_GAP: Duration = Duration::from_secs(2);
const BURST_MAX: usize = 8;
const KINDS_LISTED: usize = 6; // a summary names this many kinds, the most frequent first
const KINDS_KEPT: usize = 128; // kinds remembered as seen; any beyond count as seen

trait Flush: Sync {
    fn flush_at(&self, now: Instant, force: bool) -> Option<String>;
}

static ALL: Mutex<Vec<&'static dyn Flush>> = Mutex::new(Vec::new());
static TICKER: AtomicBool = AtomicBool::new(false);

fn register(f: &'static dyn Flush, registered: &AtomicBool) {
    if !registered.swap(true, Ordering::SeqCst) {
        ALL.lock().unwrap_or_else(|e| e.into_inner()).push(f);
    }
}

/// The summaries and bursts that are due (all of them with `force`), logged.
pub fn flush_all(force: bool) {
    let all: Vec<&'static dyn Flush> = ALL.lock().unwrap_or_else(|e| e.into_inner()).clone();
    let now = Instant::now();
    for f in all {
        if let Some(line) = f.flush_at(now, force) {
            log::logf(log::INFO, line);
        }
    }
}

/// Looks at every Tally and Burst once a second, from a thread of its own (started once).
pub fn start_ticker() {
    if TICKER.swap(true, Ordering::SeqCst) {
        return;
    }
    let _ = std::thread::Builder::new().name("log-fold".into()).spawn(|| loop {
        std::thread::sleep(Duration::from_secs(1));
        flush_all(false);
    });
}

fn lock<T>(m: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

/// The counting behind a Tally, without the logging: the first event of each kind (its key) is
/// new, later ones are counted, and the counts come out as one line once a minute has passed since
/// the first of them: "<what>: 12 more in 60 s (drive x6, neutral x6), the last <event>".
pub struct Fold {
    what: &'static str,
    seen: Vec<String>,
    counts: Vec<(String, u32)>, // repeats since the last summary, by kind, in the order first counted
    since: Option<Instant>,     // the first of them
    last: String,               // the last one, as its caller described it
}

impl Fold {
    /// `what` begins the summary line ("can: transmission").
    pub const fn new(what: &'static str) -> Self {
        Fold { what, seen: Vec::new(), counts: Vec::new(), since: None, last: String::new() }
    }

    /// One event of kind `key`, described as `last` should a summary end with it: whether the kind
    /// is new (its caller logs the event), and a summary that is due (logged ahead of it).
    pub fn note(&mut self, now: Instant, key: &str, last: &str) -> (bool, Option<String>) {
        let summary = self.due(now, false);
        if !self.seen.iter().any(|k| k == key) && self.seen.len() < KINDS_KEPT {
            self.seen.push(key.to_string());
            return (true, summary);
        }
        match self.counts.iter_mut().find(|(k, _)| k == key) {
            Some((_, n)) => *n += 1,
            None => self.counts.push((key.to_string(), 1)),
        }
        self.since.get_or_insert(now);
        self.last = last.to_string();
        (false, summary)
    }

    /// The counts as one line, once a minute has passed since the first of them (or with `force`).
    pub fn due(&mut self, now: Instant, force: bool) -> Option<String> {
        let since = self.since?;
        if !force && now.duration_since(since) < SUMMARY_EVERY {
            return None;
        }
        let total: u32 = self.counts.iter().map(|(_, n)| n).sum();
        let mut kinds = std::mem::take(&mut self.counts);
        kinds.sort_by(|a, b| b.1.cmp(&a.1)); // stable: equal counts keep their order
        let mut listed: Vec<String> = kinds.iter().take(KINDS_LISTED).map(|(k, n)| format!("{k} x{n}")).collect();
        if kinds.len() > KINDS_LISTED {
            listed.push(format!("{} more kinds", kinds.len() - KINDS_LISTED));
        }
        self.since = None;
        Some(format!(
            "{}: {} more in {} s ({}), the last {}",
            self.what,
            total,
            now.duration_since(since).as_secs().max(1),
            listed.join(", "),
            std::mem::take(&mut self.last)
        ))
    }

    /// Start over: each kind is new again. What was counted comes out first.
    pub fn forget(&mut self, now: Instant) -> Option<String> {
        let summary = self.due(now, true);
        self.seen.clear();
        summary
    }
}

/// A Fold of its own, logged: the first line of each kind as it comes, the rest at the debug level
/// only and summed up. A static, registered with the ticker at its first event.
pub struct Tally {
    registered: AtomicBool,
    fold: Mutex<Fold>,
}

impl Tally {
    /// `what` begins the summary line ("can: transmission").
    pub const fn new(what: &'static str) -> Self {
        Tally { registered: AtomicBool::new(false), fold: Mutex::new(Fold::new(what)) }
    }

    /// One event of kind `key`: `line` logged at `level` when the kind is new, else counted (and
    /// logged at the debug level only). True when it was logged.
    pub fn note(&'static self, key: &str, level: i32, line: String) -> bool {
        register(self, &self.registered);
        let (logged, summary) = self.note_at(Instant::now(), key);
        if let Some(s) = summary {
            log::logf(log::INFO, s);
        }
        if logged {
            log::logf(level, line);
        } else if log::verbose() {
            log::logf(log::DEBUG, line);
        }
        logged
    }

    // Whether the event is logged, and a summary that is due before it.
    fn note_at(&self, now: Instant, key: &str) -> (bool, Option<String>) {
        lock(&self.fold).note(now, key, key)
    }

    /// A new session: each kind's first is logged again as it comes. What was counted comes out first.
    pub fn forget(&self) {
        if let Some(s) = self.forget_at(Instant::now()) {
            log::logf(log::INFO, s);
        }
    }

    fn forget_at(&self, now: Instant) -> Option<String> {
        lock(&self.fold).forget(now)
    }
}

impl Flush for Tally {
    fn flush_at(&self, now: Instant, force: bool) -> Option<String> {
        lock(&self.fold).due(now, force)
    }
}

pub struct Burst {
    what: &'static str,
    registered: AtomicBool,
    state: Mutex<BurstState>,
}

struct BurstState {
    items: Vec<String>,
    subject: String,
    first: Option<Instant>,
    last: Option<Instant>,
}

impl Burst {
    /// `what` begins the line ("bt: link events").
    pub const fn new(what: &'static str) -> Self {
        Burst {
            what,
            registered: AtomicBool::new(false),
            state: Mutex::new(BurstState { items: Vec::new(), subject: String::new(), first: None, last: None }),
        }
    }

    /// One event, `item`, about `subject` (named once for a run of items about the same one; ""
    /// for none). The caller logs the event's own line at the debug level.
    pub fn add(&'static self, subject: &str, item: &str) {
        register(self, &self.registered);
        for line in self.add_at(Instant::now(), subject, item).into_iter().flatten() {
            log::logf(log::INFO, line);
        }
    }

    fn add_at(&self, now: Instant, subject: &str, item: &str) -> [Option<String>; 2] {
        let mut st = lock(&self.state);
        let before = if st.last.is_some_and(|t| now.duration_since(t) >= BURST_GAP) { self.take(&mut st) } else { None };
        let text = if !subject.is_empty() && subject != st.subject { format!("{subject} {item}") } else { item.to_string() };
        if !subject.is_empty() {
            st.subject = subject.to_string();
        }
        st.items.push(text);
        st.first.get_or_insert(now);
        st.last = Some(now);
        let full = if st.items.len() >= BURST_MAX { self.take(&mut st) } else { None };
        [before, full]
    }

    fn take(&self, st: &mut BurstState) -> Option<String> {
        if st.items.is_empty() {
            return None;
        }
        let span = match (st.first, st.last) {
            (Some(a), Some(b)) => b.duration_since(a),
            _ => Duration::ZERO,
        };
        let line = format!(
            "{}: {}{}",
            self.what,
            st.items.join(", "),
            if span >= Duration::from_millis(100) { format!(" (over {:.1} s)", span.as_secs_f64()) } else { String::new() }
        );
        st.items.clear();
        st.subject.clear();
        st.first = None;
        st.last = None;
        Some(line)
    }
}

impl Flush for Burst {
    fn flush_at(&self, now: Instant, force: bool) -> Option<String> {
        let mut st = lock(&self.state);
        if !force && !st.last.is_some_and(|t| now.duration_since(t) >= BURST_GAP) {
            return None;
        }
        self.take(&mut st)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn secs(t: Instant, s: u64) -> Instant {
        t + Duration::from_secs(s)
    }

    #[test]
    fn a_tally_logs_each_kind_once_then_sums_up_the_rest_once_a_minute() {
        let t = Tally::new("can: transmission");
        let t0 = Instant::now();
        assert_eq!(t.note_at(t0, "neutral"), (true, None));
        assert_eq!(t.note_at(secs(t0, 5), "drive"), (true, None));
        assert_eq!(t.note_at(secs(t0, 20), "neutral"), (false, None));
        assert_eq!(t.note_at(secs(t0, 40), "drive"), (false, None));
        assert_eq!(t.note_at(secs(t0, 50), "neutral"), (false, None));
        assert_eq!(t.flush_at(secs(t0, 79), false), None, "a minute from the first repeat, not before");
        assert_eq!(
            t.flush_at(secs(t0, 80), false).as_deref(),
            Some("can: transmission: 3 more in 60 s (neutral x2, drive x1), the last neutral")
        );
        assert_eq!(t.flush_at(secs(t0, 200), true), None, "nothing pending");
        // A new kind later is still logged at once; a summary due comes out ahead of a repeat.
        assert_eq!(t.note_at(secs(t0, 300), "reverse"), (true, None));
        assert_eq!(t.note_at(secs(t0, 301), "drive"), (false, None));
        let (logged, due) = t.note_at(secs(t0, 400), "neutral");
        assert!(!logged);
        assert_eq!(due.as_deref(), Some("can: transmission: 1 more in 99 s (drive x1), the last drive"));
        assert_eq!(
            t.flush_at(secs(t0, 401), true).as_deref(),
            Some("can: transmission: 1 more in 1 s (neutral x1), the last neutral")
        );
    }

    #[test]
    fn a_forgotten_tally_logs_each_kind_again() {
        let t = Tally::new("source: status");
        let t0 = Instant::now();
        assert_eq!(t.note_at(t0, "21 -> 3"), (true, None));
        assert_eq!(t.note_at(secs(t0, 1), "21 -> 3"), (false, None));
        assert_eq!(t.forget_at(secs(t0, 2)).as_deref(), Some("source: status: 1 more in 1 s (21 -> 3 x1), the last 21 -> 3"));
        assert_eq!(t.note_at(secs(t0, 3), "21 -> 3"), (true, None));
        assert_eq!(t.forget_at(secs(t0, 4)), None, "nothing counted");
    }

    #[test]
    fn a_summary_names_the_most_frequent_kinds() {
        let t = Tally::new("source: status");
        let t0 = Instant::now();
        for k in 0..9 {
            t.note_at(t0, &format!("{k} -> 1"));
        }
        for k in 0..9 {
            for _ in 0..=k {
                t.note_at(t0, &format!("{k} -> 1"));
            }
        }
        assert_eq!(
            t.flush_at(secs(t0, 61), false).as_deref(),
            Some(
                "source: status: 45 more in 61 s (8 -> 1 x9, 7 -> 1 x8, 6 -> 1 x7, 5 -> 1 x6, 4 -> 1 x5, \
                 3 -> 1 x4, 3 more kinds), the last 8 -> 1"
            )
        );
    }

    #[test]
    fn a_fold_ends_its_summary_with_the_last_event_as_its_owner_described_it() {
        let mut f = Fold::new("[ctl] driving status");
        let t0 = Instant::now();
        assert_eq!(f.note(t0, "27", "27 at 9 km/h"), (true, None));
        assert_eq!(f.note(secs(t0, 30), "0", "0 at 2 km/h"), (true, None));
        assert_eq!(f.note(secs(t0, 40), "27", "27 at 8 km/h"), (false, None));
        assert_eq!(f.note(secs(t0, 70), "0", "0 at 1 km/h"), (false, None));
        assert_eq!(
            f.due(secs(t0, 100), false).as_deref(),
            Some("[ctl] driving status: 2 more in 60 s (27 x1, 0 x1), the last 0 at 1 km/h")
        );
        // A summary due comes out with the next event, new or not.
        assert_eq!(f.note(secs(t0, 600), "27", "27 at 10 km/h"), (false, None));
        assert_eq!(
            f.note(secs(t0, 700), "-1", "-1 at 0 km/h"),
            (true, Some("[ctl] driving status: 1 more in 100 s (27 x1), the last 27 at 10 km/h".to_string()))
        );
    }

    #[test]
    fn a_burst_is_one_line_once_it_goes_quiet_or_fills() {
        let b = Burst::new("bt: link events");
        let t0 = Instant::now();
        let ms = |m: u64| t0 + Duration::from_millis(m);
        assert_eq!(b.add_at(ms(0), "02:00:00:00:00:01", "HFP connect 1"), [None, None]);
        assert_eq!(b.add_at(ms(300), "02:00:00:00:00:01", "A2DP connect 1"), [None, None]);
        assert_eq!(b.add_at(ms(800), "?", "A2DP disconnect 1"), [None, None]);
        assert_eq!(b.add_at(ms(900), "02:00:00:00:00:01", "AVRCP connect 1"), [None, None]);
        assert_eq!(b.flush_at(ms(2800), false), None, "2 s from the last event, not before");
        assert_eq!(
            b.flush_at(ms(2900), false).as_deref(),
            Some(
                "bt: link events: 02:00:00:00:00:01 HFP connect 1, A2DP connect 1, ? A2DP disconnect 1, \
                 02:00:00:00:00:01 AVRCP connect 1 (over 0.9 s)"
            )
        );
        // A quiet gap ends a burst at the next event too; a full one goes out at once.
        b.add_at(ms(10_000), "02:00:00:00:00:02", "MAP connect 0");
        let [before, full] = b.add_at(ms(13_000), "02:00:00:00:00:01", "HFP connect 1");
        assert_eq!(before.as_deref(), Some("bt: link events: 02:00:00:00:00:02 MAP connect 0"));
        assert_eq!(full, None);
        for i in 0..6 {
            assert_eq!(b.add_at(ms(13_100 + i), "02:00:00:00:00:01", "x"), [None, None]);
        }
        let [_, full] = b.add_at(ms(13_200), "02:00:00:00:00:03", "y");
        assert_eq!(
            full.as_deref(),
            Some("bt: link events: 02:00:00:00:00:01 HFP connect 1, x, x, x, x, x, x, 02:00:00:00:00:03 y (over 0.2 s)")
        );
        assert_eq!(b.flush_at(ms(60_000), true), None);
    }
}
