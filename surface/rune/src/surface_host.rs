//! The host of a producer: what an app calls, and the state that its threads share. The files of `surface_host/` do the
//! work.

mod connection;
#[cfg(target_os = "linux")]
mod dmabuf;
#[cfg(all(test, target_os = "linux"))]
mod dmabuf_tests;
mod frames;
#[cfg(unix)]
mod handles;
#[cfg(all(test, unix))]
mod python_tests;
#[cfg(unix)]
mod shared;
#[cfg(all(test, unix))]
mod shared_tests;
mod supervisor;
#[cfg(target_os = "macos")]
mod surfaces;
#[cfg(test)]
mod tests;
#[cfg(unix)]
#[path = "surface_host/textures_unix.rs"]
mod textures;
#[cfg(windows)]
#[path = "surface_host/textures_windows.rs"]
mod textures;
mod watchdog;

pub use supervisor::NEXT_WAIT;

use crate::config::{Config, Level};
use crate::health::Health;
use crate::input::Input;
#[cfg(test)]
use crate::ipc;
use crate::ipc::{Handle, PipeServer};
use crate::output::Tail;
use crate::proto;
use crate::status::{NotShown, Problem, State, Status, Stop};
use frames::{multiply, picture_bytes};
use rune::NativeSurface;
use rune::native_surface::FrameTiming;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::time::{Duration, Instant};
use supervisor::{EXIT_TIMEOUT, FORCE_AFTER};
use textures::Textures;
use watchdog::watchdog;

/// The picture that the producer renders.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct View {
    /// Its size in pixels.
    pub w: u32,
    pub h: u32,
    /// Pixels for each point of the window.
    pub dpr: f32,
    /// The producer renders nothing for a view that is not visible.
    pub visible: bool,
}

/// A frame that Rune submitted for drawing for the first time.
#[derive(Clone, Debug)]
pub struct Drawn {
    /// The producer's metadata, as it wrote it.
    pub meta: String,
    pub w: u32,
    pub h: u32,
    /// When, in microseconds since 1970: the clock of the producer's own stamps.
    pub draw_wall_us: u64,
}

/// Sent on the adapter's own threads. The function that takes it can ask the host.
pub enum Event {
    /// `SurfaceHost::status`, `problem` or `quiet` may have changed.
    Status,
    /// A message of the producer on the app channel, which the adapter does not read.
    App(Vec<u8>),
    Drawn(Drawn),
}

/// A picture in RGBA order, top row first.
pub struct Rgba8 {
    pub w: u32,
    pub h: u32,
    pub px: Vec<u8>,
}

/// Totals since the host was made.
#[derive(Default, Clone, Debug)]
pub struct Counters {
    /// The frames that came.
    pub frames: u64,
    /// The new starts of the producer, also those that were asked for.
    pub restarts: u64,
}

struct Conn {
    pipe: PipeServer,
    /// The number of its launch: textures and handles belong to one.
    #[cfg_attr(not(windows), allow(dead_code))]
    epoch: u64,
    welcomed: AtomicBool,
    /// The log has said that Rune draws its transparent parts too dark.
    dark_edges: AtomicBool,
    since: Instant,
    /// The one of its `Child`: no new picture is taken from it any more.
    leaving: Arc<AtomicBool>,
    /// The socket for the descriptors of its pictures, while they are shared by those.
    #[cfg(unix)]
    handles: Mutex<Option<handles::Handles>>,
    /// The process that its hello names.
    #[cfg(unix)]
    producer: std::sync::atomic::AtomicU32,
    /// It has said that its frames come as pixels, and has not been asked for that since.
    #[cfg(unix)]
    sends_cpu: AtomicBool,
}

/// A started producer.
struct Child {
    process: Handle,
    /// Its process is gone.
    ended: AtomicBool,
    /// It has to end by itself now: it was asked to quit, or its connection is gone.
    leaving: Arc<AtomicBool>,
    link: Mutex<Option<Arc<Conn>>>,
}

