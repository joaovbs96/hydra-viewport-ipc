//! The host against producers in Python, which use nothing of this crate for the protocol.

use super::*;
use crate::config::ShutdownLimits;
use crate::testing::{Files, LONGEST, file_log, start, wait};
use std::path::PathBuf;
use std::sync::OnceLock;

/// The start of each producer: its connection `s`, and what it sends.
const CONNECT: &str = r#"
import json, os, socket, struct, subprocess, sys
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[sys.argv.index("--hvp-pipe") + 1])
def send(kind, body):
    s.sendall(struct.pack("<IHH", len(body), kind, 0) + body)
def hello(text):
    send(1, struct.pack("<I", len(text)) + text.encode())
"#;

/// Records the welcome it gets in `$FAKE_OUT`, and stays until its connection closes.
const FAKE: &str = r#"
hello(os.environ["FAKE_HELLO"])
head = s.recv(8, socket.MSG_WAITALL)
n = struct.unpack("<I", head[:4])[0] if len(head) == 8 else 0
welcome = s.recv(n, socket.MSG_WAITALL) if n else b""
open(os.environ["FAKE_OUT"], "wb").write(head + welcome)
while s.recv(4096): pass
"#;

/// Says hello twice, and sends the types of the messages that came up to the app's first one.
const TWO_HELLOS: &str = r#"
hello('{"v": 1}')
hello('{"v": 1}')
send(5, b"ready")
kinds = []
while 107 not in kinds:
    n, kind, _ = struct.unpack("<IHH", s.recv(8, socket.MSG_WAITALL))
    s.recv(n, socket.MSG_WAITALL)
    kinds.append(kind)
send(5, json.dumps(kinds).encode())
while s.recv(4096): pass
"#;

/// Reads the start of its welcome and nothing more.
const FROZEN: &str = r#"
import signal
hello('{"v": 1}')
s.recv(8)
signal.pause()
"#;

/// Sends the head of a message that is too long.
const TOO_LONG: &str = r#"
s.sendall(struct.pack("<IHH", 0xFFFFFFFF, 5, 0))
while s.recv(4096): pass
"#;

/// Ends, and leaves its connection to `cat`, which holds it open until the host closes it.
const LEAVES_A_HOLDER: &str = r#"
hello('{"v": 1}')
s.recv(8, socket.MSG_WAITALL)
quiet = subprocess.DEVNULL
subprocess.Popen(["cat"], stdin=s, stdout=quiet, stderr=quiet, start_new_session=True)
"#;

fn config(exe: &str, args: &[&str], env: &[(&str, String)]) -> Config {
    let mut vars: Vec<(String, String)> = std::env::vars().collect();
    vars.extend(env.iter().map(|(k, v)| (k.to_string(), v.clone())));
    Config { args: args.iter().map(|s| s.to_string()).collect(), env: Some(vars), ..Config::new(exe) }
}

fn python(script: &str, env: &[(&str, String)]) -> Config {
    config("python3", &["-c", &format!("{CONNECT}{script}")], env)
}

/// A producer that says `hello` and records the welcome in a file of this name.
fn fake_config(tag: &str, hello: &str) -> (Config, PathBuf) {
    let out = std::env::temp_dir().join(format!("hvp-test-{tag}-{}", std::process::id()));
    let _ = std::fs::remove_file(&out);
    let env = [("FAKE_HELLO", hello.to_string()), ("FAKE_OUT", out.to_string_lossy().into_owned())];
    (python(FAKE, &env), out)
}

fn fake(tag: &str, hello: &str) -> (SurfaceHost, PathBuf) {
    let (cfg, out) = fake_config(tag, hello);
    (start(cfg, |_| {}), out)
}

/// The welcome a fake producer gets for `hello`, or the host's state when none came.
fn welcome_for(tag: &str, hello: &str) -> Result<Vec<u8>, State> {
    let (h, out) = fake(tag, hello);
    let got = wait(|| std::fs::metadata(&out).is_ok_and(|m| m.len() > 0));
    let bytes = std::fs::read(&out).unwrap_or_default();
    let state = h.status().state;
    h.stop();
    let _ = std::fs::remove_file(&out);
    if got && bytes.len() > 8 { Ok(bytes) } else { Err(state) }
}

