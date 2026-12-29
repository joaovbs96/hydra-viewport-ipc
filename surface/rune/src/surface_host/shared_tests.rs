//! Shared pictures without a graphics card: an importer that reads them with the processor, against the test program of the
//! producer library, whose pictures are files, and against producers in Python that get them wrong.

use super::shared::{Done, Importer, Picture, Pictures, Plane, SharedFrame};
use super::tests::test_producer;
use super::*;
use crate::proto::ImportTarget;
use crate::testing::{Files, LONGEST, file_log, wait};
use rune::native_surface::{Format, Orient};
use std::io::Read;
use std::os::fd::OwnedFd;
use std::os::unix::fs::FileExt;

const ARGB8888: u32 = 0x3432_5241;

/// What the app of a test sees and does.
#[derive(Default)]
struct Screen {
    /// The frames shown: size and number, and whether their pixels are those of that number.
    shown: Vec<(u32, u32, u64, bool)>,
    fences: usize,
    flipped: usize,
    /// As Rune: the slot of the frame on screen stays taken until the next one is there.
    current: Option<Done>,
    /// Every slot stays taken.
    keep: bool,
    kept: Vec<Done>,
    /// The pool cannot be imported.
    refuse: bool,
    /// Drawing fails, which only shows when it is tried.
    broken: bool,
    launches: usize,
    /// How often the pictures that nobody opened were let go.
    forgotten: usize,
}

#[derive(Clone)]
struct Card {
    screen: Arc<Mutex<Screen>>,
    cap: u32,
    formats: Vec<(u32, u64)>,
}

struct Rows {
    screen: Arc<Mutex<Screen>>,
    file: std::fs::File,
    plane: Plane,
    size: (u32, u32),
}

impl Importer for Card {
    fn cap(&self) -> u32 {
        self.cap
    }

    fn target(&self) -> ImportTarget {
        ImportTarget { formats: self.formats.clone(), ..Default::default() }
    }

    fn spawn(&self, cmd: &mut std::process::Command) -> std::io::Result<std::process::Child> {
        lock(&self.screen).launches += 1;
        cmd.spawn()
    }

    fn forget(&self) {
        lock(&self.screen).forgotten += 1;
    }

    fn import(&self, pool: Pictures, producer: u32) -> Result<Vec<Box<dyn Picture>>, String> {
        assert!(producer != 0 && pool.gen_ != 0);
        assert_eq!((pool.format, pool.fourcc, pool.modifier), (Format::Bgra, ARGB8888, 0));
        if lock(&self.screen).refuse {
            return Err("this card takes nothing".into());
        }
        let size = (pool.w, pool.h);
        let one = |(fd, plane): (OwnedFd, Plane)| -> Box<dyn Picture> {
            Box::new(Rows { screen: self.screen.clone(), file: fd.into(), plane, size })
        };
        Ok(pool.descriptors.into_iter().zip(pool.slots).map(one).collect())
    }
}

impl Picture for Rows {
    fn push(&self, _: &NativeSurface, frame: SharedFrame, done: Done) -> Result<(), String> {
        if let Some(fence) = frame.fence {
            // Signalled from the start: the read ends at once.
            assert_eq!(std::fs::File::from(fence).read(&mut [0]).unwrap(), 0);
            lock(&self.screen).fences += 1;
        }
        // The number in the first two cells of each row, a hexadecimal digit in each channel.
        let stamp = |row: u32| {
            let mut px = [0; 32];
            let at = u64::from(self.plane.offset) + u64::from(row) * u64::from(self.plane.stride);
            self.file.read_exact_at(&mut px, at).unwrap();
            [6, 5, 4, 22, 21, 20].iter().fold(0, |n, i| n * 16 + u64::from(px[*i] / 17))
        };
        let right = stamp(0) == frame.seq && stamp(self.size.1 - 1) == frame.seq;
        let mut screen = lock(&self.screen);
        screen.flipped += usize::from(frame.orient == Orient::FLIP_V);
        let before = if screen.broken {
            drop(screen);
            done.failed("cannot be drawn".into());
            return Ok(());
        } else if screen.keep {
            screen.kept.push(done);
            None
        } else {
            screen.current.replace(done)
        };
        screen.shown.push((self.size.0, self.size.1, frame.seq, right));
        // Gives its slot back, which asks the host.
        drop(screen);
        drop(before);
        Ok(())
    }
}

