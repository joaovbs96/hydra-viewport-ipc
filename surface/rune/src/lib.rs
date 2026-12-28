//! Shows the frames of a viewport surface producer in an app on the Rune UI framework: starts the producer and watches
//! over it, puts its frames into a `NativeSurface`, and sends it size, visibility, input and messages. `README.md` says
//! how to use it, and `examples/viewport.rs` is a whole app.

mod config;
mod exit;
mod health;
mod input;
#[cfg(unix)]
#[path = "ipc_unix.rs"]
mod ipc;
#[cfg(windows)]
#[path = "ipc_windows.rs"]
mod ipc;
mod output;
mod proto;
mod status;
mod surface_host;
#[cfg(any(test, feature = "testing"))]
pub mod testing;

pub use config::{Config, Exit, Explain, Level, Limits, Log, Producers, Restarts, ShutdownLimits};
pub use input::{Input, InputKind};
pub use proto::{MIN_PROTOCOL, PROTOCOL};
pub use status::{NotShown, Problem, State, Status, Stop};
pub use surface_host::{Counters, Drawn, Event, NEXT_WAIT, Rgba8, SurfaceHost, View};

/// Its example is compiled with the tests.
#[cfg(doctest)]
#[doc = include_str!("../README.md")]
struct Readme;
