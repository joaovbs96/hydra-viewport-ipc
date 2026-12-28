//! What the app decides about its producer.

use std::path::PathBuf;
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration;

/// How to run the producer. `Config::new` has a default for everything but the program.
#[derive(Clone)]
pub struct Config {
    /// The producer: its path, or a name on the `PATH`. It runs in its own folder.
    pub exe: PathBuf,
    /// Its arguments, with full paths because of that. The adapter adds those of the surface (`--hvp-*`).
    pub args: Vec<String>,
    /// Its whole environment; without one it gets the app's.
    pub env: Option<Vec<(String, String)>>,
    /// The number of frames that can be on their way, 2 to 16.
    pub pool: u32,
    /// Frames as pixels through the connection from the start, also where textures can be shared.
    pub force_cpu: bool,
    /// An app message that the producer's main loop answers with any other, sent while the producer is silent. Without
    /// one its silence means nothing: `SurfaceHost::quiet` and `Problem::Unresponsive` are never reported.
    pub ping: Option<Vec<u8>>,
    pub limits: Limits,
    pub shutdown: ShutdownLimits,
    pub restarts: Restarts,
    /// Shared by the hosts of an app that follow each other or run beside each other.
    pub producers: Producers,
    pub log: Option<Log>,
    /// Asked after each end of the producer.
    pub explain: Option<Explain>,
}

impl Config {
    pub fn new(exe: impl Into<PathBuf>) -> Self {
        Self {
            exe: exe.into(),
            args: Vec::new(),
            env: None,
            pool: 6,
            force_cpu: false,
            ping: None,
            limits: Limits::default(),
            shutdown: ShutdownLimits::default(),
            restarts: Restarts::default(),
            producers: Producers::default(),
            log: None,
            explain: None,
        }
    }

    /// Panics for a number that the producer would refuse at each of its starts, and for one that it would change.
    pub(crate) fn check(&self) {
        assert!((2..=16).contains(&self.pool), "Config::pool must be from 2 to 16, not {}", self.pool);
        let ShutdownLimits { answer, renderer, step, exit, .. } = self.shutdown;
        for (name, limit) in [("answer", answer), ("renderer", renderer), ("step", step), ("exit", exit)] {
            // The producer reads 32 bits.
            let most = u32::MAX;
            assert!(
                limit.as_millis() <= most.into(),
                "ShutdownLimits::{name} must be at most {most} ms, not {limit:?}"
            );
        }
    }
}

/// How long the adapter waits for the producer and for Rune.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Limits {
    /// For the producer to load its libraries and connect, and then to send its hello. Past it, the connection is
    /// closed and the producer shuts down by itself.
    pub start: Duration,
    /// For Rune to give back a shared texture while it goes on drawing. Past it, the frames come as pixels.
    pub slot: Duration,
    /// For Rune to draw the first frame that came as pixels, in a visible window. Past it, the frame counts as not
    /// drawn (`NotShown::NotDrawn`).
    pub draw: Duration,
    /// Silence after which `SurfaceHost::quiet` counts the seconds. A ping goes out after half of it.
    pub quiet: Duration,
    /// Silence after which the producer is reported as not answering (`Problem::Unresponsive`). It is never ended for
    /// that: its main loop is busy for as long as a scene opens or shaders compile.
    pub silence: Duration,
}

impl Default for Limits {
    fn default() -> Self {
        Self {
            start: Duration::from_secs(60),
            slot: Duration::from_millis(1500),
            draw: Duration::from_secs(15),
            quiet: Duration::from_secs(10),
            silence: Duration::from_secs(120),
        }
    }
}

/// The producer's own limits for its shutdown (`--hvp-*-limit`): past one, it logs the step it stands at and ends
/// itself with exit code 7. The defaults are those of the producer library. Each limit is at least 1 ms
/// and at most `u32::MAX` ms.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ShutdownLimits {
    /// Until its main loop takes up the request: it is busy for as long as a large scene opens.
    pub answer: Duration,
    /// For the release of its renderer, which waits for the driver to finish a shader compile.
    pub renderer: Duration,
    /// For each of its other steps.
    pub step: Duration,
    /// How many other steps it has, at most.
    pub steps: u32,
    /// For the exit itself: off Windows its handlers may wait for the renderer's last work.
    pub exit: Duration,
}

impl Default for ShutdownLimits {
    fn default() -> Self {
        Self {
            answer: Duration::from_secs(180),
            renderer: Duration::from_secs(180),
            step: Duration::from_secs(20),
            steps: 6,
            exit: Duration::from_secs(if cfg!(windows) { 20 } else { 60 }),
        }
    }
}

impl ShutdownLimits {
    /// The longest shutdown the producer allows itself.
    pub(crate) fn total(&self) -> Duration {
        self.answer + self.renderer + self.step * self.steps + self.exit
    }
}

/// When a producer that ended by itself is started again.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Restarts {
    /// Failures in a row after which it is not (`Stop::Failures`); 1 for never.
    pub failures: u32,
    /// The wait before the first new start. Each further failure makes it four times as long, up to 30 s.
    pub delay: Duration,
    /// A run of at least this length that sent frames had started properly: the count begins again with it.
    pub stable: Duration,
}

impl Default for Restarts {
    fn default() -> Self {
        Self { failures: 3, delay: Duration::from_millis(250), stable: Duration::from_secs(60) }
    }
}

/// Counts the producers that run, those that still shut down included. Hosts that share one start a producer only
/// while at most one earlier producer is left: each holds a scene and its graphics devices.
#[derive(Clone, Default)]
pub struct Producers(Arc<Mutex<u32>>);

impl Producers {
    fn count(&self) -> MutexGuard<'_, u32> {
        self.0.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// How many run now.
    pub fn running(&self) -> u32 {
        *self.count()
    }

    /// Counts one in, unless it has to wait.
    pub(crate) fn enter(&self) -> bool {
        let mut n = self.count();
        let free = *n <= 1;
        *n += u32::from(free);
        free
    }

    pub(crate) fn leave(&self) {
        *self.count() -= 1;
    }
}

/// How a producer ended.
pub struct Exit<'a> {
    /// None when a signal ended it, or while it still runs with its connection closed.
    pub code: Option<i32>,
    /// The first and the newest lines of its error output.
    pub lines: &'a [String],
}

/// Knows an app's own reasons not to start its producer again, such as an exit code that stays the same until the
/// user changes something: the text for `Stop::App`, or None to start it again as usual.
pub type Explain = Arc<dyn Fn(&Exit) -> Option<String> + Send + Sync>;

/// What a line of the log is about.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Level {
    Info,
    /// Something went wrong with the producer or its frames.
    Error,
}

/// Takes each line of the log, on any thread: what the adapter does and what the producer writes. It can ask the host.
pub type Log = Arc<dyn Fn(Level, &str) + Send + Sync>;
