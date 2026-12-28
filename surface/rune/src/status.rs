//! What an app can ask about its producer. The texts of `Display` are neutral: an app with better words matches on the
//! values.

use crate::{MIN_PROTOCOL, PROTOCOL};
use std::fmt;
use std::time::Duration;

/// How a host is doing.
#[derive(Clone, Debug, PartialEq)]
pub struct Status {
    pub state: State,
    /// Its frames come as pixels through the connection, and why.
    pub cpu: bool,
    pub reason: String,
    /// The graphics card the producer renders on, as it names it.
    pub adapter: String,
}

#[derive(Clone, Debug, PartialEq)]
pub enum State {
    Idle,
    /// Two earlier producers still shut down: this one starts when only one of them is left.
    Waiting,
    /// Started, but not connected yet.
    Starting,
    /// Connected: it takes messages.
    Running,
    /// It ended by itself and starts again after this time.
    Restarting(Duration),
    /// It is not started again until `SurfaceHost::restart`; `SurfaceHost::problem` says why.
    Failed,
    /// `SurfaceHost::stop` was called: nothing starts any more, but the last producer may still shut down.
    Stopped,
}

impl fmt::Display for State {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            State::Idle => f.write_str("idle"),
            State::Waiting => f.write_str("waiting for an earlier producer to end"),
            State::Starting => f.write_str("starting"),
            State::Running => f.write_str("running"),
            State::Restarting(wait) => write!(f, "restarting in {} ms", wait.as_millis()),
            State::Failed => f.write_str("failed"),
            State::Stopped => f.write_str("stopped"),
        }
    }
}

/// What the user has to know, or decide, about the producer.
#[derive(Clone, Debug, PartialEq)]
pub enum Problem {
    /// Running, but silent for `Limits::silence`: busy or hung.
    Unresponsive,
    /// The frames do not reach the screen. Cleared by the next one that is drawn.
    NotShown(NotShown),
    /// Not started again until the user asks: why, and the last lines of its error output.
    Stopped { why: Stop, lines: Vec<String> },
}

/// Why a frame that came as pixels is not on screen.
#[derive(Clone, Debug, PartialEq)]
pub enum NotShown {
    /// Rune does not take it.
    Rejected(String),
    /// Rune cannot draw it.
    Failed(String),
    /// Rune has drawn nothing for this time: it has no working graphics driver, or the screen is locked or the window
    /// covered.
    NotDrawn(Duration),
}

impl fmt::Display for NotShown {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            NotShown::Rejected(e) => write!(f, "the frame was rejected: {e}"),
            NotShown::Failed(e) => write!(f, "the frame cannot be drawn: {e}"),
            NotShown::NotDrawn(wait) => write!(f, "no frame could be drawn in {} s", wait.as_secs()),
        }
    }
}

/// Why a producer is not started again.
#[derive(Clone, Debug, PartialEq)]
pub enum Stop {
    /// It ended by itself this many times in a row; how it ended last, as in "exit code 2".
    Failures { count: u32, last: String },
    /// It speaks these versions of the protocol, and this crate none of them.
    Protocol { oldest: u32, newest: u32 },
    /// It sends no kind of frame that can be shown here.
    Frames,
    /// It was built against other libraries than those it finds.
    LibraryMismatch,
    /// It does not find a library.
    LibraryMissing,
    /// What `Config::explain` made of its end.
    App(String),
}

impl fmt::Display for Stop {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Stop::Failures { count, last } => write!(f, "the producer stopped {count} times in a row: {last}"),
            Stop::Protocol { oldest, newest } => {
                let theirs = if oldest == newest { oldest.to_string() } else { format!("{oldest} to {newest}") };
                write!(f, "the producer speaks protocol {theirs}, this side {MIN_PROTOCOL} to {PROTOCOL}")
            }
            Stop::Frames => f.write_str("the producer sends no kind of frame that can be shown here"),
            Stop::LibraryMismatch => f.write_str("the producer does not match the libraries it finds"),
            Stop::LibraryMissing => f.write_str("the producer does not find a library it needs"),
            Stop::App(text) => f.write_str(text),
        }
    }
}
