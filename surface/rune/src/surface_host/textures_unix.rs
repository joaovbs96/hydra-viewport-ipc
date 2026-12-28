//! Linux and macOS: shared textures are not imported there, and a producer learns that with its welcome.

use super::{Conn, Shared};
use crate::proto;
use std::sync::Arc;
use std::time::Duration;

#[derive(Default)]
pub struct Textures;

impl Textures {
    pub fn let_go(&mut self) {}

    pub fn starved(&self, _drawn: u64, _limit: Duration) -> bool {
        false
    }
}

impl Shared {
    pub fn on_pool(&self, _: &Arc<Conn>, _: &serde_json::Value) {}

    /// One that sends such a frame all the same gets the slot back at once.
    pub fn on_frame(&self, conn: &Arc<Conn>, f: &serde_json::Value) {
        conn.send(proto::RELEASE, &proto::release(proto::number(f, "gen"), proto::number(f, "slot")));
    }

    pub fn reclaim(&self, _epoch: u64) {}
}

pub fn adapter_luid() -> Option<u64> {
    None
}