#[test]
fn a_v1_producer_gets_a_v1_welcome() {
    let b = welcome_for("v1", r#"{"v": 1}"#).unwrap();
    assert_eq!(b.len(), 8 + 22);
    assert_eq!(b[8..12], [1, 0, 0, 0]);
}

#[test]
fn a_v2_producer_gets_the_common_caps() {
    let b = welcome_for("v2", r#"{"v": 2, "capsMask": 3}"#).unwrap();
    assert_eq!(b.len(), 8 + 26);
    assert_eq!(b[8..12], [2, 0, 0, 0]);
    assert_eq!(u32::from_le_bytes(b[30..34].try_into().unwrap()), proto::CAP_CPU);
}

#[test]
fn a_welcome_has_the_newest_size_and_visibility() {
    let host: Arc<OnceLock<SurfaceHost>> = Arc::default();
    let asker = Arc::downgrade(&host);
    let (mut cfg, out) = fake_config("newest", r#"{"v": 1}"#);
    cfg.log = Some(Arc::new(move |_, text| {
        // The next thing the host does is to read the view for the welcome.
        if text.starts_with("hello ") {
            let Some(host) = asker.upgrade() else { return };
            assert!(wait(|| host.get().is_some()));
            host.get().unwrap().set_view_size(80, 60, 1.0);
            host.get().unwrap().set_visible(false);
        }
    }));
    let h = start(cfg, |_| {});
    assert!(host.set(h.clone()).is_ok());
    assert!(wait(|| std::fs::metadata(&out).is_ok_and(|m| m.len() >= 30)), "state {}", h.status().state);
    let b = std::fs::read(&out).unwrap();
    assert_eq!((&b[16..24], b[29]), (&[80, 0, 0, 0, 60, 0, 0, 0][..], 0));
    h.stop();
    let _ = std::fs::remove_file(&out);
}

#[test]
fn a_second_hello_gets_no_welcome() {
    let said: Arc<Mutex<Vec<Vec<u8>>>> = Arc::default();
    let sink = said.clone();
    let h = start(python(TWO_HELLOS, &[]), move |e| {
        if let Event::App(message) = e {
            lock(&sink).push(message);
        }
    });
    // Its first message comes after both hellos.
    assert!(wait(|| lock(&said).len() == 1), "state {}", h.status().state);
    assert!(h.send_app(b"go on"));
    assert!(wait(|| lock(&said).len() == 2), "state {}", h.status().state);
    let kinds = format!("[{}, {}, {}]", proto::WELCOME, proto::READY, proto::APP_IN);
    assert_eq!(lock(&said)[1], kinds.as_bytes());
    h.stop();
}

#[test]
fn changes_that_the_welcome_missed_are_sent_after_it() {
    let said: Arc<Mutex<Vec<Vec<u8>>>> = Arc::default();
    let sink = said.clone();
    let h = start(python(TWO_HELLOS, &[]), move |e| {
        if let Event::App(message) = e {
            lock(&sink).push(message);
        }
    });
    assert!(wait(|| lock(&said).len() == 1), "state {}", h.status().state);
    let conn = lock(&h.0.conn).clone().unwrap();
    // As if the welcome had had another view; the second time it had this one.
    let now = lock(&h.0.st).view;
    h.0.tell_changes(&conn, View { w: now.w + 1, visible: !now.visible, ..now });
    h.0.tell_changes(&conn, now);
    assert!(h.send_app(b"go on"));
    assert!(wait(|| lock(&said).len() == 2), "state {}", h.status().state);
    let kinds = [proto::WELCOME, proto::READY, proto::RESIZE, proto::VISIBILITY, proto::APP_IN];
    assert_eq!(lock(&said)[1], format!("{kinds:?}").as_bytes());
    h.stop();
}

#[test]
fn a_frozen_producer_with_a_full_connection_is_ended_by_force() {
    let files = Files::new("frozen");
    let zero = Duration::ZERO;
    let shutdown = ShutdownLimits { answer: zero, renderer: zero, step: zero, steps: 0, exit: zero };
    let h =
        start(Config { shutdown, log: Some(file_log(files.0.with_extension("log"))), ..python(FROZEN, &[]) }, |_| {});
    assert!(wait(|| h.running()), "state {}", h.status().state);
    let sender = h.clone();
    let sending = std::thread::spawn(move || sender.send_app(&vec![0; 16 << 20]));
    // It is stuck in the full connection by then.
    std::thread::sleep(Duration::from_millis(500));
    assert!(!sending.is_finished());
    let stopper = h.clone();
    let stopping = std::thread::spawn(move || stopper.stop());
    assert!(wait(|| lock(&h.0.st).stopped));
    assert!(h.ended(LONGEST), "{}", files.log());
    assert!(!sending.join().unwrap());
    stopping.join().unwrap();
    assert!(files.log().contains("ended by force after"), "{}", files.log());
}

#[test]
fn a_message_that_is_too_long_is_in_the_log() {
    let files = Files::new("long");
    let h = start(Config { log: Some(file_log(files.0.with_extension("log"))), ..python(TOO_LONG, &[]) }, |_| {});
    let line = "Error connection closed: a message of 4294967295 bytes";
    assert!(wait(|| files.log().contains(line)), "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn a_protocol_mismatch_stops_the_restarts() {
    let (h, out) = fake("v0", r#"{"v": 0}"#);
    assert!(wait(|| h.status().state == State::Failed), "state {}", h.status().state);
    std::thread::sleep(Duration::from_millis(600));
    assert_eq!(h.counters().restarts, 0);
    h.stop();
    let _ = std::fs::remove_file(&out);
}

#[test]
fn a_producer_that_cannot_load_its_libraries_is_not_restarted() {
    let script = "echo 'dyld: Library not loaded: @rpath/librenderer.dylib' >&2; exit 127";
    let h = start(config("/bin/sh", &["-c", script], &[]), |_| {});
    assert!(wait(|| h.status().state == State::Failed), "state {}", h.status().state);
    assert!(matches!(h.problem(), Some(Problem::Stopped { why: Stop::LibraryMissing, .. })), "{:?}", h.problem());
    std::thread::sleep(Duration::from_millis(600));
    assert_eq!(h.counters().restarts, 0);
    h.stop();
}

#[test]
fn the_end_of_a_producer_is_seen_while_its_socket_is_held() {
    let h = start(python(LEAVES_A_HOLDER, &[]), |_| {});
    assert!(wait(|| h.counters().restarts >= 1), "state {}", h.status().state);
    h.stop();
}
