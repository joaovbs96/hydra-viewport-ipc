//! The host against a stand-in producer, which is this test program started again, and against the test program of the
//! producer library.

use super::*;
use crate::config::{Exit, Explain, Log, Producers, Restarts, ShutdownLimits};
use crate::input::InputKind;
use crate::testing::{Files, LONGEST, StandIn, age, file_log, start, wait};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::OnceLock;

/// Set, this test program is a stand-in app, whose producer waits for this file.
const APP: &str = "HVP_STAND_IN_APP";
const STAND_IN: StandIn = StandIn("surface_host::tests::stand_in_producer");

#[test]
fn stand_in_producer() {
    crate::testing::stand_in_producer();
}

fn host(mode: &str) -> SurfaceHost {
    STAND_IN.host(mode)
}

fn waiting(go: &Path) -> SurfaceHost {
    STAND_IN.waiting(go, Producers::default())
}

/// The stand-in app's body: it shows a producer and stays until it is killed.
#[test]
fn stand_in_app() {
    let Some(go) = std::env::var_os(APP).map(PathBuf::from) else { return };
    let h = waiting(&go);
    assert!(wait(|| h.running()), "state {}", h.status().state);
    std::fs::write(go.with_extension("shown"), "").unwrap();
    std::thread::sleep(LONGEST);
}

#[test]
fn a_slow_shutdown_is_waited_for() {
    let files = Files::new("slow");
    let h = waiting(&files.0);
    assert!(wait(|| h.running()), "state {}", h.status().state);
    let t0 = Instant::now();
    h.stop();
    assert!(t0.elapsed() < Duration::from_secs(1), "the caller waited {:?}", t0.elapsed());
    assert!(!h.ended(NEXT_WAIT + Duration::from_secs(1)));
    files.go();
    assert!(h.ended(LONGEST));
    let log = files.log();
    assert_eq!(files.closed().as_deref(), Some("0"), "{log}");
    assert!(
        log.contains("still shuts down after") && log.contains("producer exited code=0") && !log.contains("by force"),
        "{log}"
    );
}

#[test]
fn only_a_producer_past_its_own_limits_is_ended_by_force() {
    let files = Files::new("hangs");
    let half = Duration::from_millis(500);
    let shutdown =
        ShutdownLimits { answer: half, renderer: half, step: Duration::ZERO, steps: 0, exit: Duration::ZERO };
    let limit = shutdown.total();
    let h = start(
        Config { shutdown, log: Some(file_log(files.0.with_extension("log"))), ..STAND_IN.config("hangs") },
        |_| {},
    );
    assert!(wait(|| h.running()), "state {}", h.status().state);
    h.stop();
    assert!(!h.ended(limit + FORCE_AFTER - Duration::from_secs(1)), "{}", files.log());
    assert!(h.ended(LONGEST));
    let log = files.log();
    assert!(log.contains("ended by force after") && log.contains("producer exited code="), "{log}");
}

#[test]
fn a_producer_that_is_gone_is_not_waited_for() {
    let h = host("crash");
    assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
    h.stop();
    assert!(h.ended(Duration::from_secs(2)));
}

