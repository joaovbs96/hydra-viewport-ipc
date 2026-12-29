//! Linux and macOS: the pictures of a producer's pool, which an `Importer` opens once.

use super::handles::{Handles, Owner};
use super::shared::{Done, Picture, Pictures, Plane, SharedFrame};
use super::supervisor::launch_name;
use super::{Conn, Shared, lock};
use crate::proto;
use rune::native_surface::{Format, Orient};
use serde_json::Value;
use std::collections::HashMap;
use std::os::fd::OwnedFd;
use std::process::{Child, Command};
use std::sync::atomic::Ordering;
use std::sync::{Arc, Weak};
use std::time::{Duration, Instant};

/// What this process has of its producers' pictures.
#[derive(Default)]
pub struct Textures {
    pool: Option<Pool>,
    /// Slots Rune holds: since when it should give them back, and its submitted-draw count at that time.
    outstanding: HashMap<Slot, (Instant, u64)>,
    /// The slot of the newest frame, which Rune keeps by right: it draws it again whenever the window changes.
    newest: Option<Slot>,
}

/// Launch, pool and slot.
type Slot = (u64, u32, u32);

struct Pool {
    gen_: u32,
    epoch: u64,
    pictures: Vec<Arc<dyn Picture>>,
}

impl Textures {
    /// Drops the pool; the frame on screen stays until the next one or `NativeSurface::clear`.
    pub fn let_go(&mut self) {
        self.pool = None;
        self.outstanding.clear();
        self.newest = None;
    }

    /// Rune gets the frame in `slot` (`drawn`: its submitted draws). From now on it should give back the one before.
    fn hand_over(&mut self, slot: Slot, drawn: u64) {
        let now = (Instant::now(), drawn);
        if let Some(before) = self.newest.replace(slot).and_then(|s| self.outstanding.get_mut(&s)) {
            *before = now;
        }
        self.outstanding.insert(slot, now);
    }

    /// Whether Rune has held a slot for longer than `limit` after a newer frame came, and goes on drawing (`drawn`: its
    /// submitted draws). A window that does not draw (covered, not shown) keeps the frame before too.
    pub fn starved(&self, drawn: u64, limit: Duration) -> bool {
        let late = |(slot, (t, d)): (&Slot, &(Instant, u64))| {
            Some(*slot) != self.newest && t.elapsed() > limit && drawn > d + 3
        };
        self.outstanding.iter().any(late)
    }
}

impl Shared {
    /// The frame kinds this side takes.
    pub fn caps(&self) -> u32 {
        let shared = self.importer.as_ref().filter(|_| !lock(&self.st).cpu);
        proto::CAP_CPU | shared.map_or(0, |i| i.cap())
    }

    /// Makes the socket for descriptors if `caps`, which the two sides agreed on, needs one. After an error the shared path
    /// is no longer in `caps`.
    pub fn open_handles(&self, conn: &Conn, hello: &Value, caps: &mut u32) -> Result<proto::ImportTarget, String> {
        let pid = proto::number(hello, "pid");
        conn.producer.store(pid, Ordering::Release);
        // The pictures of this process are the ones that are taken.
        if *caps & proto::CAP_SHARED != 0 && !conn.pipe.is_of(pid) {
            *caps &= !proto::CAP_SHARED;
            return Err("the producer's hello names another process".into());
        }
        let Some(importer) = self.importer.as_ref().filter(|_| *caps & proto::CAP_DMABUF != 0) else {
            return Ok(Default::default());
        };
        let path = launch_name();
        let handles = Handles::create(&path, pid).map_err(|e| {
            *caps &= !proto::CAP_DMABUF;
            format!("no socket for the pictures: {e}")
        })?;
        *lock(&conn.handles) = Some(handles);
        Ok(proto::ImportTarget { path, ..importer.target() })
    }

    pub fn spawn(&self, cmd: &mut Command) -> std::io::Result<Child> {
        match &self.importer {
            Some(i) => {
                i.forget();
                i.spawn(cmd)
            }
            None => cmd.spawn(),
        }
    }

    /// A producer that shares its pictures again after it changed to pixels does not know that this side stays with
    /// them: it is asked for them, once for each time that it says so. Without that the picture would stand still.
    pub fn keep_cpu(&self, conn: &Conn) {
        if lock(&self.st).cpu && conn.sends_cpu.swap(false, Ordering::AcqRel) {
            self.logln("the producer shares its pictures again: asked for CPU frames");
            let reason = lock(&self.st).reason.clone();
            conn.send(proto::SET_MODE, &proto::set_mode(true, &reason));
        }
    }

    pub fn on_pool(&self, conn: &Arc<Conn>, p: &Value) {
        let Some(importer) = &self.importer else { return };
        let gen_ = proto::number(p, "gen");
        let pool = pool_of(p).and_then(|mut pool| {
            if importer.cap() == proto::CAP_DMABUF {
                pool.descriptors = take(conn, gen_, Owner::Pool, pool.slots.len())?;
            }
            Ok(pool)
        });
        if lock(&self.st).cpu {
            return importer.forget();
        }
        let pool = match pool {
            Ok(pool) => pool,
            Err(e) => {
                importer.forget();
                return self.fallback(&format!("import-error: {e}"));
            }
        };
        let (w, h, count) = (pool.w, pool.h, pool.slots.len());
        let pictures = match importer.import(pool, conn.producer.load(Ordering::Acquire)) {
            Ok(i) if i.len() == count => i.into_iter().map(Arc::from).collect(),
            Ok(i) => return self.fallback(&format!("import-error: {} of {count} pictures", i.len())),
            Err(e) => return self.fallback(&format!("import-error: {e}")),
        };
        let old = {
            let mut st = lock(&self.st);
            // Asked for CPU frames, or replaced by another producer, while the pictures were opened.
            if st.cpu || conn.leaving.load(Ordering::Acquire) {
                return;
            }
            st.textures.pool.replace(Pool { gen_, epoch: conn.epoch, pictures })
        };
        drop(old);
        self.logln(&format!("pool gen {gen_} {w}x{h} imported"));
    }

