//! The frames: those that come as pixels, and what Rune says about the drawing of each.

use super::{CpuFrame, Drawn, Event, FrameRec, Shared, St, lock};
use crate::config::Level;
use crate::proto;
use crate::status::NotShown;
use rune::native_surface::{ByteFrame, ColorInfo, Format, FrameTiming, Orient};
use std::time::{Instant, SystemTime, UNIX_EPOCH};

impl Shared {
    pub fn on_cpu_frame(&self, f: &serde_json::Value, body: &mut Vec<u8>, at: usize) {
        let tail = &body[at..];
        let seq = f["seq"].as_u64().unwrap_or(0);
        let (w, h) = (proto::number(f, "w"), proto::number(f, "h"));
        let bottom_up = f["bottomUp"].as_bool().unwrap_or(false);
        let fmt = f["fmt"].as_str().unwrap_or("bgra8");
        let Some(sent) = picture_bytes(w, h).and_then(|n| tail.get(..n)) else { return };
        if !lock(&self.st).view.visible || (fmt != "bgra8" && fmt != "rgba8") {
            return;
        }
        let mut px = sent.to_vec();
        if fmt == "rgba8" {
            for p in px.chunks_exact_mut(4) {
                p.swap(0, 2);
            }
        }
        {
            let mut st = lock(&self.st);
            // The body becomes the newest frame; the reader gets the previous frame's buffer.
            if let Some(old) =
                st.last_cpu.replace(CpuFrame { body: std::mem::take(body), at, w, h, bottom_up, rgba: fmt == "rgba8" })
            {
                *body = old.body;
            }
            self.remember(&mut st, seq, f, w, h);
        }
        let frame = ByteFrame {
            width: w,
            height: h,
            format: Format::Bgra,
            color: ColorInfo::default(),
            planes: [px, Vec::new()],
        };
        let orient = if bottom_up { Orient::FLIP_V } else { Orient::UP };
        match self.surface.push_bytes_oriented(frame, seq, orient) {
            Ok(()) => {
                let mut st = lock(&self.st);
                if !st.drawn {
                    st.undrawn_since.get_or_insert_with(Instant::now);
                }
            }
            Err(e) => {
                self.logln(&format!("cpu frame rejected: {e}"));
                self.not_shown(NotShown::Rejected(e.to_string()));
            }
        }
    }

    /// Reports once that the frames cannot be shown. Not on Windows, where pixels follow a texture that fails.
    pub fn not_shown(&self, why: NotShown) {
        if cfg!(windows) {
            return;
        }
        {
            let mut st = lock(&self.st);
            if st.not_shown.is_some() {
                return;
            }
            st.not_shown = Some(why.clone());
        }
        self.log(Level::Error, &why.to_string());
        (self.sink)(Event::Status);
    }

    /// Asks the producer for frames as pixels from now on.
    pub fn fallback(&self, reason: &str) {
        {
            let mut st = lock(&self.st);
            if st.cpu {
                return;
            }
            st.cpu = true;
            st.reason = reason.into();
            st.textures.let_go();
        }
        self.logln(&format!("falling back to CPU frames: {reason}"));
        self.surface.set_error(None);
        self.send(proto::SET_MODE, &[1]);
        (self.sink)(Event::Status);
    }

    pub fn remember(&self, st: &mut St, seq: u64, f: &serde_json::Value, w: u32, h: u32) {
        lock(&self.counters).frames += 1;
        st.got_frame = true;
        let meta = f["meta"].as_str().unwrap_or("").to_string();
        st.frames.push_back((seq, FrameRec { meta, w, h, drawn: false }));
        while st.frames.len() > 64 {
            st.frames.pop_front();
        }
    }

    /// Rune's submit notification: the frame is drawn. Pace the producer and report it.
    pub fn on_timing(&self, t: FrameTiming) {
        if t.completed_at.is_some() {
            return;
        }
        let draw_wall_us = wall_us().saturating_sub(t.submitted_at.elapsed().as_micros() as u64);
        let (drawn, shown_again, ready) = {
            let mut st = lock(&self.st);
            // Rune redraws its cached copy with every UI frame and keeps it across restarts:
            // only the first draw of a frame this connection pushed counts.
            let Some((_, rec)) = st.frames.iter_mut().find(|(s, r)| *s == t.frame_id && !r.drawn) else { return };
            rec.drawn = true;
            let drawn = Drawn { meta: rec.meta.clone(), w: rec.w, h: rec.h, draw_wall_us };
            st.undrawn_since = None;
            st.drawn = true;
            st.ready_count += 1;
            (drawn, st.not_shown.take().is_some(), st.ready_count)
        };
        self.send(proto::READY, &ready.to_le_bytes());
        if shown_again {
            (self.sink)(Event::Status);
        }
        (self.sink)(Event::Drawn(drawn));
    }
}

/// The bytes of a picture with four in each pixel; None when that is no number of bytes.
pub fn picture_bytes(w: u32, h: u32) -> Option<usize> {
    (w as usize).checked_mul(h as usize)?.checked_mul(4)
}

fn wall_us() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_micros() as u64).unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_size_of_a_picture_does_not_wrap() {
        assert_eq!(picture_bytes(64, 48), Some(12288));
        assert_eq!(picture_bytes(0, 48), Some(0));
        assert_ne!(picture_bytes(1 << 16, 1 << 16), Some(0));
        assert_eq!(picture_bytes(u32::MAX, u32::MAX), None);
    }
}
