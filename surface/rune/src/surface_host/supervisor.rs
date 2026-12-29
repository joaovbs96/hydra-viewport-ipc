//! Starts a producer, waits for its end and starts the next one.

use super::textures::adapter_luid;
use super::{Child, Conn, Life, Shared, lock};
use crate::config::{Exit, Level};
use crate::exit::{clean_exit, exit_text, loader_failure};
use crate::health::{Failures, Health};
use crate::ipc::{self, Handle, PipeServer};
use crate::output::{FirstLines, Tail, lossy_lines};
use crate::proto;
use crate::status::{State, Stop};
use std::io::BufReader;
#[cfg(windows)]
use std::os::windows::io::AsRawHandle;
use std::path::Path;
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{Receiver, channel};
use std::sync::{Arc, Mutex, Weak};
use std::time::{Duration, Instant};

/// Time a producer gets beyond its own limits before it is ended by force. A process that is ended while the
/// graphics card works for it can make the driver fail for the whole system, so this is the last resort.
pub const FORCE_AFTER: Duration = Duration::from_secs(5);

/// Time for a producer ended by force to go; past it nobody waits for it any more.
pub const EXIT_TIMEOUT: Duration = Duration::from_secs(10);

/// How long a new producer waits for the one before it, which then goes on ending beside it.
pub const NEXT_WAIT: Duration = Duration::from_millis(2500);

impl Shared {
    fn change_life(&self, change: impl FnOnce(&mut Life)) {
        change(&mut lock(&self.life));
        self.life_changed.notify_all();
    }

    /// Lets go of the producer's textures, then asks it to quit.
    pub fn dismiss(self: &Arc<Self>, child: &Arc<Child>) {
        self.expect_end(child);
        lock(&self.st).textures.let_go();
        // Not under the lock: a frozen producer blocks the sending until `expect_end` closes the connection.
        let link = lock(&child.link).clone();
        // One that has not been welcomed reads no messages yet: it ends when its connection does.
        if let Some(c) = link.filter(|c| !c.send(proto::QUIT, &[])) {
            c.pipe.close();
        }
    }

    /// The producer has to end by itself from now on; one that is still there past all its own limits no
    /// longer answers at all, and is ended by force.
    fn expect_end(self: &Arc<Self>, child: &Arc<Child>) {
        if child.leaving.swap(true, Ordering::AcqRel) {
            return;
        }
        let (me, child) = (self.clone(), child.clone());
        std::thread::spawn(move || {
            let t0 = Instant::now();
            let gone = |until: Duration| {
                while !child.ended.load(Ordering::Acquire) && t0.elapsed() < until {
                    std::thread::sleep(Duration::from_millis(20));
                }
                child.ended.load(Ordering::Acquire)
            };
            if gone(NEXT_WAIT) {
                return;
            }
            me.logln(&format!("producer still shuts down after {:.1} s", t0.elapsed().as_secs_f64()));
            // The supervisor goes on without it.
            let link = lock(&child.link).clone();
            if let Some(c) = link {
                c.pipe.close();
            }
            if gone(me.cfg.shutdown.total() + FORCE_AFTER) {
                return;
            }
            me.log(
                Level::Error,
                &format!("producer does not end: ended by force after {:.1} s", t0.elapsed().as_secs_f64()),
            );
            ipc::terminate(child.process.0);
        });
    }

    pub fn supervise(self: Arc<Self>) {
        let mut failures = Failures::new(self.cfg.restarts);
        while !lock(&self.st).stopped {
            let started = Instant::now();
            let end = self.run_once(&mut failures);
            if lock(&self.st).stopped {
                break;
            }
            let lived = started.elapsed();
            let (delay, level, fatal) = {
                let mut st = lock(&self.st);
                let delay = failures.ended(lived, st.got_frame);
                if delay.is_none() && !st.restart {
                    st.fatal.get_or_insert(Stop::Failures { count: self.cfg.restarts.failures.max(1), last: end });
                }
                (delay.unwrap_or_default(), if st.restart { Level::Info } else { Level::Error }, st.fatal.clone())
            };
            if let Some(why) = &fatal {
                self.log(level, &format!("not restarting the producer: {why}"));
                self.set_state(State::Failed);
            } else {
                self.log(
                    level,
                    &format!("producer gone after {:.1} s, restart in {} ms", lived.as_secs_f64(), delay.as_millis()),
                );
                self.set_state(State::Restarting(delay));
            }
            let until = Instant::now() + delay;
            while fatal.is_some() || Instant::now() < until {
                let st = lock(&self.st);
                if st.stopped || st.restart {
                    break;
                }
                drop(st);
                std::thread::sleep(Duration::from_millis(20));
            }
            let mut st = lock(&self.st);
            if std::mem::take(&mut st.restart) {
                failures = Failures::new(self.cfg.restarts);
                st.fatal = None;
            }
            if !st.stopped {
                lock(&self.counters).restarts += 1;
            }
        }
        self.set_state(State::Stopped);
        self.change_life(|l| l.supervised = false);
    }

