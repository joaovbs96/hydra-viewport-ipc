//! Reads the messages of a producer.

use super::textures::adapter_luid;
use super::{Conn, Event, Shared, View, lock};
use crate::config::Level;
use crate::proto;
use crate::status::State;
use std::sync::Arc;
use std::sync::atomic::Ordering;

impl Shared {
    pub fn read_loop(self: &Arc<Self>, conn: &Arc<Conn>) {
        // One body buffer for every message; a CPU frame's buffer goes to `last_cpu` in exchange
        // for the previous one's.
        let mut body = Vec::new();
        loop {
            let mut hdr = [0u8; 8];
            if !conn.pipe.read_exact(&mut hdr) {
                return;
            }
            let len = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
            let kind = u16::from_le_bytes(hdr[4..6].try_into().unwrap());
            if len > proto::MAX_MESSAGE {
                self.log(Level::Error, &format!("connection closed: a message of {len} bytes"));
                return;
            }
            body.resize(len as usize, 0);
            if len > 0 && !conn.pipe.read_exact(&mut body) {
                return;
            }
            self.on_message(conn, kind, &mut body);
        }
    }

    fn on_message(self: &Arc<Self>, conn: &Arc<Conn>, kind: u16, body: &mut Vec<u8>) {
        lock(&self.st).health.heard();
        // It is on its way out: no new pictures. The slot of a frame still goes back to it.
        if matches!(kind, proto::POOL | proto::CPU_FRAME) && conn.leaving.load(Ordering::Acquire) {
            return;
        }
        match kind {
            // Only the first one counts.
            proto::HELLO if !conn.welcomed.load(Ordering::Acquire) => {
                let Some((h, _)) = proto::split_json(body) else { return };
                self.on_hello(conn, &h);
            }
            proto::POOL => {
                if let Some((p, _)) = proto::split_json(body) {
                    self.on_pool(conn, &p);
                }
            }
            proto::FRAME => {
                if let Some((f, _)) = proto::split_json(body) {
                    self.on_frame(conn, &f);
                }
            }
            proto::CPU_FRAME => {
                if let Some((f, tail)) = proto::split_json(body) {
                    let at = body.len() - tail.len();
                    self.on_cpu_frame(&f, body, at);
                }
            }
            proto::APP => (self.sink)(Event::App(std::mem::take(body))),
            proto::LOG => {
                if let Some((j, _)) = proto::split_json(body) {
                    let t = j["text"].as_str().unwrap_or("");
                    lock(&self.tail).push(t);
                    self.logln(&format!("producer: {t}"));
                }
            }
            proto::MODE => {
                if let Some((j, _)) = proto::split_json(body) {
                    self.logln(&format!("producer mode {j}"));
                }
            }
            _ => {}
        }
    }

    fn on_hello(&self, conn: &Arc<Conn>, h: &serde_json::Value) {
        let adapter = h["adapter"].as_str().unwrap_or("").to_string();
        self.logln(&format!("hello {h}"));
        let (version, caps) = match proto::agree(h) {
            Ok(a) => a,
            Err(why) => {
                lock(&self.st).fatal = Some(why);
                conn.pipe.close();
                return;
            }
        };
        if caps & proto::CAP_TEXTURE == 0 {
            let mut st = lock(&self.st);
            if !st.cpu {
                st.cpu = true;
                st.reason = "producer sends CPU frames only".into();
            }
        }
        // The producer must render on the adapter Rune presents with, or the import cannot work.
        let theirs = u64::from_str_radix(h["luid"].as_str().unwrap_or("0"), 16).unwrap_or(0);
        let mismatch = adapter_luid().is_some_and(|ours| ours != theirs);
        let (view, cpu) = {
            let mut st = lock(&self.st);
            st.adapter = adapter;
            if let Some((v, _)) = st.pending_view.take() {
                // It waits with the visibility of its own time.
                st.view = View { visible: st.view.visible, ..v };
            }
            (st.view, st.cpu)
        };
        let w = proto::welcome(version, caps, std::process::id(), cpu, &view);
        conn.pipe.write_all(&proto::message(proto::WELCOME, &w));
        conn.welcomed.store(true, Ordering::Release);
        self.tell_changes(conn, view);
        self.set_state(State::Running);
        if mismatch {
            self.fallback("adapter-mismatch");
        }
        self.kick();
    }

    /// Sends what changed since the producer was told this view: before its welcome nobody else could.
    pub fn tell_changes(&self, conn: &Conn, mut told: View) {
        // The ratio in bits: one that is no number would never equal itself.
        let size = |v: &View| (v.w, v.h, v.dpr.to_bits());
        loop {
            let view = lock(&self.st).view;
            if (size(&view), view.visible) == (size(&told), told.visible) {
                return;
            }
            if size(&view) != size(&told) {
                conn.send(proto::RESIZE, &proto::resize(view.w, view.h, view.dpr));
            }
            if view.visible != told.visible {
                conn.send(proto::VISIBILITY, &[view.visible as u8]);
            }
            told = view;
        }
    }
}
