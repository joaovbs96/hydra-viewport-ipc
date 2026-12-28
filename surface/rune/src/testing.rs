//! For the tests of an app: a producer without a renderer or a graphics card, which is the test program itself, started
//! again. The app has one test that is its body, and names it:
//!
//! ```ignore
//! const STAND_IN: StandIn = StandIn("tests::stand_in_producer");
//!
//! #[test]
//! fn stand_in_producer() {
//!     hydra_viewport_ipc_rune::testing::stand_in_producer();
//! }
//! ```

use crate::proto;
use crate::{Config, Event, Log, Producers, SurfaceHost, View};
use rune::NativeSurface;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{Duration, Instant};

const MODE: &str = "HVP_STAND_IN";
/// The file that a `waits` producer waits for before it ends, with the exit code in it when it is not the usual
/// one; it then writes `<file>.closed`.
const GO: &str = "HVP_STAND_IN_GO";
/// No stand-in outlives its test by more than this.
pub const LONGEST: Duration = Duration::from_secs(100);

/// The path of the test whose body is `stand_in_producer`.
#[derive(Clone, Copy)]
pub struct StandIn(pub &'static str);

impl StandIn {
    /// A producer that does what `mode` says:
    ///
    /// - `silent`: connects and says no more.
    /// - `echo`: sends each app message back.
    /// - `answer`: answers each app message as a ping.
    /// - `waits`: see `waiting_config`.
    /// - `hangs`: does not end.
    /// - `old`: speaks a protocol that is too old.
    /// - `badframe`: sends a frame that nobody can show.
    /// - `crash`: ends with code 2 after two lines on stderr.
    /// - `exit <code> <text>`: ends with that code and that line.
    pub fn config(self, mode: &str) -> Config {
        let mut env: Vec<(String, String)> = std::env::vars().collect();
        env.push((MODE.into(), mode.into()));
        Config {
            args: ["--exact", self.0, "--nocapture", "--"].map(String::from).to_vec(),
            env: Some(env),
            pool: 3,
            force_cpu: true,
            ping: Some(br#"{"id":0,"op":"ping"}"#.to_vec()),
            ..Config::new(std::env::current_exe().unwrap())
        }
    }

    pub fn host(self, mode: &str) -> SurfaceHost {
        self.host_with(mode, |_| {})
    }

    pub fn host_with(self, mode: &str, sink: impl Fn(Event) + Send + Sync + 'static) -> SurfaceHost {
        start(self.config(mode), sink)
    }

    /// A producer that ends only once the file `go` exists (see `Files`), with a log beside that file.
    pub fn waiting_config(self, go: &Path) -> Config {
        let mut cfg = Config { log: Some(file_log(go.with_extension("log"))), ..self.config("waits") };
        cfg.env.as_mut().unwrap().push((GO.into(), go.to_string_lossy().into_owned()));
        cfg
    }

    pub fn waiting(self, go: &Path, producers: Producers) -> SurfaceHost {
        start(Config { producers, ..self.waiting_config(go) }, |_| {})
    }
}

/// A host on a small visible view that nothing draws.
pub fn start(cfg: Config, sink: impl Fn(Event) + Send + Sync + 'static) -> SurfaceHost {
    SurfaceHost::new(cfg, NativeSurface::new(), View { w: 64, h: 48, dpr: 1.0, visible: true }, sink)
}

/// The stand-in producer's body; in a normal test run, without `HVP_STAND_IN`, it does nothing.
pub fn stand_in_producer() {
    let Ok(mode) = std::env::var(MODE) else { return };
    if mode == "crash" {
        std::io::stderr().write_all(b"caf\xe9.usda\r\nERROR: no renderer matching Nothing\n").unwrap();
        std::process::exit(2);
    }
    if let Some((code, text)) = mode.strip_prefix("exit ").and_then(|m| m.split_once(' ')) {
        eprintln!("{text}");
        std::process::exit(code.parse().unwrap());
    }
    let args: Vec<String> = std::env::args().collect();
    let mut s = connect(&args[args.iter().position(|a| a == "--hvp-pipe").unwrap() + 1]);
    let hello = if mode == "old" { r#"{"v":0}"# } else { r#"{"v":1,"vmax":2,"capsMask":2}"# };
    s.write_all(&json(proto::HELLO, hello)).unwrap();
    let mut head = [0u8; 8];
    let mut code = 4;
    while s.read_exact(&mut head).is_ok() {
        let mut body = vec![0u8; u32::from_le_bytes(head[..4].try_into().unwrap()) as usize];
        s.read_exact(&mut body).unwrap();
        match u16::from_le_bytes(head[4..6].try_into().unwrap()) {
            proto::APP_IN if mode == "echo" => s.write_all(&proto::message(proto::APP, &body)).unwrap(),
            proto::APP_IN if mode == "answer" => {
                s.write_all(&proto::message(proto::APP, br#"{"re":0,"op":"ping","ok":true}"#)).unwrap()
            }
            proto::QUIT => {
                code = 0;
                break;
            }
            proto::WELCOME if mode == "badframe" => {
                s.write_all(&json(proto::CPU_FRAME, r#"{"seq":1,"w":0,"h":0}"#)).unwrap()
            }
            _ => {}
        }
    }
    if mode == "hangs" {
        std::thread::sleep(LONGEST);
    }
    if mode == "waits" {
        let go = PathBuf::from(std::env::var_os(GO).unwrap());
        let t0 = Instant::now();
        while !go.exists() && t0.elapsed() < LONGEST {
            std::thread::sleep(Duration::from_millis(20));
        }
        std::fs::write(go.with_extension("closed"), code.to_string()).unwrap();
        code = std::fs::read_to_string(&go).ok().and_then(|c| c.parse().ok()).unwrap_or(code);
    }
    std::process::exit(code);
}

#[cfg(windows)]
fn connect(name: &str) -> std::fs::File {
    std::fs::OpenOptions::new().read(true).write(true).open(name).unwrap()
}

#[cfg(unix)]
fn connect(name: &str) -> std::os::unix::net::UnixStream {
    std::os::unix::net::UnixStream::connect(name).unwrap()
}

fn json(kind: u16, text: &str) -> Vec<u8> {
    let mut b = (text.len() as u32).to_le_bytes().to_vec();
    b.extend_from_slice(text.as_bytes());
    proto::message(kind, &b)
}

/// Appends each line to the file.
pub fn file_log(path: PathBuf) -> Log {
    Arc::new(move |level, text| {
        let mut f = std::fs::OpenOptions::new().create(true).append(true).open(&path).unwrap();
        f.write_all(format!("{level:?} {text}\n").as_bytes()).unwrap();
    })
}

/// The files of one test, removed at its end.
pub struct Files(pub PathBuf);

impl Files {
    pub fn new(test: &str) -> Files {
        let dir = std::env::temp_dir().join(format!("hvp-test-{test}-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        Files(dir.join("go"))
    }

    pub fn go(&self) {
        std::fs::write(&self.0, "").unwrap();
    }

    /// The exit code of a producer that came to its own end.
    pub fn closed(&self) -> Option<String> {
        std::fs::read_to_string(self.0.with_extension("closed")).ok().filter(|s| !s.is_empty())
    }

    pub fn log(&self) -> String {
        std::fs::read_to_string(self.0.with_extension("log")).unwrap_or_default()
    }
}

impl Drop for Files {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(self.0.parent().unwrap());
    }
}

/// Far more than a wait takes: the tests start many programs at once, also on a busy machine.
pub fn wait(ok: impl Fn() -> bool) -> bool {
    let t0 = Instant::now();
    while t0.elapsed() < Duration::from_secs(120) {
        if ok() {
            return true;
        }
        std::thread::sleep(Duration::from_millis(20));
    }
    false
}

/// Ten minutes of silence, without the wait.
pub fn age(h: &SurfaceHost) {
    h.pass(Duration::from_secs(600));
}