fn card() -> Card {
    Card { screen: Arc::default(), cap: proto::CAP_DMABUF, formats: vec![(ARGB8888, 0)] }
}

fn start(cfg: Config, card: &Card) -> SurfaceHost {
    let view = View { w: 64, h: 48, dpr: 1.0, visible: true };
    SurfaceHost::with(cfg, NativeSurface::new(), view, Box::new(|_| {}), Some(Box::new(card.clone())))
}

/// The test producer with these arguments, and its log.
fn producer(test: &str, args: &[&str]) -> Option<(Config, Files)> {
    let files = Files::new(test);
    let mut cfg = Config::new(test_producer()?);
    cfg.args = ["--share-files", "--fps", "240"].iter().chain(args).map(|a| a.to_string()).collect();
    cfg.log = Some(file_log(files.0.with_extension("log")));
    Some((cfg, files))
}

/// Waits for that many more frames of this size; every frame so far had the right pixels.
fn shows(card: &Card, more: usize, size: (u32, u32)) -> bool {
    let before = lock(&card.screen).shown.len();
    let ok = wait(|| lock(&card.screen).shown[before..].iter().filter(|f| (f.0, f.1) == size).count() >= more);
    ok && lock(&card.screen).shown.iter().all(|f| f.3)
}

fn has_pixels(h: &SurfaceHost) -> bool {
    h.snapshot().is_ok()
}