    /// Counts a producer in, once at most one earlier one still runs. False when the host is stopped before that.
    fn count_in(&self) -> bool {
        let mut told = false;
        while !self.cfg.producers.enter() {
            if lock(&self.st).stopped {
                return false;
            }
            if !std::mem::replace(&mut told, true) {
                self.set_state(State::Waiting);
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        true
    }

    /// Runs the producer until it ends; returns how it ended.
    fn run_once(self: &Arc<Self>, failures: &mut Failures) -> String {
        *lock(&self.tail) = Tail::default();
        let name = launch_name();
        let pipe = match PipeServer::create(&name) {
            Ok(p) => p,
            Err(e) => {
                self.logln(&e);
                return e;
            }
        };
        let mut cmd = self.command(&name);
        if !self.count_in() {
            return "it was stopped before its start".into();
        }
        // A restart that was asked for during the wait is this start.
        if std::mem::take(&mut lock(&self.st).restart) {
            *failures = Failures::new(self.cfg.restarts);
        }
        self.set_state(State::Starting);
        #[cfg(windows)]
        let started = cmd.spawn();
        #[cfg(unix)]
        let started = self.spawn(&mut cmd);
        let mut child = match started {
            Ok(c) => c,
            Err(e) => {
                self.cfg.producers.leave();
                self.logln(&format!("spawn failed: {e}"));
                return format!("it could not be started ({e})");
            }
        };
        let child_pid = child.id();
        #[cfg(windows)]
        let process = Handle(ipc::dup_own(child.as_raw_handle() as usize).unwrap_or(std::ptr::null_mut()));
        #[cfg(unix)]
        let process = Handle(child_pid as i32);
        let this =
            Arc::new(Child { process, ended: AtomicBool::new(false), leaving: Arc::default(), link: Mutex::new(None) });
        self.change_life(|l| l.producers += 1);
        *lock(&self.child) = Some(this.clone());
        // The surface outlives the producer: an earlier one's error is not this one's.
        if !cfg!(windows) {
            self.surface.set_error(None);
        }
        {
            let mut st = lock(&self.st);
            st.child_pid = child_pid;
            st.drawn = false;
            st.got_frame = false;
            st.not_shown = None;
            st.undrawn_since = None;
            st.health = Health::new(self.cfg.limits);
            st.quiet = None;
        }
        let errors = self.follow_output(&mut child);
        let epoch = self.epoch.fetch_add(1, Ordering::AcqRel) + 1;
        let exit = self.follow_end(child, this.clone(), errors.clone(), epoch);
        // `stop` and `restart` found no process to ask while this one was being created.
        let unwanted = {
            let st = lock(&self.st);
            st.stopped || st.restart
        };
        if unwanted {
            self.dismiss(&this);
        }
        let (mut greeted, mut connected) = (false, false);
        let asked = Instant::now();
        if pipe.connect(child_pid, self.cfg.limits.start, || !this.ended.load(Ordering::Acquire)) {
            connected = true;
            let conn = Arc::new(Conn {
                pipe,
                epoch,
                welcomed: AtomicBool::new(false),
                dark_edges: Default::default(),
                since: Instant::now(),
                leaving: this.leaving.clone(),
                #[cfg(unix)]
                handles: Mutex::default(),
                #[cfg(unix)]
                producer: Default::default(),
                #[cfg(unix)]
                sends_cpu: Default::default(),
            });
            *lock(&self.conn) = Some(conn.clone());
            *lock(&this.link) = Some(conn.clone());
            // Asked to quit before it was connected; or, with its socket held open by another process, already gone.
            if this.leaving.load(Ordering::Acquire) || (cfg!(unix) && this.ended.load(Ordering::Acquire)) {
                conn.pipe.close();
            }
            self.read_loop(&conn);
            greeted = conn.welcomed.load(Ordering::Acquire);
            *lock(&self.conn) = None;
            conn.pipe.close();
        } else {
            self.logln("producer never connected");
            drop(pipe);
        }
        let mute = !greeted && asked.elapsed() >= self.cfg.limits.start;
        // Without its connection it shuts down by itself. It goes on beside the next one when that takes long.
        self.expect_end(&this);
        let status = exit.recv_timeout(NEXT_WAIT).ok().flatten();
        let code = status.and_then(|s| s.code());
        let mut lines = lock(&errors).lines.clone();
        let mut fatal = if greeted { None } else { loader_failure(code.unwrap_or(-1), &lines) };
        if let Some(explain) = &self.cfg.explain {
            lines.extend(lock(&self.tail).lines());
            fatal = explain(&Exit { code, lines: &lines }).map(Stop::App).or(fatal);
        }
        if fatal.is_some() {
            lock(&self.st).fatal = fatal;
        }
        *lock(&self.child) = None;
        self.on_producer_gone();
        match (status, greeted) {
            (_, false) if mute => format!(
                "it did not {} within {} s",
                if connected { "answer" } else { "connect" },
                self.cfg.limits.start.as_secs()
            ),
            (None, _) => "its connection closed, but it does not end".into(),
            (Some(s), _) => exit_text(s),
        }
    }

    /// The producer's command line; it connects to `name`.
    fn command(&self, name: &str) -> Command {
        let limits = &self.cfg.shutdown;
        // The producer takes 0 for no limit.
        let ms = |limit: Duration| limit.as_millis().max(1).to_string();
        // A name alone is looked for on the `PATH`.
        let exe = &self.cfg.exe;
        let path = exe.parent().filter(|d| *d != Path::new("")).and_then(|_| std::path::absolute(exe).ok());
        // The standard library forks for a name that it looks for on another `PATH`, and the producer of a fork cannot
        // send its pictures here.
        #[cfg(target_os = "macos")]
        let found = self.cfg.env.as_ref().filter(|_| path.is_none()).and_then(|env| ipc::on_path(exe, env));
        #[cfg(not(target_os = "macos"))]
        let found = None;
        let mut cmd = Command::new(path.as_ref().or(found.as_ref()).unwrap_or(exe));
        // The app's working folder may be anybody's, and Windows and Python load libraries and modules from it.
        if let Some(dir) = path.as_ref().and_then(|p| p.parent()) {
            cmd.current_dir(dir);
        }
        cmd.args(&self.cfg.args)
            .args(["--hvp-pipe", name, "--hvp-pool", &self.cfg.pool.to_string()])
            // Rune multiplies the colours with their alpha itself, and cannot be told that they are already.
            .args(["--hvp-format", "bgra8", "--hvp-colorspace", "srgb", "--hvp-alpha", "straight"])
            .args(["--hvp-answer-limit", &ms(limits.answer)])
            .args(["--hvp-renderer-limit", &ms(limits.renderer)])
            .args(["--hvp-step-limit", &ms(limits.step)])
            .args(["--hvp-exit-limit", &ms(limits.exit)])
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        // Windows would open a console window for a console program of a windowed one.
        #[cfg(windows)]
        std::os::windows::process::CommandExt::creation_flags(
            &mut cmd,
            windows_sys::Win32::System::Threading::CREATE_NO_WINDOW,
        );
        #[cfg(unix)]
        ipc::own_group(&mut cmd);
        if let Some(luid) = adapter_luid() {
            cmd.args(["--hvp-luid", &format!("{luid:x}")]);
        }
        if let Some(env) = &self.cfg.env {
            cmd.env_clear().envs(env.iter().map(|(k, v)| (k, v)));
        }
        cmd
    }

    /// Puts the producer's output into the log while it comes, and gives the start of its error output.
    fn follow_output(self: &Arc<Self>, child: &mut std::process::Child) -> Arc<Mutex<FirstLines>> {
        let errors: Arc<Mutex<FirstLines>> = Arc::default();
        if let Some(out) = child.stdout.take() {
            let me = Arc::downgrade(self);
            std::thread::spawn(move || lossy_lines(BufReader::new(out), |line| said(&me, "out", &line)));
        }
        if let Some(err) = child.stderr.take() {
            let (me, errors) = (Arc::downgrade(self), errors.clone());
            std::thread::spawn(move || {
                lossy_lines(BufReader::new(err), |line| {
                    lock(&errors).take(&line);
                    said(&me, "err", &line);
                });
                lock(&errors).ended = true;
            });
        }
        errors
    }

    /// Waits for the end of the process in a thread, which clears up after it and then sends how it ended.
    fn follow_end(
        self: &Arc<Self>,
        mut process: std::process::Child,
        child: Arc<Child>,
        errors: Arc<Mutex<FirstLines>>,
        epoch: u64,
    ) -> Receiver<Option<std::process::ExitStatus>> {
        let (tx, rx) = channel();
        let me = self.clone();
        std::thread::spawn(move || {
            let status = process.wait().ok();
            child.ended.store(true, Ordering::Release);
            let greeted = lock(&child.link).as_ref().is_some_and(|c| c.welcomed.load(Ordering::Acquire));
            // A process it started can inherit the socket and hold it open, and the read would not end.
            #[cfg(unix)]
            if let Some(c) = lock(&child.link).take() {
                c.pipe.close();
            }
            // Its last output can arrive after its exit.
            let t0 = Instant::now();
            while !lock(&errors).ended && t0.elapsed() < Duration::from_millis(500) {
                std::thread::sleep(Duration::from_millis(10));
            }
            let code = status.and_then(|s| s.code());
            let level = if clean_exit(code, greeted) { Level::Info } else { Level::Error };
            me.log(level, &format!("producer exited code={}", code.unwrap_or(-1)));
            me.reclaim(epoch);
            let _ = tx.send(status);
            me.cfg.producers.leave();
            me.change_life(|l| l.producers -= 1);
        });
        rx
    }

    fn on_producer_gone(&self) {
        // Pictures that came without their message would stay as long as the host.
        #[cfg(unix)]
        if let Some(i) = &self.importer {
            i.forget();
        }
        let mut st = lock(&self.st);
        st.textures.let_go();
        st.unresponsive = false;
        st.undrawn_since = None;
        st.frames.clear();
    }
}

/// A line of the producer's output (`tag`: which one).
fn said(me: &Weak<Shared>, tag: &str, line: &str) {
    let Some(me) = me.upgrade() else { return };
    lock(&me.st).health.heard();
    // The lines of its shutdown come after the reason for it.
    if tag == "err" && !line.starts_with("[shutdown] ") {
        lock(&me.tail).push(line);
    }
    me.logln(&format!("producer {tag}: {line}"));
}

/// The name of the pipe or socket of one launch. The count sets it apart from the app's other launches, also from those
/// at the same moment, and the random number from what an ended process with the same id left behind.
pub fn launch_name() -> String {
    static LAUNCHES: AtomicU64 = AtomicU64::new(0);
    ipc::pipe_name(std::process::id(), LAUNCHES.fetch_add(1, Ordering::Relaxed), random())
}

/// A number that nobody can guess: the standard library takes the keys of its hashes from the system.
fn random() -> u64 {
    std::hash::BuildHasher::hash_one(&std::hash::RandomState::new(), 0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn each_launch_gets_a_name_of_its_own() {
        assert_ne!(random(), random());
    }

    #[test]
    fn a_producer_is_asked_for_the_alpha_that_rune_takes() {
        let h = crate::testing::start(crate::Config::new("no-such-producer"), |_| {});
        let cmd = h.0.command("socket");
        h.stop();
        let args: Vec<_> = cmd.get_args().collect();
        assert!(args.windows(2).any(|a| a == ["--hvp-alpha", "straight"]), "{args:?}");
    }

    #[test]
    fn a_producer_runs_in_its_own_folder() {
        let command = |exe: &str| {
            let h = crate::testing::start(crate::Config::new(exe), |_| {});
            let cmd = h.0.command("socket");
            h.stop();
            (cmd.get_program().to_owned(), cmd.get_current_dir().map(|d| d.to_owned()))
        };
        let here = std::env::current_dir().unwrap().join("no");
        assert_eq!(command("no/producer"), (here.join("producer").into_os_string(), Some(here)));
        assert_eq!(command("no-such-producer"), ("no-such-producer".into(), None));
    }

    /// Several hosts of one app can start their producers in the same microsecond.
    #[test]
    fn launches_at_the_same_moment_do_not_meet() {
        let threads = 8;
        let (moment, errors) = (std::sync::Barrier::new(threads), Mutex::new(Vec::new()));
        std::thread::scope(|s| {
            for _ in 0..threads {
                s.spawn(|| {
                    for _ in 0..200 {
                        moment.wait();
                        let server = PipeServer::create(&launch_name());
                        moment.wait();
                        lock(&errors).extend(server.err());
                    }
                });
            }
        });
        assert_eq!(*lock(&errors), Vec::<String>::new());
    }
}
