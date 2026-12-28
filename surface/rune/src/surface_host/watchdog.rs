//! What has to be looked at again and again: a silent producer, a resize, frames that Rune does not draw.

use super::{Event, Shared, lock};
use crate::config::Level;
use crate::proto;
use crate::status::NotShown;
use std::sync::Weak;
use std::sync::atomic::Ordering;
use std::time::{Duration, Instant};

const RESIZE_DEBOUNCE: Duration = Duration::from_millis(80);

impl Shared {
    /// Pings a silent producer and reports one that stays silent; one that never says hello is ended.
    pub fn check_health(&self, dt: Duration) {
        let Some(c) = lock(&self.conn).clone() else { return };
        if !c.welcomed.load(Ordering::Acquire) {
            if c.since.elapsed() >= self.cfg.limits.start {
                c.pipe.close();
            }
            return;
        }
        // Without a ping the producer's main loop has no reason to speak.
        let Some(ping) = &self.cfg.ping else { return };
        let (due, counted, changed) = {
            let mut st = lock(&self.st);
            let due = st.health.tick(dt);
            let (now, quiet) = (st.health.unresponsive(), st.health.quiet());
            let counted = std::mem::replace(&mut st.quiet, quiet) != quiet;
            (due, counted, (std::mem::replace(&mut st.unresponsive, now) != now).then_some(now))
        };
        if due {
            c.send(proto::APP_IN, ping);
        }
        if counted {
            (self.sink)(Event::Status);
        }
        if let Some(now) = changed {
            let (level, text) =
                if now { (Level::Error, "producer does not answer") } else { (Level::Info, "producer answers again") };
            self.log(level, text);
            (self.sink)(Event::Status);
        }
    }
}

/// Resize debounce, a silent producer, starved slots and import errors, checked every 40 ms.
pub fn watchdog(me: Weak<Shared>) {
    let mut last = Instant::now();
    loop {
        std::thread::sleep(Duration::from_millis(40));
        let dt = last.elapsed();
        last = Instant::now();
        let Some(s) = me.upgrade() else { return };
        if lock(&s.st).stopped {
            return;
        }
        s.check_health(dt);
        let resize = {
            let mut st = lock(&s.st);
            match st.pending_view {
                Some((v, at)) if at.elapsed() >= RESIZE_DEBOUNCE => {
                    st.pending_view = None;
                    // The ratio counts too: a fixed size in a resized window keeps its pixels and not its scale.
                    let changed = (v.w, v.h, v.dpr) != (st.view.w, st.view.h, st.view.dpr);
                    st.view.w = v.w;
                    st.view.h = v.h;
                    st.view.dpr = v.dpr;
                    changed.then_some(v)
                }
                _ => None,
            }
        };
        if let Some(v) = resize {
            s.send(proto::RESIZE, &proto::resize(v.w, v.h, v.dpr));
            s.logln(&format!("resize {}x{}", v.w, v.h));
        }
        let starved = {
            let st = lock(&s.st);
            !st.cpu && st.view.visible && st.textures.starved(s.surface.counts().0, s.cfg.limits.slot)
        };
        if starved {
            s.fallback("slots-starved");
        }
        let error = s.surface.last_error();
        let (cpu, waiting) = {
            let mut st = lock(&s.st);
            // A hidden window draws nothing: the wait starts again when it shows.
            if !st.view.visible && st.undrawn_since.is_some() {
                st.undrawn_since = Some(Instant::now());
            }
            (st.cpu, st.undrawn_since.map(|t| t.elapsed()))
        };
        if let Some(e) = error.as_ref().filter(|_| !cpu) {
            s.fallback(&format!("import-error: {e}"));
        } else if let Some(why) = undrawable(error, waiting, s.cfg.limits.draw) {
            s.not_shown(why);
        }
    }
}

/// Why CPU frames are not on screen: Rune's error, or no draw at all for `limit` (as without a Vulkan driver, where
/// Rune paints the window on the CPU and leaves the frame out; also with a locked screen).
fn undrawable(error: Option<String>, waiting: Option<Duration>, limit: Duration) -> Option<NotShown> {
    error.map(NotShown::Failed).or_else(|| waiting.filter(|w| *w >= limit).map(NotShown::NotDrawn))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::Limits;

    #[test]
    fn an_undrawn_frame_is_reported_after_a_wait() {
        let limit = Limits::default().draw;
        assert_eq!(undrawable(None, None, limit), None);
        assert_eq!(undrawable(None, Some(limit - Duration::from_secs(1)), limit), None);
        assert_eq!(undrawable(None, Some(limit), limit), Some(NotShown::NotDrawn(limit)));
        assert_eq!(undrawable(Some("too large".into()), None, limit), Some(NotShown::Failed("too large".into())));
    }
}