fn falls_back(h: &SurfaceHost, files: &Files, why: &str) {
    assert!(wait(|| has_pixels(h)), "{}", files.log());
    assert_eq!((h.status().cpu, h.status().reason), (true, why.to_string()));
    let log = files.log();
    assert_eq!(log.matches("falling back to CPU frames").count(), 1, "{log}");
    assert!(log.contains(&format!("falling back to CPU frames: {why}")), "{log}");
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn shared_pictures_through_a_resize_and_a_new_start() {
    let Some((cfg, files)) = producer("shared", &["--fence", "--bottom-up"]) else { return };
    let card = card();
    let h = start(cfg, &card);
    assert!(shows(&card, 20, (64, 48)), "{}", files.log());
    h.set_view_size(100, 80, 1.0);
    assert!(shows(&card, 20, (100, 80)), "{}", files.log());
    let pid = h.child_pid();
    h.kill_producer();
    assert!(wait(|| h.child_pid() != pid && h.running()), "{}", files.log());
    // The slot on screen is one of the producer that is gone.
    assert!(shows(&card, 20, (100, 80)), "{}", files.log());
    assert!(!h.status().cpu && !has_pixels(&h));
    {
        let screen = lock(&card.screen);
        assert!(screen.fences >= 60 && screen.launches == 2, "{} {}", screen.fences, screen.launches);
        assert_eq!(screen.flipped, screen.shown.len());
    }
    h.stop();
    assert!(h.ended(LONGEST));
    let log = files.log();
    assert!(log.contains("frames come on the graphics card") && !log.contains("falling back"), "{log}");
}

#[test]
fn pictures_that_a_producer_left_behind_are_let_go_at_its_end() {
    let Some((cfg, files)) = producer("left-behind", &[]) else { return };
    let card = card();
    let h = start(cfg, &card);
    assert!(shows(&card, 1, (64, 48)), "{}", files.log());
    let before = lock(&card.screen).forgotten;
    h.stop();
    assert!(h.ended(LONGEST));
    assert_eq!(lock(&card.screen).forgotten, before + 1);
}

#[test]
fn a_pool_that_cannot_be_imported() {
    let Some((cfg, files)) = producer("refused", &[]) else { return };
    let card = card();
    lock(&card.screen).refuse = true;
    let h = start(cfg, &card);
    falls_back(&h, &files, "import-error: this card takes nothing");
    assert!(files.log().contains("mode cpu=1 import-error: this card takes nothing"), "{}", files.log());
}

#[test]
fn a_frame_that_cannot_be_drawn() {
    let Some((cfg, files)) = producer("broken", &["--fence"]) else { return };
    let card = card();
    let h = start(cfg, &card);
    assert!(shows(&card, 5, (64, 48)), "{}", files.log());
    lock(&card.screen).broken = true;
    falls_back(&h, &files, "import-error: cannot be drawn");
}

#[test]
fn a_producer_that_cannot_share_the_next_pool() {
    let Some((cfg, files)) = producer("next-pool", &["--fail-pool", "2"]) else { return };
    let card = card();
    let h = start(cfg, &card);
    assert!(shows(&card, 5, (64, 48)), "{}", files.log());
    h.set_view_size(100, 80, 1.0);
    falls_back(&h, &files, "no pictures, as asked");
}

#[test]
fn slots_that_do_not_come_back_stop_the_frames() {
    let Some((cfg, files)) = producer("kept", &[]) else { return };
    let card = card();
    lock(&card.screen).keep = true;
    let h = start(cfg, &card);
    assert!(wait(|| lock(&card.screen).shown.len() == 3), "{}", files.log());
    std::thread::sleep(Duration::from_millis(300));
    assert_eq!(lock(&card.screen).shown.len(), 3);
    let kept = std::mem::take(&mut lock(&card.screen).kept);
    lock(&card.screen).keep = false;
    drop(kept);
    assert!(shows(&card, 10, (64, 48)), "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn frames_through_the_connection_when_one_side_does_not_share() {
    let checks = |test: &str, card: Card, change: fn(&mut Config), why: &str| {
        let Some((mut cfg, files)) = producer(test, &[]) else { return };
        change(&mut cfg);
        let h = start(cfg, &card);
        assert!(wait(|| has_pixels(&h)), "{}", files.log());
        assert_eq!((h.status().cpu, h.status().reason), (true, why.to_string()));
        assert!(lock(&card.screen).shown.is_empty());
        h.stop();
        assert!(h.ended(LONGEST));
        assert!(!files.log().contains("import-error"), "{}", files.log());
    };
    checks("forced", card(), |c| c.force_cpu = true, "requested");
    let forced: fn(&mut Config) =
        |c| c.env = Some(std::env::vars().chain([("HVP_FRAMES".into(), "cpu".into())]).collect());
    checks("variable", card(), forced, "producer sends CPU frames only");
    checks("other-kind", Card { cap: proto::CAP_IOSURFACE, ..card() }, |_| {}, "producer sends CPU frames only");
    checks("not-yet", Card { cap: 0, ..card() }, |_| {}, "no texture import");
    checks("formats", Card { formats: vec![], ..card() }, |_| {}, "the app imports no format");
}

/// Says hello as a producer that shares, after the messages of `$EARLY`. Connects to the second socket, sends there each
/// message of `$HANDLES` (kind, gen, number and how many descriptors) and then the messages of `$POOL`, `$FRAME` and
/// `$MORE`. Each line of `$EARLY` and `$MORE` is a kind and its text. Writes down the releases and the mode requests that
/// it gets.
const WRONG: &str = r#"
import os, socket, struct, sys
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[sys.argv.index("--hvp-pipe") + 1])
def send(kind, text):
    body = struct.pack("<I", len(text)) + text.encode()
    s.sendall(struct.pack("<IHH", len(body), kind, 0) + body)
def read():
    head = s.recv(8, socket.MSG_WAITALL)
    if len(head) < 8: sys.exit()
    n, kind, _ = struct.unpack("<IHH", head)
    return kind, s.recv(n, socket.MSG_WAITALL) if n else b""
env = os.environ.get
def send_lines(name):
    for line in env(name, "").splitlines():
        kind, text = line.split(" ", 1)
        send(int(kind), text)
send_lines("EARLY")
send(1, '{"v": 1, "vmax": 2, "capsMask": %s, "pid": %s}' % (env("CAPS", 10), env("HELLO_PID", os.getpid())))
_, welcome = read()
second = socket.socket(socket.AF_UNIX)
if "HANDLES" in os.environ:
    (n,) = struct.unpack_from("<H", welcome, 26)
    second.connect(welcome[28:28 + n].decode())
    for one in filter(None, os.environ["HANDLES"].split(",")):
        kind, gen, number, count = map(int, one.split())
        fds = [os.open("/dev/null", os.O_RDONLY) for _ in range(count)]
        socket.send_fds(second, [struct.pack("<IIQ", kind, gen, number)], fds)
for kind, name in (2, "POOL"), (3, "FRAME"):
    if name in os.environ:
        send(kind, os.environ[name])
send_lines("MORE")
while True:
    kind, body = read()
    if kind in (102, 108):
        print(kind, body.hex(), file=sys.stderr, flush=True)
"#;

fn wrong(test: &str, env: &[(&str, &str)]) -> (SurfaceHost, Files) {
    wrong_for(&card(), test, env)
}

fn wrong_for(card: &Card, test: &str, env: &[(&str, &str)]) -> (SurfaceHost, Files) {
    let files = Files::new(test);
    let mut cfg = Config::new("python3");
    cfg.args = vec!["-c".into(), WRONG.into()];
    cfg.env = Some(std::env::vars().chain(env.iter().map(|(k, v)| (k.to_string(), v.to_string()))).collect());
    cfg.log = Some(file_log(files.0.with_extension("log")));
    (start(cfg, card), files)
}

/// The frame of the first slot of pool 2.
const FRAME: &str = r#"{"gen":2,"slot":0,"seq":5}"#;

fn pool(gen_: u32, slots: usize) -> String {
    let buffers = vec![r#"{"stride":256,"offset":0}"#; slots].join(",");
    format!(
        r#"{{"gen":{gen_},"w":64,"h":48,"format":"bgra","fourcc":{ARGB8888},"modifier":"0","buffers":[{buffers}]}}"#
    )
}

#[test]
fn descriptors_that_do_not_fit_end_the_sharing_and_not_the_connection() {
    let (one, two) = (pool(1, 1), pool(1, 2));
    let fenced = Some(r#"{"gen":1,"slot":0,"seq":5,"fence":true}"#);
    let cases: [(&str, Option<&str>, &str, Option<&str>, &str); 12] = [
        ("few", Some("1 1 2 1"), &two, None, "1 descriptors, not 2"),
        ("many", Some("1 1 2 16"), &two, None, "16 descriptors, not 2"),
        ("other-count", Some("1 1 3 2"), &two, None, "descriptors for 3 pictures, not 2"),
        ("later", Some("1 2 2 2"), &two, None, "the descriptors of a later message came"),
        ("kind", Some("9 1 2 2"), &two, None, "descriptors of an unknown kind, 9"),
        ("missing", Some(""), &two, None, "the descriptors did not come: "),
        ("no-connection", None, &two, None, "the producer did not connect to the socket for the pictures"),
        ("none", Some(""), &pool(1, 0), None, "a pool of 0 pictures"),
        ("huge", Some(""), &pool(1, 5000), None, "a pool of 5000 pictures"),
        ("format", Some("1 1 1 1"), &one.replace("bgra", "nv12"), None, "unsupported pool format nv12"),
        ("no-fence", Some("1 1 1 1"), &one, fenced, "the descriptors did not come: "),
        ("later-fence", Some("1 1 1 1,2 1 6 1"), &one, fenced, "the descriptors of a later message came"),
    ];
    for (test, handles, pool, frame, why) in cases {
        let env = [("POOL", Some(pool)), ("HANDLES", handles), ("FRAME", frame)];
        let env: Vec<_> = env.into_iter().filter_map(|(k, v)| Some((k, v?))).collect();
        let (h, files) = wrong(&format!("wrong-{test}"), &env);
        let why = format!("import-error: {why}");
        let sent: String = why.bytes().map(|b| format!("{b:02x}")).collect();
        assert!(wait(|| files.log().contains(&format!("108 01{sent}"))), "{test}: {}", files.log());
        assert_eq!(files.log().contains("102 0100000000000000"), frame.is_some(), "{}", files.log());
        assert!(h.status().reason.starts_with(&why) && h.running() && h.counters().restarts == 0, "{}", files.log());
        h.stop();
        assert!(h.ended(LONGEST));
    }
}

#[test]
fn a_hello_that_names_another_process_shares_no_pictures() {
    for (cap, caps) in [(proto::CAP_IOSURFACE, "6"), (proto::CAP_DMABUF, "10")] {
        let card = Card { cap, ..card() };
        let own: &[_] = &[("CAPS", caps)];
        let cases =
            [("own", own, ""), ("other", &[own[0], ("HELLO_PID", "1")], "the producer's hello names another process")];
        for (test, env, why) in cases {
            let (h, files) = wrong_for(&card, &format!("hello-{test}-{cap}"), env);
            assert!(wait(|| h.running()), "{}", files.log());
            assert_eq!((h.status().cpu, h.status().reason.as_str()), (!why.is_empty(), why), "{}", files.log());
            h.stop();
            assert!(h.ended(LONGEST));
        }
    }
}

#[test]
fn pictures_before_the_hello_are_passed_over() {
    let early = format!("2 {}\n3 {}", pool(1, 1), r#"{"gen":1,"slot":0,"seq":5}"#);
    let (h, files) = wrong("early", &[("EARLY", &early)]);
    assert!(wait(|| h.running()), "{}", files.log());
    assert!(!h.status().cpu, "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn a_producer_that_shares_again_is_asked_for_pixels_once() {
    let cpu = r#"8 {"mode":"cpu","gen":1,"why":"tired"}"#;
    let again = format!("{cpu}\n2 {}\n3 {}\n3 {}", pool(2, 1), FRAME, FRAME.replace("\"seq\":5", "\"seq\":6"));
    let (h, files) = wrong("again", &[("HANDLES", "1 1 1 1,1 2 1 1"), ("POOL", &pool(1, 1)), ("MORE", &again)]);
    // Both frames go back, and the request comes before them.
    assert!(wait(|| files.log().matches("102 0200000000000000").count() == 2), "{}", files.log());
    let asked = |log: &str| log.matches("108 017469726564").count();
    assert_eq!((asked(&files.log()), files.log().matches("108 ").count()), (1, 1), "{}", files.log());
    assert_eq!(h.status().reason, "tired");
    assert_eq!(files.log().matches("no straight alpha").count(), 1, "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn descriptors_of_earlier_messages_are_passed_over() {
    let env = [("HANDLES", "1 1 3 3,2 1 8 1,1 2 1 1,2 2 4 1,2 2 5 1"), ("POOL", &*pool(2, 1))];
    // The slot is not in the pool: only the way to its fence counts here.
    let frame = ("FRAME", r#"{"gen":2,"slot":3,"seq":5,"fence":true}"#);
    let (h, files) = wrong("earlier", &[env[0], env[1], frame]);
    assert!(wait(|| files.log().contains("102 0200000003000000")), "{}", files.log());
    assert!(files.log().contains("pool gen 2 64x48 imported") && !h.status().cpu, "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}
