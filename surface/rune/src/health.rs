//! When a producer counts as unresponsive, and when it is no longer restarted. Only decisions here: no I/O.

use crate::config::{Limits, Restarts};
use std::time::Duration;

/// The count stays at least this long, so that an answer just after the limit does not make it flash.
const QUIET_SHOWN: Duration = Duration::from_secs(2);

/// How long the producer has been silent, counted in ticks of the watchdog.
#[derive(Default)]
pub struct Health {
    limits: Limits,
    silent: Duration,
    since_ping: Duration,
    /// The silence to show, and for how long it has been shown.
    quiet: Option<(Duration, Duration)>,
}

impl Health {
    pub fn new(limits: Limits) -> Self {
        Self { limits, ..Self::default() }
    }

    /// A message from the producer's main loop, or a line of its output.
    pub fn heard(&mut self) {
        self.silent = Duration::ZERO;
        self.since_ping = Duration::ZERO;
    }

    /// Adds the time since the last tick; true when a ping is due.
    pub fn tick(&mut self, dt: Duration) -> bool {
        // A long tick is a suspended computer, not a silent producer.
        let dt = dt.min(Duration::from_secs(1));
        self.silent += dt;
        self.since_ping += dt;
        let over = self.silent >= self.limits.quiet;
        self.quiet = match self.quiet {
            None => over.then_some((self.silent, Duration::ZERO)),
            Some((_, shown)) if over => Some((self.silent, shown + dt)),
            Some((silence, shown)) => (shown + dt < QUIET_SHOWN).then_some((silence, shown + dt)),
        };
        // The answer has the other half of the time.
        let due = self.since_ping >= self.limits.quiet / 2;
        if due {
            self.since_ping = Duration::ZERO;
        }
        due
    }

    pub fn unresponsive(&self) -> bool {
        self.silent >= self.limits.silence
    }

    /// The seconds of silence to show.
    pub fn quiet(&self) -> Option<u64> {
        self.quiet.map(|(silence, _)| silence.as_secs())
    }
}

/// The longest wait before a new start.
const LONGEST_DELAY: Duration = Duration::from_secs(30);

/// The producer's failures in a row.
#[derive(Default)]
pub struct Failures {
    row: u32,
    policy: Restarts,
}

impl Failures {
    pub fn new(policy: Restarts) -> Self {
        Self { row: 0, policy }
    }

    /// The producer ended by itself: the wait before the next start, or None to stop.
    pub fn ended(&mut self, lived: Duration, frames: bool) -> Option<Duration> {
        self.row = if frames && lived >= self.policy.stable { 1 } else { self.row + 1 };
        (self.row < self.policy.failures)
            .then(|| self.policy.delay.saturating_mul(4u32.saturating_pow(self.row - 1)).min(LONGEST_DELAY))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // The defaults.
    const SILENCE: Duration = Duration::from_secs(120);
    const QUIET: Duration = Duration::from_secs(10);
    const PING_EVERY: Duration = Duration::from_secs(5);
    const STABLE: Duration = Duration::from_secs(60);

    const TICK: Duration = Duration::from_millis(500);

    /// Ticks through `time`; the pings that were due.
    fn run(h: &mut Health, time: Duration) -> u32 {
        (0..time.as_millis() / TICK.as_millis()).map(|_| h.tick(TICK) as u32).sum()
    }

    #[test]
    fn a_silent_producer_is_pinged_then_reported() {
        let mut h = Health::default();
        assert_eq!(run(&mut h, SILENCE - TICK), 23);
        assert!(!h.unresponsive());
        run(&mut h, TICK);
        assert!(h.unresponsive());
    }

    #[test]
    fn a_late_answer_clears_the_report() {
        let mut h = Health::default();
        run(&mut h, SILENCE * 3);
        assert!(h.unresponsive());
        h.heard();
        assert!(!h.unresponsive());
        assert_eq!(run(&mut h, PING_EVERY - TICK), 0);
    }

    /// The seconds shown at each tick of three silences that end after `answer`.
    fn shown(answer: Duration) -> Vec<Option<u64>> {
        let mut h = Health::default();
        let mut seen = Vec::new();
        for _ in 0..3 {
            for _ in 0..answer.as_millis() / TICK.as_millis() {
                h.tick(TICK);
                seen.push(h.quiet());
            }
            h.heard();
        }
        seen
    }

    #[test]
    fn a_slow_answer_does_not_make_the_count_flicker() {
        assert!(shown(QUIET - TICK).iter().all(Option::is_none), "an answer just below the limit shows nothing");
        let seen = shown(QUIET);
        let changes = seen.windows(2).filter(|w| w[0].is_some() != w[1].is_some()).count();
        assert_eq!(changes, 5, "one stretch per silence: {seen:?}");
        let first: Vec<_> = seen.iter().skip_while(|s| s.is_none()).take_while(|s| s.is_some()).collect();
        assert!(first.len() as u32 * TICK >= QUIET_SHOWN && first.iter().all(|s| **s == Some(10)), "{first:?}");
    }

    #[test]
    fn the_count_goes_up_and_ends_with_the_answer() {
        let mut h = Health::default();
        run(&mut h, Duration::from_secs(14));
        assert_eq!(h.quiet(), Some(14));
        h.heard();
        h.tick(TICK);
        assert_eq!(h.quiet(), None);
    }

    #[test]
    fn a_producer_that_sends_frames_is_not_pinged() {
        let mut h = Health::default();
        for _ in 0..1000 {
            assert!(!h.tick(TICK));
            h.heard();
        }
    }

    #[test]
    fn a_suspended_computer_is_not_a_silent_producer() {
        let mut h = Health::default();
        h.tick(Duration::from_secs(8 * 3600));
        assert!(!h.unresponsive());
    }

    #[test]
    fn quick_failures_stop_the_restarts() {
        let mut f = Failures::default();
        let quick = Duration::from_secs(2);
        assert_eq!(f.ended(quick, false), Some(Duration::from_millis(250)));
        assert_eq!(f.ended(quick, true), Some(Duration::from_secs(1)));
        assert_eq!(f.ended(quick, false), None);
    }

    #[test]
    fn slow_failures_without_a_frame_count() {
        let mut f = Failures::default();
        let slow = Duration::from_secs(600);
        f.ended(slow, false);
        f.ended(slow, false);
        assert_eq!(f.ended(slow, false), None);
    }

    #[test]
    fn a_long_run_with_frames_starts_the_count_again() {
        let mut f = Failures::default();
        for _ in 0..10 {
            assert!(f.ended(STABLE, true).is_some());
        }
        assert!(f.ended(Duration::from_secs(1), true).is_some());
        assert!(f.ended(Duration::from_secs(1), true).is_none());
    }

    #[test]
    fn an_app_sets_the_restarts() {
        let quick = Duration::from_secs(1);
        assert_eq!(Failures::new(Restarts { failures: 1, ..Default::default() }).ended(quick, true), None);
        let mut f = Failures::new(Restarts { failures: 50, delay: quick, ..Default::default() });
        let waits: Vec<_> = (0..49).map(|_| f.ended(quick, false).unwrap().as_secs()).collect();
        assert_eq!(waits[..4], [1, 4, 16, 30]);
        assert!(waits[4..].iter().all(|w| *w == 30) && f.ended(quick, false).is_none());
    }
}