/// What still runs of a host.
struct Life {
    supervised: bool,
    producers: u32,
}

impl Conn {
    fn send(&self, kind: u16, payload: &[u8]) -> bool {
        self.welcomed.load(Ordering::Acquire) && self.pipe.write_all(&proto::message(kind, payload))
    }
}

struct FrameRec {
    meta: String,
    w: u32,
    h: u32,
    drawn: bool,
}

struct St {
    cpu: bool,
    reason: String,
    state: State,
    adapter: String,
    view: View,
    pending_view: Option<(View, Instant)>,
    textures: Textures,
    frames: VecDeque<(u64, FrameRec)>,
    ready_count: u32,
    stopped: bool,
    health: Health,
    /// The silence was reported.
    unresponsive: bool,
    /// The seconds of silence that were reported.
    quiet: Option<u64>,
    /// This run of the producer sent a frame.
    got_frame: bool,
    /// The user asked for a new start.
    restart: bool,
    /// Why the frames cannot be shown.
    not_shown: Option<NotShown>,
    /// When the first CPU frame of this run was pushed, while none has been drawn.
    undrawn_since: Option<Instant>,
    child_pid: u32,
    /// A frame of this run has been drawn.
    drawn: bool,
    /// The newest CPU frame, for `snapshot`.
    last_cpu: Option<CpuFrame>,
    /// Why the producer is not restarted: a protocol or library mismatch, or failures in a row.
    fatal: Option<Stop>,
}

/// A CPU frame: the message body that carried it (taken over from the reader instead of copied), where its pixels
/// start, its size, and whether the rows go bottom up, the bytes are in RGBA order and the colours have straight alpha.
struct CpuFrame {
    body: Vec<u8>,
    at: usize,
    w: u32,
    h: u32,
    bottom_up: bool,
    rgba: bool,
    straight: bool,
}

struct Shared {
    cfg: Config,
    /// None when frames never come as shared pictures here.
    #[cfg(unix)]
    importer: Option<Box<dyn shared::Importer>>,
    surface: NativeSurface,
    sink: Box<dyn Fn(Event) + Send + Sync>,
    st: Mutex<St>,
    conn: Mutex<Option<Arc<Conn>>>,
    child: Mutex<Option<Arc<Child>>>,
    life: Mutex<Life>,
    life_changed: Condvar,
    counters: Mutex<Counters>,
    epoch: AtomicU64,
    tail: Mutex<Tail>,
}

/// A viewport: a producer that is started, watched and started again, and the surface that shows its frames. Clones
/// are the same host. It runs until `stop`, also when every clone is gone.
#[derive(Clone)]
pub struct SurfaceHost(Arc<Shared>);

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

impl SurfaceHost {
    /// Starts the producer in the background. The host takes the surface's observer; its waker stays the app's. On
    /// Windows make it only once Rune has its graphics card (`rune::native_surface::windows::adapter_luid`): textures
    /// can be shared only when the producer renders on the same one.
    ///
    /// # Panics
    ///
    /// When `Config::pool` or a limit of `Config::shutdown` is outside its range: no producer would start with it.
    pub fn new(cfg: Config, surface: NativeSurface, view: View, sink: impl Fn(Event) + Send + Sync + 'static) -> Self {
        Self::with(
            cfg,
            surface,
            view,
            Box::new(sink),
            #[cfg(unix)]
            shared::importer(),
        )
    }