    pub fn on_frame(self: &Arc<Self>, conn: &Arc<Conn>, f: &Value) {
        let (gen_, slot) = (proto::number(f, "gen"), proto::number(f, "slot"));
        // Gives the slot back on every way out of here.
        let done = {
            let (me, epoch) = (Arc::downgrade(self), conn.epoch);
            Done::new(move |error| release_slot(&me, (epoch, gen_, slot), error))
        };
        let seq = f["seq"].as_u64().unwrap_or(0);
        // Also for a frame that is dropped below.
        let mut fence = None;
        if f["fence"].as_bool().unwrap_or(false) {
            match take(conn, gen_, Owner::Frame(seq), 1) {
                Ok(mut one) => fence = one.pop(),
                Err(e) => return done.failed(e),
            }
        }
        let picture = {
            let mut st = lock(&self.st);
            let pool = st.textures.pool.as_ref().filter(|p| !st.cpu && p.gen_ == gen_ && p.epoch == conn.epoch);
            let Some(picture) = pool.and_then(|p| p.pictures.get(slot as usize).cloned()) else {
                drop(st);
                return;
            };
            st.textures.hand_over((conn.epoch, gen_, slot), self.surface.counts().0);
            if !st.drawn {
                st.undrawn_since.get_or_insert_with(Instant::now);
            }
            self.remember(&mut st, seq, f, proto::number(f, "w"), proto::number(f, "h"));
            picture
        };
        let orient = if f["bottomUp"].as_bool().unwrap_or(false) { Orient::FLIP_V } else { Orient::UP };
        if let Err(e) = picture.push(&self.surface, SharedFrame { seq, orient, fence }, done) {
            self.fallback(&format!("import-error: {e}"));
        }
    }

    pub fn reclaim(&self, _epoch: u64) {}
}

/// The descriptors of a pool or a frame. The first failure ends the taking.
fn take(conn: &Conn, gen_: u32, owner: Owner, count: usize) -> Result<Vec<OwnedFd>, String> {
    let mut handles = lock(&conn.handles);
    let taken = match &*handles {
        Some(h) => h.take(gen_, owner, count, || !conn.leaving.load(Ordering::Acquire)),
        None => Err("no socket for the pictures".into()),
    };
    if taken.is_err() {
        *handles = None;
    }
    taken
}

/// Reads a pool's message.
fn pool_of(p: &Value) -> Result<Pictures, String> {
    let format = match p["format"].as_str().unwrap_or("") {
        "bgra" => Format::Bgra,
        "rgbaf16" => Format::Rgba16Float,
        other => return Err(format!("unsupported pool format {other}")),
    };
    let slots: Vec<Plane> = p["buffers"]
        .as_array()
        .map(|a| {
            a.iter().map(|b| Plane { stride: proto::number(b, "stride"), offset: proto::number(b, "offset") }).collect()
        })
        .unwrap_or_default();
    if slots.is_empty() || slots.len() > proto::MAX_SLOTS {
        return Err(format!("a pool of {} pictures", slots.len()));
    }
    let modifier = p["modifier"].as_str().and_then(|m| u64::from_str_radix(m, 16).ok()).ok_or("no modifier")?;
    Ok(Pictures {
        gen_: proto::number(p, "gen"),
        w: proto::number(p, "w"),
        h: proto::number(p, "h"),
        format,
        fourcc: proto::number(p, "fourcc"),
        modifier,
        slots,
        descriptors: Vec::new(),
    })
}

/// Rune is done with a slot: the producer that pushed it may draw into it again.
fn release_slot(me: &Weak<Shared>, (epoch, gen_, slot): (u64, u32, u32), error: Option<String>) {
    let Some(s) = me.upgrade() else { return };
    lock(&s.st).textures.outstanding.remove(&(epoch, gen_, slot));
    let c = lock(&s.conn).clone();
    if let Some(c) = c.filter(|c| c.epoch == epoch) {
        c.send(proto::RELEASE, &proto::release(gen_, slot));
        if let Some(e) = error {
            s.fallback(&format!("import-error: {e}"));
        }
    }
}

pub fn adapter_luid() -> Option<u64> {
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    const LIMIT: Duration = Duration::from_millis(100);

    fn rest() {
        std::thread::sleep(2 * LIMIT);
    }

    #[test]
    fn a_still_picture_is_drawn_again_for_as_long_as_it_likes() {
        let mut t = Textures::default();
        t.hand_over((1, 1, 0), 0);
        rest();
        assert!(!t.starved(100, LIMIT));
        // The view turns: the time of the picture before starts now, and not when it came.
        t.hand_over((1, 1, 1), 100);
        assert!(!t.starved(104, LIMIT));
        t.outstanding.remove(&(1, 1, 0));
        rest();
        assert!(!t.starved(200, LIMIT));
    }

    #[test]
    fn a_picture_that_stays_after_a_newer_one_is_noticed() {
        let mut t = Textures::default();
        t.hand_over((1, 1, 0), 0);
        t.hand_over((1, 1, 1), 1);
        rest();
        // The window does not draw.
        assert!(!t.starved(4, LIMIT));
        assert!(t.starved(5, LIMIT));
        t.let_go();
        assert!(!t.starved(5, LIMIT));
    }
}