#[test]
fn a_slow_producer_ends_beside_the_next_one() {
    let files = Files::new("beside");
    let h = waiting(&files.0);
    assert!(wait(|| h.running()), "state {}", h.status().state);
    let pid = h.child_pid();
    h.restart();
    assert!(wait(|| h.child_pid() != pid && h.running()), "state {}", h.status().state);
    assert!(!files.log().contains("producer exited"), "{}", files.log());
    files.go();
    assert!(wait(|| files.log().contains("producer exited code=0")), "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
    let log = files.log();
    assert!(log.matches("producer exited code=0").count() == 2 && !log.contains("by force"), "{log}");
}

/// Asks twice for a new start, so that the host waits for one of its two producers.
fn restart_twice(files: &Files) -> SurfaceHost {
    let h = waiting(&files.0);
    for _ in 0..2 {
        assert!(wait(|| h.running()), "state {}", h.status().state);
        let pid = h.child_pid();
        h.restart();
        assert!(wait(|| h.status().state == State::Waiting || h.child_pid() != pid), "state {}", h.status().state);
    }
    assert_eq!(
        (h.status().state, files.log().matches("state starting").count()),
        (State::Waiting, 2),
        "{}",
        files.log()
    );
    h
}

#[test]
fn a_second_restart_waits_for_the_first_producer() {
    let files = Files::new("restarts");
    let h = restart_twice(&files);
    files.go();
    assert!(wait(|| h.running()), "state {}", h.status().state);
    h.stop();
    assert!(h.ended(LONGEST));
    assert_eq!(h.0.cfg.producers.running(), 0);
    let log = files.log();
    assert!(log.matches("producer exited code=0").count() == 3 && !log.contains("by force"), "{log}");
}

#[test]
fn a_restart_while_the_host_waits_starts_one_producer() {
    let files = Files::new("turn");
    let h = restart_twice(&files);
    h.restart();
    files.go();
    assert!(wait(|| h.running()), "state {}", h.status().state);
    h.stop();
    assert!(h.ended(LONGEST));
    assert_eq!(files.log().matches("state starting").count(), 3, "{}", files.log());
}

#[test]
fn a_killed_app_leaves_its_producer_to_shut_down() {
    let files = Files::new("killed");
    let mut app = Command::new(std::env::current_exe().unwrap())
        .args(["--exact", "surface_host::tests::stand_in_app", "--nocapture"])
        .env(APP, &files.0)
        .spawn()
        .unwrap();
    let shown = wait(|| files.0.with_extension("shown").exists());
    app.kill().unwrap();
    app.wait().unwrap();
    assert!(shown, "{}", files.log());
    // It outlives the app and comes to its own end.
    std::thread::sleep(Duration::from_millis(500));
    assert_eq!(files.closed(), None);
    files.go();
    assert!(wait(|| files.closed().is_some()), "the producer went with the app");
    assert_eq!(files.closed().as_deref(), Some("4"));
}

#[test]
fn a_stopped_producer_that_fails_is_an_error_in_the_log() {
    for (code, error) in [("", false), ("5", true), ("7", true)] {
        let files = Files::new(&format!("fails{code}"));
        std::fs::write(&files.0, code).unwrap();
        let h = waiting(&files.0);
        assert!(wait(|| h.running()), "state {}", h.status().state);
        h.stop();
        assert!(h.ended(LONGEST));
        assert_eq!(files.log().lines().any(|l| l.starts_with("Error ")), error, "{}", files.log());
    }
}

/// The test program of the real producer library, for frames in plain memory without a graphics card:
/// `HVP_TEST_PRODUCER`, else the one that `surface/build.*` makes.
pub fn test_producer() -> Option<PathBuf> {
    let built = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../build/test_producer")
        .with_extension(std::env::consts::EXE_EXTENSION);
    let exe = std::env::var_os("HVP_TEST_PRODUCER").map(PathBuf::from).or_else(|| built.exists().then_some(built));
    if exe.is_none() {
        eprintln!("no test producer (surface/build.*, HVP_TEST_PRODUCER): skipped");
    }
    exe
}

/// Frames, input, app messages, a resize and a new start after a kill. Nothing draws the surface here, so the draws
/// are reported by hand.
#[test]
fn frames_and_messages_of_the_test_producer() {
    let Some(exe) = test_producer() else { return };
    let events: Arc<Mutex<Vec<Event>>> = Arc::default();
    let sink = events.clone();
    let h = start(Config { args: vec!["--no-gpu".into()], ..Config::new(exe) }, move |e| lock(&sink).push(e));
    let draw = |h: &SurfaceHost| {
        let newest = lock(&h.0.st).frames.back().map(|f| f.0);
        if let Some(frame_id) = newest {
            h.0.on_timing(FrameTiming {
                frame_id,
                submitted_at: Instant::now(),
                completed_at: None,
                gpu_start_seconds: None,
                gpu_end_seconds: None,
            });
        }
    };
    let size = |h: &SurfaceHost| h.snapshot().ok().map(|i| (i.w, i.h, i.px.len()));
    assert!(wait(|| size(&h) == Some((64, 48, 64 * 48 * 4))), "no frame; state {}", h.status().state);
    assert!(h.status().cpu);
    draw(&h);
    assert!(
        lock(&events)
            .iter()
            .any(|e| matches!(e, Event::Drawn(d) if (d.w, d.h) == (64, 48) && d.meta.contains("\"t0\":")))
    );

    let said = |text: &str| lock(&events).iter().any(|e| matches!(e, Event::App(b) if b == text.as_bytes()));
    assert!(h.send_app(b"hello") && wait(|| said("echo:hello")));
    h.input(&Input { mods: 1, key: "a".into(), ..Input::pointer(InputKind::KeyDown, 0, 0, 10.0, 20.0) });
    assert!(wait(|| said("input:5:10:20:a:1")));

    h.set_view_size(80, 60, 1.0);
    assert!(wait(|| {
        draw(&h);
        size(&h) == Some((80, 60, 80 * 60 * 4))
    }));
    let (frames, pid) = (h.counters().frames, h.child_pid());
    h.kill_producer();
    assert!(wait(|| {
        draw(&h);
        h.counters().restarts >= 1 && h.child_pid() != pid && h.counters().frames > frames
    }));
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn the_test_producer_shuts_down_step_by_step() {
    let Some(exe) = test_producer() else { return };
    let files = Files::new("library");
    // One that is busy, or whose renderer takes long, still ends by itself; one that hangs in a step does not.
    // A step that fails shows in the code.
    for (extra, code) in [("", 0), ("--busy 4000", 0), ("--release 4000", 0), ("--fail", 5), ("--hang gpu", 7)] {
        let args = ["--no-gpu"].into_iter().chain(extra.split_whitespace()).map(String::from).collect();
        let shutdown = ShutdownLimits { step: Duration::from_secs(2), ..Default::default() };
        let _ = std::fs::remove_file(files.0.with_extension("log"));
        let h = start(
            Config { args, shutdown, log: Some(file_log(files.0.with_extension("log"))), ..Config::new(&exe) },
            |_| {},
        );
        assert!(
            wait(|| if extra.contains("--busy") { h.running() } else { h.counters().frames > 0 }),
            "{}",
            files.log()
        );
        h.stop();
        assert!(h.ended(LONGEST));
        let log = files.log();
        assert!(log.contains(&format!("producer exited code={code}")) && !log.contains("by force"), "{log}");
        assert!(
            log.contains(if code != 7 { "[shutdown] let go of the shared picture" } else { "[shutdown] still at " }),
            "{log}"
        );
    }
}

#[test]
fn a_crash_loop_stops_with_the_last_error_lines() {
    let h = host("crash");
    assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
    let Some(Problem::Stopped { why, lines }) = h.problem() else { panic!("{:?}", h.problem()) };
    assert_eq!(why, Stop::Failures { count: 3, last: "exit code 2".into() });
    assert_eq!(
        (h.status().state, why.to_string().as_str()),
        (State::Failed, "the producer stopped 3 times in a row: exit code 2")
    );
    assert_eq!(lines, ["caf\u{fffd}.usda", "ERROR: no renderer matching Nothing"]);
    std::thread::sleep(Duration::from_millis(300));
    assert_eq!(h.counters().restarts, 2);
    // The user tries again: another three starts.
    h.restart();
    assert!(wait(|| h.counters().restarts == 5 && h.problem().is_some()), "restarts {}", h.counters().restarts);
    h.stop();
}

/// It ends the producer that is being created too, and does not excuse a later crash.
#[test]
fn a_restart_during_a_start_counts_once() {
    let files = Files::new("starting");
    let host: Arc<OnceLock<SurfaceHost>> = Arc::default();
    let (asker, asked, log) = (Arc::downgrade(&host), AtomicBool::new(false), file_log(files.0.with_extension("log")));
    let log: Log = Arc::new(move |level, text| {
        log(level, text);
        // The next thing the host does is to create the process.
        if text == "state starting" && !asked.swap(true, Ordering::Relaxed) {
            let Some(host) = asker.upgrade() else { return };
            assert!(wait(|| host.get().is_some()));
            host.get().unwrap().restart();
        }
    });
    let h = start(Config { log: Some(log), ..STAND_IN.config("silent") }, |_| {});
    assert!(host.set(h.clone()).is_ok());
    assert!(wait(|| h.counters().restarts == 1 && h.running()), "{}", files.log());
    let ends = || ["Info", "Error"].map(|level| files.log().matches(&format!("{level} producer gone")).count());
    assert_eq!(ends(), [1, 0], "{}", files.log());
    h.kill_producer();
    assert!(wait(|| h.counters().restarts == 2), "{}", files.log());
    assert_eq!(ends(), [1, 1], "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn a_silent_producer_is_reported_and_restarted_only_when_asked() {
    let h = host("silent");
    assert!(wait(|| h.running()), "state {}", h.status().state);
    assert_eq!(h.problem(), None);
    let pid = h.child_pid();
    assert_eq!(h.quiet(), None);
    age(&h);
    assert_eq!(h.problem(), Some(Problem::Unresponsive));
    assert!(h.quiet().is_some_and(|s| s >= 600), "{:?}", h.quiet());
    std::thread::sleep(Duration::from_millis(300));
    assert!(h.running() && h.child_pid() == pid && h.counters().restarts == 0);
    h.restart();
    assert!(wait(|| h.child_pid() != pid && h.running()), "state {}", h.status().state);
    assert_eq!((h.problem(), h.quiet()), (None, None));
    h.stop();
}

#[test]
fn an_answer_to_the_ping_clears_the_report() {
    let h = host("answer");
    assert!(wait(|| h.running()), "state {}", h.status().state);
    age(&h);
    assert!(wait(|| h.problem().is_none()));
    assert!(h.running() && h.counters().restarts == 0);
    h.stop();
}

#[test]
fn an_old_protocol_is_explained_and_not_retried() {
    let h = host("old");
    assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
    let Some(Problem::Stopped { why, .. }) = h.problem() else { panic!("{:?}", h.problem()) };
    assert_eq!(why, Stop::Protocol { oldest: 0, newest: 0 });
    assert_eq!(why.to_string(), "the producer speaks protocol 0, this side 1 to 2");
    assert_eq!(h.counters().restarts, 0);
    h.stop();
}

#[test]
fn a_producer_without_a_ping_is_not_judged_by_its_silence() {
    let h = start(Config { ping: None, ..STAND_IN.config("silent") }, |_| {});
    assert!(wait(|| h.running()), "state {}", h.status().state);
    age(&h);
    assert_eq!((h.problem(), h.quiet()), (None, None));
    h.stop();
}

/// No lock is held while a function of the app runs.
#[test]
fn the_apps_functions_can_ask_the_host() {
    for mode in ["crash", "silent", "badframe"] {
        let host: Arc<OnceLock<SurfaceHost>> = Arc::default();
        let (asker, calls) = (Arc::downgrade(&host), Arc::new(AtomicU64::new(0)));
        let count = calls.clone();
        let ask = move || {
            if let Some(h) = asker.upgrade().as_ref().and_then(|h| h.get()) {
                let _ = (h.status(), h.problem(), h.quiet(), h.counters(), h.child_pid(), h.snapshot());
                count.fetch_add(1, Ordering::Relaxed);
            }
        };
        let in_log = ask.clone();
        let h = start(Config { log: Some(Arc::new(move |_, _| in_log())), ..STAND_IN.config(mode) }, move |_| ask());
        assert!(host.set(h.clone()).is_ok());
        assert!(wait(|| h.running() || h.problem().is_some()), "state {}", h.status().state);
        age(&h);
        assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
        h.stop();
        assert!(h.ended(LONGEST));
        assert!(calls.load(Ordering::Relaxed) > 0);
    }
}

#[test]
fn a_number_that_the_producer_does_not_take_is_refused_when_the_host_is_made() {
    let most = Duration::from_millis(u32::MAX.into());
    let (over, limits) = (most + Duration::from_millis(1), ShutdownLimits::default());
    let shutdown = |shutdown| Config { shutdown, ..STAND_IN.config("silent") };
    let refused = [
        ("Config::pool", Config { pool: 1, ..STAND_IN.config("silent") }),
        ("Config::pool", Config { pool: 17, ..STAND_IN.config("silent") }),
        ("ShutdownLimits::answer", shutdown(ShutdownLimits { answer: Duration::MAX, ..limits })),
        ("ShutdownLimits::renderer", shutdown(ShutdownLimits { renderer: over, ..limits })),
        ("ShutdownLimits::step", shutdown(ShutdownLimits { step: over, ..limits })),
        ("ShutdownLimits::exit", shutdown(ShutdownLimits { exit: over, ..limits })),
    ];
    for (name, cfg) in refused {
        let producers = cfg.producers.clone();
        let made = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| start(cfg, |_| {})));
        let why = *made.err().expect(name).downcast::<String>().unwrap();
        assert!(why.starts_with(&format!("{name} must be ")), "{why}");
        assert_eq!(producers.running(), 0);
    }
    let longest = ShutdownLimits { answer: most, renderer: most, step: most, steps: u32::MAX, exit: most };
    let h = start(Config { pool: 16, ..shutdown(longest) }, |_| {});
    assert!(h.end_limit() > most);
    h.stop();
}

#[test]
fn an_app_can_forbid_restarts() {
    let h =
        start(Config { restarts: Restarts { failures: 1, ..Default::default() }, ..STAND_IN.config("crash") }, |_| {});
    assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
    assert!(
        matches!(h.problem(), Some(Problem::Stopped { why: Stop::Failures { count: 1, .. }, .. })),
        "{:?}",
        h.problem()
    );
    assert_eq!(h.counters().restarts, 0);
    h.stop();
}

#[test]
fn exit_code_5_has_both_its_meanings() {
    let restarts = Restarts { failures: 1, ..Default::default() };
    let h = start(Config { restarts, ..STAND_IN.config("exit 5 device removed") }, |_| {});
    assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
    let last = "the graphics device was lost, or a step of the shutdown failed".into();
    let Some(Problem::Stopped { why, .. }) = h.problem() else { panic!("{:?}", h.problem()) };
    assert_eq!(why, Stop::Failures { count: 1, last });
    h.stop();
}

#[cfg(not(windows))]
#[test]
fn a_rejected_cpu_frame_is_reported() {
    let h = host("badframe");
    assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
    assert!(matches!(h.problem(), Some(Problem::NotShown(NotShown::Rejected(_)))), "{:?}", h.problem());
    h.stop();
}

#[test]
fn an_end_the_app_explains_is_not_retried() {
    let explain: Explain = Arc::new(|e: &Exit| (e.code == Some(6)).then(|| e.lines[0].clone()));
    let h = start(Config { explain: Some(explain), ..STAND_IN.config("exit 6 no usable driver") }, |_| {});
    assert!(wait(|| h.problem().is_some()), "state {}", h.status().state);
    assert!(
        matches!(h.problem(), Some(Problem::Stopped { why: Stop::App(why), .. }) if why == "no usable driver"),
        "{:?}",
        h.problem()
    );
    std::thread::sleep(Duration::from_millis(300));
    assert_eq!(h.counters().restarts, 0);
    h.stop();
}