    fn with(
        cfg: Config,
        surface: NativeSurface,
        view: View,
        sink: Box<dyn Fn(Event) + Send + Sync>,
        #[cfg(unix)] importer: Option<Box<dyn shared::Importer>>,
    ) -> Self {
        cfg.check();
        #[cfg(windows)]
        let cpu = cfg.force_cpu;
        #[cfg(unix)]
        let cpu = cfg.force_cpu || importer.is_none();
        let st = St {
            cpu,
            reason: if cfg.force_cpu {
                "requested".into()
            } else if cpu {
                "no texture import".into()
            } else {
                String::new()
            },
            state: State::Idle,
            adapter: String::new(),
            view,
            pending_view: None,
            textures: Textures::default(),
            frames: VecDeque::new(),
            ready_count: 0,
            stopped: false,
            health: Health::new(cfg.limits),
            unresponsive: false,
            quiet: None,
            got_frame: false,
            restart: false,
            not_shown: None,
            undrawn_since: None,
            child_pid: 0,
            drawn: false,
            last_cpu: None,
            fatal: None,
        };
        let shared = Arc::new(Shared {
            cfg,
            #[cfg(unix)]
            importer,
            surface: surface.clone(),
            sink,
            st: Mutex::new(st),
            conn: Mutex::new(None),
            child: Mutex::new(None),
            life: Mutex::new(Life { supervised: true, producers: 0 }),
            life_changed: Condvar::new(),
            counters: Mutex::default(),
            epoch: AtomicU64::new(0),
            tail: Mutex::default(),
        });
        let weak = Arc::downgrade(&shared);
        surface.set_observer(Arc::new(move |t: FrameTiming| {
            if let Some(s) = weak.upgrade() {
                s.on_timing(t);
            }
        }));
        let host = SurfaceHost(shared);
        let s = host.0.clone();
        std::thread::Builder::new().name("hvp-supervisor".into()).spawn(move || s.supervise()).ok();
        let s = Arc::downgrade(&host.0);
        std::thread::Builder::new().name("hvp-watchdog".into()).spawn(move || watchdog(s)).ok();
        host
    }

    /// The size in pixels and the pixels for each point. While a window is resized, the producer gets the sizes at which
    /// it rests.
    pub fn set_view_size(&self, w: u32, h: u32, dpr: f32) {
        let mut st = lock(&self.0.st);
        let v = View { w: w.clamp(1, 16384), h: h.clamp(1, 16384), dpr, visible: st.view.visible };
        if v == st.view && st.pending_view.is_none() {
            return;
        }
        st.pending_view = Some((v, Instant::now()));
    }

    /// Pauses the producer while nobody can see its picture, as in a minimised window.
    pub fn set_visible(&self, visible: bool) {
        let changed = {
            let mut st = lock(&self.0.st);
            let c = st.view.visible != visible;
            st.view.visible = visible;
            c
        };
        if changed {
            self.0.send(proto::VISIBILITY, &[visible as u8]);
            if visible {
                self.0.kick();
            }
            (self.0.sink)(Event::Status);
        }
    }

    pub fn input(&self, i: &Input) {
        self.0.send(proto::INPUT, &i.encode());
    }

    /// Sends a message on the app channel; false when no producer is connected.
    pub fn send_app(&self, bytes: &[u8]) -> bool {
        self.0.send(proto::APP_IN, bytes)
    }

    pub fn status(&self) -> Status {
        let st = lock(&self.0.st);
        Status { state: st.state.clone(), cpu: st.cpu, reason: st.reason.clone(), adapter: st.adapter.clone() }
    }

    /// The producer is connected and takes messages.
    pub fn running(&self) -> bool {
        lock(&self.0.st).state == State::Running
    }

    /// The worst problem of the moment.
    pub fn problem(&self) -> Option<Problem> {
        let st = lock(&self.0.st);
        if let Some(why) = &st.fatal {
            return Some(Problem::Stopped { why: why.clone(), lines: lock(&self.0.tail).lines() });
        }
        if let Some(why) = &st.not_shown {
            return Some(Problem::NotShown(why.clone()));
        }
        st.unresponsive.then_some(Problem::Unresponsive)
    }

    /// For how many seconds a running producer has not answered, once that is worth a word.
    pub fn quiet(&self) -> Option<u64> {
        lock(&self.0.st).quiet
    }

