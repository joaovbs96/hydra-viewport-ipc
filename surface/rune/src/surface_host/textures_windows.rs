//! Windows: the textures of a producer's pool, imported into Rune once.

use super::{Conn, Shared, lock};
use crate::ipc::{self, Handle};
use crate::proto;
use rune::native_surface::windows::SharedTexture;
use rune::native_surface::{Format, Orient};
use std::collections::HashMap;
use std::os::windows::io::{FromRawHandle, OwnedHandle};
use std::sync::atomic::Ordering;
use std::sync::{Arc, Weak};
use std::time::{Duration, Instant};

/// What this process has of its producers' textures.
#[derive(Default)]
pub struct Textures {
    pool: Option<Pool>,
    handles: Vec<PoolHandles>,
    /// Slots Rune holds: when pushed, and Rune's submitted-draw count at that time.
    outstanding: HashMap<(u32, u32), (Instant, u64)>,
}

struct Pool {
    gen_: u32,
    epoch: u64,
    slots: Vec<SharedTexture>,
}

/// Handle values the producer placed here, with private duplicates to identify them later.
struct PoolHandles {
    epoch: u64,
    remotes: Vec<usize>,
    mine: Vec<Handle>,
    retired_at: Option<Instant>,
}

impl Textures {
    /// Drops the pool; the frame on screen stays until the next one or `NativeSurface::clear`.
    pub fn let_go(&mut self) {
        self.pool = None;
        self.outstanding.clear();
    }

    /// Whether Rune has held a slot for longer than `limit` and goes on drawing (`drawn`: its submitted draws). A window
    /// that does not draw (covered, not shown) keeps its latest frame by right.
    pub fn starved(&self, drawn: u64, limit: Duration) -> bool {
        self.outstanding.values().any(|(t, d)| t.elapsed() > limit && drawn > d + 3)
    }
}

impl Shared {
    /// Closes the handles in this process that the producer of `epoch` could not close any more.
    pub fn reclaim(&self, epoch: u64) {
        let reclaimed = {
            let mut st = lock(&self.st);
            let (gone, kept) = st.textures.handles.drain(..).partition::<Vec<_>, _>(|p| p.epoch == epoch);
            st.textures.handles = kept;
            let mut n = 0;
            for p in gone {
                let fresh = p.retired_at.is_none_or(|t| t.elapsed() < Duration::from_millis(2500));
                if fresh {
                    for (r, m) in p.remotes.iter().zip(&p.mine) {
                        if ipc::close_if_same(*r, m.0) {
                            n += 1;
                        }
                    }
                }
            }
            n
        };
        if reclaimed > 0 {
            self.logln(&format!("closed {reclaimed} handles a dead producer left in this process"));
        }
    }

    pub fn on_pool(&self, conn: &Arc<Conn>, p: &serde_json::Value) {
        if lock(&self.st).cpu {
            return;
        }
        let (gen_, w, h) = (proto::number(p, "gen"), proto::number(p, "w"), proto::number(p, "h"));
        let format = match p["format"].as_str().unwrap_or("") {
            "bgra" => Format::Bgra,
            "rgbaf16" => Format::Rgba16Float,
            other => return self.fallback(&format!("import-error: unsupported pool format {other}")),
        };
        let remotes: Vec<usize> = p["handles"]
            .as_array()
            .map(|a| a.iter().filter_map(|v| v.as_str().and_then(|s| s.parse().ok())).collect())
            .unwrap_or_default();
        let mut slots = Vec::new();
        let mut mine = Vec::new();
        for &r in &remotes {
            const NO_COPY: &str = "import-error: cannot duplicate pool handle";
            let Some(kept) = ipc::dup_own(r) else { return self.fallback(NO_COPY) };
            mine.push(Handle(kept));
            let Some(given) = ipc::dup_own(r) else { return self.fallback(NO_COPY) };
            // SAFETY: `given` is a duplicate that this function just made, and nothing else closes it.
            let owned = unsafe { OwnedHandle::from_raw_handle(given as _) };
            match SharedTexture::from_nt_handle(owned, w, h, format) {
                Ok(t) => slots.push(t),
                Err(e) => return self.fallback(&format!("import-error: {e}")),
            }
        }
        let mut st = lock(&self.st);
        let textures = &mut st.textures;
        // Those of a producer that still shuts down beside this one stay until it has ended.
        for ph in textures.handles.iter_mut().filter(|p| p.epoch == conn.epoch) {
            ph.retired_at.get_or_insert_with(Instant::now);
        }
        textures
            .handles
            .retain(|p| p.epoch != conn.epoch || p.retired_at.is_none_or(|t| t.elapsed() < Duration::from_secs(5)));
        textures.handles.push(PoolHandles { epoch: conn.epoch, remotes, mine, retired_at: None });
        // Dismissed while its textures were imported: they go at once.
        if conn.leaving.load(Ordering::Acquire) {
            return;
        }
        textures.pool = Some(Pool { gen_, epoch: conn.epoch, slots });
        drop(st);
        self.logln(&format!("pool gen {gen_} {w}x{h} imported"));
    }

    pub fn on_frame(self: &Arc<Self>, conn: &Arc<Conn>, f: &serde_json::Value) {
        let (gen_, slot) = (proto::number(f, "gen"), proto::number(f, "slot"));
        let seq = f["seq"].as_u64().unwrap_or(0);
        let (w, h) = (proto::number(f, "w"), proto::number(f, "h"));
        let bottom_up = f["bottomUp"].as_bool().unwrap_or(false);
        let tex = {
            let mut st = lock(&self.st);
            let pool = st.textures.pool.as_ref().filter(|p| !st.cpu && p.gen_ == gen_ && p.epoch == conn.epoch);
            let tex = pool.and_then(|p| p.slots.get(slot as usize).cloned());
            if tex.is_some() {
                st.textures.outstanding.insert((gen_, slot), (Instant::now(), self.surface.counts().0));
                self.remember(&mut st, seq, f, w, h);
            }
            tex
        };
        let Some(tex) = tex else {
            conn.send(proto::RELEASE, &proto::release(gen_, slot));
            return;
        };
        let me = Arc::downgrade(self);
        let epoch = conn.epoch;
        let tex = tex.on_release(move || release_slot(&me, epoch, gen_, slot));
        let orient = if bottom_up { Orient::FLIP_V } else { Orient::UP };
        if let Err(e) = self.surface.push_shared_oriented(tex, seq, orient) {
            self.fallback(&format!("import-error: {e}"));
        }
    }
}

/// Rune is done with a slot: the producer that pushed it may draw into it again.
fn release_slot(me: &Weak<Shared>, epoch: u64, gen_: u32, slot: u32) {
    let Some(s) = me.upgrade() else { return };
    lock(&s.st).textures.outstanding.remove(&(gen_, slot));
    let c = lock(&s.conn).clone();
    if let Some(c) = c.filter(|c| c.epoch == epoch) {
        c.send(proto::RELEASE, &proto::release(gen_, slot));
    }
}

/// The graphics card that Rune draws on.
pub fn adapter_luid() -> Option<u64> {
    rune::native_surface::windows::adapter_luid().map(|(hi, lo)| ((hi as u32 as u64) << 32) | lo as u64)
}