    /// Starts the producer again, asking the one that runs to quit first. The count of failures begins again.
    pub fn restart(&self) {
        self.0.logln("restart asked");
        let child = {
            let mut st = lock(&self.0.st);
            st.restart = true;
            // Under the same lock: the supervisor cannot start another one in between.
            lock(&self.0.child).clone()
        };
        if let Some(c) = child {
            self.0.dismiss(&c);
        }
    }

    pub fn counters(&self) -> Counters {
        lock(&self.0.counters).clone()
    }

    /// The process id of the newest producer; 0 before the first.
    pub fn child_pid(&self) -> u32 {
        lock(&self.0.st).child_pid
    }

    /// The newest frame that came as pixels. For one in a shared texture there is no copy to give.
    pub fn snapshot(&self) -> Result<Rgba8, String> {
        let (mut px, w, h, bottom_up, rgba, straight) = {
            let st = lock(&self.0.st);
            let f = st.last_cpu.as_ref().ok_or("no frame has come as pixels yet")?;
            let bytes = picture_bytes(f.w, f.h).filter(|n| *n > 0).ok_or("the frame has no pixels")?;
            (f.body[f.at..][..bytes].to_vec(), f.w, f.h, f.bottom_up, f.rgba, f.straight)
        };
        // To RGBA, top row first, and as over black.
        if straight {
            multiply(&mut px);
        }
        for p in px.chunks_exact_mut(4) {
            if !rgba {
                p.swap(0, 2);
            }
            p[3] = 255;
        }
        if bottom_up {
            px = px.chunks_exact(w as usize * 4).rev().flatten().copied().collect();
        }
        Ok(Rgba8 { w, h, px })
    }

    /// Ends a producer without graphics by force, for the recovery tests.
    #[cfg(test)]
    pub fn kill_producer(&self) {
        if let Some(c) = lock(&self.0.child).clone() {
            ipc::terminate(c.process.0);
        }
    }

    /// Lets time pass for the producer's silence, without the wait.
    #[cfg(any(test, feature = "testing"))]
    pub(crate) fn pass(&self, time: Duration) {
        for _ in 0..time.as_secs() {
            self.0.check_health(Duration::from_secs(1));
        }
    }

    /// Asks the producer to quit and starts no other. It ends in the background: `ended` waits for it.
    pub fn stop(&self) {
        lock(&self.0.st).stopped = true;
        let child = lock(&self.0.child).clone();
        if let Some(c) = child {
            self.0.dismiss(&c);
        }
    }

    /// Whether nothing of a stopped host runs any more; waits for that, at most `wait`.
    pub fn ended(&self, wait: Duration) -> bool {
        let life = lock(&self.0.life);
        let (life, _) = self
            .0
            .life_changed
            .wait_timeout_while(life, wait, |l| l.supervised || l.producers > 0)
            .unwrap_or_else(|e| e.into_inner());
        !life.supervised && life.producers == 0
    }

    /// The longest a stopped host takes to end; past it even force did not end its producer.
    pub fn end_limit(&self) -> Duration {
        self.0.cfg.shutdown.total() + FORCE_AFTER + EXIT_TIMEOUT
    }
}

impl Shared {
    /// Not with a lock held: the app may ask the host something in its function.
    fn log(&self, level: Level, text: &str) {
        if let Some(log) = &self.cfg.log {
            log(level, text);
        }
    }

    fn logln(&self, text: &str) {
        self.log(Level::Info, text);
    }

    fn set_state(&self, state: State) {
        let text = format!("state {state}");
        lock(&self.st).state = state;
        self.logln(&text);
        (self.sink)(Event::Status);
    }

    fn send(&self, kind: u16, payload: &[u8]) -> bool {
        let c = lock(&self.conn).clone();
        c.is_some_and(|c| c.send(kind, payload))
    }

    fn kick(&self) {
        self.send(proto::READY, &0u32.to_le_bytes());
    }
}
