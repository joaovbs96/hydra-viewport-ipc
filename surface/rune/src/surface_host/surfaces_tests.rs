//! Real IOSurfaces, from the test program of the producer library and, if asked, from the Hydra host. They go into a
//! `NativeSurface` that nobody draws: no window and, but for the ignored tests, no graphics card.
//!
//! `cargo test rune_draws -- --ignored` draws them with Rune's renderer into a texture.
//!
//! The other ignored tests draw with a Hydra host, one after the other: `cargo test the_hydra_host -- --ignored
//! --test-threads 1`. `HVP_TEST_HOST` is its path, `HVP_TEST_RENDERER` the id of a renderer other than Storm, and
//! `HVP_TEST_ARGS` has more options for the host, such as `--setting` for a renderer that has to finish soon.

use super::super::tests::test_producer;
use super::super::*;
use super::*;
use crate::testing::{Files, LONGEST, file_log, wait};
use rune::gpu;
use rune::native_surface::{Orient, SurfaceDraw, SurfaceRenderer, note_device};
use serde_json::Value;
use std::path::{Path, PathBuf};
use std::process::Child;
use std::sync::Arc;

/// A frame as it came: its number, size, whether the rows go bottom up, and the rows in BGRA order.
#[derive(Clone, Default)]
struct Seen {
    seq: u64,
    w: u32,
    h: u32,
    bottom_up: bool,
    px: Vec<u8>,
}

/// The real importer, with a look at each picture before Rune gets it.
#[derive(Clone)]
struct Eye {
    real: Arc<Surfaces>,
    newest: Arc<Mutex<Seen>>,
    /// The frames that came, and those whose number is not in their pixels.
    count: Arc<Mutex<(usize, usize)>>,
    /// The numbers of the frames that came.
    seqs: Arc<Mutex<Vec<u64>>>,
}

struct Watched(Eye, Shown);

impl Eye {
    fn new() -> Self {
        Self {
            real: Arc::new(Surfaces::new().unwrap()),
            newest: Arc::default(),
            count: Arc::default(),
            seqs: Arc::default(),
        }
    }
}

impl Importer for Eye {
    fn cap(&self) -> u32 {
        self.real.cap()
    }

    fn spawn(&self, cmd: &mut Command) -> std::io::Result<Child> {
        self.real.spawn(cmd)
    }

    fn forget(&self) {
        self.real.forget();
    }

    fn import(&self, pool: Pictures, producer: u32) -> Result<Vec<Box<dyn Picture>>, String> {
        let shown = self.real.open(&pool, producer)?;
        Ok(shown.into_iter().map(|s| Box::new(Watched(self.clone(), s)) as Box<dyn Picture>).collect())
    }
}

impl Picture for Watched {
    fn push(&self, surface: &NativeSurface, frame: SharedFrame, done: Done) -> Result<(), String> {
        assert!(frame.fence.is_none());
        let s = self.1._surface.0;
        let (w, h, _) = self.1._surface.shape();
        let mut px = Vec::with_capacity(w as usize * h as usize * 4);
        // SAFETY: between the lock and the unlock the rows can be read.
        unsafe {
            assert_eq!(sys::IOSurfaceLock(s, 1, std::ptr::null_mut()), 0);
            let (rows, pitch) = (sys::IOSurfaceGetBaseAddress(s).cast::<u8>(), sys::IOSurfaceGetBytesPerRow(s));
            for y in 0..h as usize {
                px.extend_from_slice(std::slice::from_raw_parts(rows.add(y * pitch), w as usize * 4));
            }
            sys::IOSurfaceUnlock(s, 1, std::ptr::null_mut());
        }
        // As the test program writes it: a hexadecimal digit in each channel of the first two cells of a row.
        let stamp = |row: usize| {
            let row = &px[row * w as usize * 4..];
            [6, 5, 4, 22, 21, 20].iter().fold(0, |n, i| n * 16 + u64::from(row[*i] / 17))
        };
        let right = stamp(0) == frame.seq && stamp(h as usize - 1) == frame.seq;
        let mut count = lock(&self.0.count);
        *count = (count.0 + 1, count.1 + usize::from(!right));
        drop(count);
        lock(&self.0.seqs).push(frame.seq);
        *lock(&self.0.newest) = Seen { seq: frame.seq, w, h, bottom_up: frame.orient == Orient::FLIP_V, px };
        self.1.push(surface, frame, done)
    }
}

fn start(cfg: Config, view: (u32, u32), eye: &Eye) -> SurfaceHost {
    let view = View { w: view.0, h: view.1, dpr: 1.0, visible: true };
    SurfaceHost::with(cfg, NativeSurface::new(), view, Box::new(|_| {}), Some(Box::new(eye.clone())))
}

fn producer(test: &str, args: &[&str]) -> Option<(Config, Files)> {
    let files = Files::new(test);
    let mut cfg = Config::new(test_producer()?);
    cfg.args = args.iter().map(|a| a.to_string()).collect();
    cfg.log = Some(file_log(files.0.with_extension("log")));
    Some((cfg, files))
}

/// Waits for that many more frames, and for one of this size.
fn shows(eye: &Eye, more: usize, size: (u32, u32)) -> bool {
    let before = lock(&eye.count).0;
    wait(|| {
        let newest = lock(&eye.newest);
        lock(&eye.count).0 >= before + more && (newest.w, newest.h) == size
    })
}

#[test]
fn the_numbers_are_those_of_the_producer() {
    let wire = include_str!("../../../producer/src/surface_port.h");
    assert!(wire.contains(&format!("kSurfaceMessage = {SURFACE_MESSAGE:#x};")));
    assert!(wire.contains(&format!("kMaxSurfaces = {MAX_SLOTS};")));
    assert_eq!(size_of::<sys::Message>(), 24 + 4 + 12 * MAX_SLOTS + 8);
    assert_eq!(size_of::<sys::Received>(), size_of::<sys::Message>() + 52);
}

#[test]
fn surfaces_through_resizes_and_a_new_start() {
    let Some((cfg, files)) = producer("surfaces", &["--share-surfaces", "--fps", "500", "--bottom-up"]) else { return };
    let eye = Eye::new();
    let h = start(cfg, (64, 48), &eye);
    // Many more than there are slots: Rune gives them back.
    assert!(shows(&eye, 100, (64, 48)), "{}", files.log());
    for i in 1..=20 {
        h.set_view_size(64 + i, 48 + i, 1.0);
        assert!(shows(&eye, 1, (64 + i, 48 + i)), "{}", files.log());
    }
    let pid = h.child_pid();
    h.kill_producer();
    assert!(wait(|| h.child_pid() != pid && h.running()), "{}", files.log());
    assert!(shows(&eye, 100, (84, 68)), "{}", files.log());
    assert_eq!(lock(&eye.count).1, 0, "frames with other pixels");
    assert!(lock(&eye.newest).bottom_up && !h.status().cpu && h.snapshot().is_err());
    h.stop();
    assert!(h.ended(LONGEST));
    let log = files.log();
    assert!(log.contains("frames come on the graphics card") && !log.contains("falling back"), "{log}");
}

/// The messages that wait in the port.
fn waiting(port: &Port) -> u32 {
    // `mach_port_status`, whose fifth number it is.
    let (mut status, mut count) = ([0u32; 10], 10);
    // SAFETY: `status` is writable for `count` numbers.
    assert_eq!(unsafe { sys::mach_port_get_attributes(task(), port.0, 2, status.as_mut_ptr(), &mut count) }, 0);
    status[4]
}

#[test]
fn surfaces_that_nobody_opens_are_let_go() {
    let Some((cfg, files)) = producer("surfaces-dropped", &["--share-surfaces"]) else { return };
    let eye = Eye::new();
    let h = start(cfg, (64, 48), &eye);
    assert!(shows(&eye, 3, (64, 48)), "{}", files.log());
    // As between a change to CPU frames and the time when the producer knows it.
    lock(&h.0.st).cpu = true;
    for i in 1..=5 {
        h.set_view_size(64 + i, 48, 1.0);
        assert!(wait(|| files.log().contains(&format!("resize {}x48", 64 + i))), "{}", files.log());
        std::thread::sleep(Duration::from_millis(200));
    }
    assert_eq!(waiting(&eye.real.0), 0);
    h.stop();
    assert!(h.ended(LONGEST));
}

/// With an environment of its own and a name to look for, the standard library would fork, and no surface would arrive.
#[test]
fn surfaces_of_a_producer_that_is_found_on_the_path() {
    let Some((mut cfg, files)) = producer("surfaces-path", &["--share-surfaces"]) else { return };
    let folder = cfg.exe.parent().unwrap().to_path_buf();
    cfg.exe = cfg.exe.file_name().unwrap().into();
    cfg.env = Some(vec![("PATH".into(), format!("/nowhere:{}", folder.display()))]);
    let eye = Eye::new();
    let h = start(cfg, (64, 48), &eye);
    assert!(shows(&eye, 10, (64, 48)), "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}

#[test]
fn hosts_at_the_same_time_get_their_own_surfaces() {
    let hosts: Vec<_> = (0..4)
        .filter_map(|i| {
            let (cfg, files) = producer(&format!("surfaces-{i}"), &["--share-surfaces"])?;
            let eye = Eye::new();
            Some((start(cfg, (64 + i, 48), &eye), eye, files, i))
        })
        .collect();
    for (h, eye, files, i) in &hosts {
        assert!(shows(eye, 10, (64 + i, 48)) && !h.status().cpu, "{}", files.log());
        h.stop();
    }
    assert!(hosts.iter().all(|(h, ..)| h.ended(LONGEST)));
}

#[test]
fn a_producer_that_is_told_to_send_pixels() {
    let Some((mut cfg, files)) = producer("surfaces-cpu", &["--share-surfaces"]) else { return };
    cfg.env = Some(std::env::vars().chain([("HVP_FRAMES".into(), "cpu".into())]).collect());
    let h = start(cfg, (64, 48), &Eye::new());
    assert!(wait(|| h.snapshot().is_ok()), "{}", files.log());
    assert_eq!((h.status().cpu, h.status().reason), (true, "producer sends CPU frames only".into()));
    h.stop();
    assert!(h.ended(LONGEST));
}

/// Set, this test program is a stand-in app that shows shared pictures: the path of its files.
const APP: &str = "HVP_SHARING_APP";
/// Set, the stand-in app shows those of the Hydra host.
const APP_HYDRA: &str = "HVP_SHARING_APP_HYDRA";

/// The stand-in app's body. It says whose pictures it shows, and goes without a word to the producer once it is told to.
#[test]
fn stand_in_sharing_app() {
    let Some(go) = std::env::var_os(APP).map(PathBuf::from) else { return };
    let eye = Eye::new();
    let shown = |pid: u32| {
        std::fs::write(go.with_extension("new"), pid.to_string()).unwrap();
        std::fs::rename(go.with_extension("new"), go.with_extension("pid")).unwrap();
        wait(|| go.exists());
        std::process::exit(0);
    };
    if std::env::var_os(APP_HYDRA).is_some() {
        let v = Viewer::new(&go, false, Instant::now() + LONGEST);
        v.settled(FIRST, None);
        shown(v.h.child_pid());
    }
    let mut cfg = Config::new(test_producer().unwrap());
    cfg.args = vec!["--share-surfaces".into()];
    let h = start(cfg, (64, 48), &eye);
    assert!(shows(&eye, 10, (64, 48)));
    shown(h.child_pid());
}

/// Starts the stand-in app, ends it while it shows pictures, and waits until the producer has ended by itself.
fn an_app_goes(test: &str, hydra: bool, by_force: bool) {
    let files = Files::new(test);
    let mut cmd = Command::new(std::env::current_exe().unwrap());
    cmd.args(["--exact", "surface_host::surfaces::tests::stand_in_sharing_app", "--nocapture"]).env(APP, &files.0);
    if hydra {
        cmd.env(APP_HYDRA, "1");
    }
    let mut app = cmd.spawn().unwrap();
    let pid = || std::fs::read_to_string(files.0.with_extension("pid")).ok()?.parse::<i32>().ok();
    let shown = within(LIMIT * 2, || pid().is_some());
    if by_force {
        app.kill().unwrap();
    } else {
        files.go();
    }
    assert_eq!(app.wait().unwrap().success(), !by_force);
    assert!(shown, "{}", files.log());
    let producer = pid().unwrap();
    // SAFETY: signal 0 only asks whether the process is there.
    let ended = within(LIMIT, || unsafe { libc::kill(producer, 0) } != 0);
    assert!(ended, "the producer stays without its app");
}

#[test]
fn a_producer_of_surfaces_ends_with_its_app() {
    if test_producer().is_some() {
        an_app_goes("surfaces-app", false, false);
        an_app_goes("surfaces-killed-app", false, true);
    }
}

#[test]
fn a_hidden_window_gets_no_surfaces() {
    let Some((cfg, files)) = producer("surfaces-hidden", &["--share-surfaces"]) else { return };
    let eye = Eye::new();
    let h = start(cfg, (64, 48), &eye);
    for _ in 0..3 {
        assert!(shows(&eye, 10, (64, 48)), "{}", files.log());
        h.set_visible(false);
        assert!(stays_still(&eye), "{}", files.log());
        h.set_visible(true);
    }
    assert!(shows(&eye, 10, (64, 48)) && !h.status().cpu, "{}", files.log());
    h.stop();
    assert!(h.ended(LONGEST));
}

/// After the frames on their way, no more come.
fn stays_still(eye: &Eye) -> bool {
    std::thread::sleep(Duration::from_millis(700));
    let before = lock(&eye.count).0;
    std::thread::sleep(Duration::from_millis(700));
    lock(&eye.count).0 == before
}

/// For one picture of a renderer, its start included.
const LIMIT: Duration = Duration::from_secs(15);
const FIRST: (u32, u32) = (640, 360);

fn within(limit: Duration, ok: impl Fn() -> bool) -> bool {
    let t0 = Instant::now();
    loop {
        if ok() {
            return true;
        }
        if t0.elapsed() >= limit {
            return false;
        }
        std::thread::sleep(Duration::from_millis(5));
    }
}

/// The Hydra host of `HVP_TEST_HOST` with a small scene. It is asked to end when this goes, also after a failure.
struct Viewer {
    h: SurfaceHost,
    eye: Eye,
    cpu: bool,
    log: PathBuf,
    until: Instant,
}

impl Drop for Viewer {
    fn drop(&mut self) {
        self.h.stop();
        self.h.ended(LIMIT);
    }
}

impl Viewer {
    /// `files`: the scene and the log get names of their own beside it. `until`: no picture is waited for after that.
    fn new(files: &Path, cpu: bool, until: Instant) -> Self {
        let exe = std::env::var_os("HVP_TEST_HOST").expect("HVP_TEST_HOST: the path of hydra_viewport_host");
        let scene = files.with_extension("usda");
        std::fs::write(
            &scene,
            r#"#usda 1.0
def Sphere "Ball"
{
    color3f[] primvars:displayColor = [(0.9, 0.3, 0.1)]
}
def Cube "Box"
{
    double3 xformOp:translate = (3, 0.5, 0)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
"#,
        )
        .unwrap();
        let log = files.with_extension(if cpu { "cpu.log" } else { "log" });
        let renderer = std::env::var("HVP_TEST_RENDERER").unwrap_or("HdStormRendererPlugin".into());
        let mut cfg = Config::new(exe);
        cfg.args = ["--headlight", "--renderer", &renderer, "--scene"].map(String::from).to_vec();
        cfg.args.push(scene.display().to_string());
        cfg.args.extend(std::env::var("HVP_TEST_ARGS").iter().flat_map(|a| a.split_whitespace()).map(String::from));
        cfg.force_cpu = cpu;
        cfg.log = Some(file_log(log.clone()));
        let eye = Eye::new();
        Self { h: start(cfg, FIRST, &eye), eye, cpu, log, until }
    }

    /// Nothing draws here: the newest frame is reported as drawn, so that the next one comes.
    fn draw(&self) {
        let newest = lock(&self.h.0.st).frames.iter().rev().find(|(_, f)| !f.drawn).map(|f| f.0);
        if let Some(frame_id) = newest {
            let submitted_at = Instant::now();
            self.h.0.on_timing(FrameTiming {
                frame_id,
                submitted_at,
                completed_at: None,
                gpu_start_seconds: None,
                gpu_end_seconds: None,
            });
        }
    }

    fn newest(&self) -> Option<u64> {
        lock(&self.h.0.st).frames.back().map(|f| f.0)
    }

    /// The newest picture, if it is finished, of this size and came after that frame: in RGBA order, top row first.
    fn picture(&self, (w, h): (u32, u32), after: Option<u64>) -> Option<Vec<u8>> {
        let (seq, meta) = lock(&self.h.0.st).frames.back().map(|(s, f)| (*s, meta(&f.meta)))?;
        if meta["conv"] != 1 || Some(seq) <= after {
            return None;
        }
        if self.cpu {
            return self.h.snapshot().ok().filter(|p| (p.w, p.h) == (w, h)).map(|p| p.px);
        }
        assert_eq!(meta["via"], "interop", "{}", self.evidence());
        let seen = lock(&self.eye.newest).clone();
        if (seen.seq, seen.w, seen.h) != (seq, w, h) {
            return None;
        }
        let row = w as usize * 4;
        let mut px: Vec<u8> =
            if seen.bottom_up { seen.px.chunks_exact(row).rev().flatten().copied().collect() } else { seen.px };
        // As over black, like a snapshot.
        super::super::frames::multiply(&mut px);
        for p in px.chunks_exact_mut(4) {
            p.swap(0, 2);
            p[3] = 255;
        }
        Some(px)
    }

    fn settled(&self, size: (u32, u32), after: Option<u64>) -> Vec<u8> {
        let found = Mutex::new(None);
        let limit = LIMIT.min(self.until.saturating_duration_since(Instant::now()));
        let ok = within(limit, || {
            self.draw();
            let mut found = lock(&found);
            *found = self.picture(size, after);
            found.is_some()
        });
        assert!(ok, "no finished picture of {size:?} after {limit:?}: {}", self.evidence());
        found.into_inner().unwrap().unwrap()
    }

    /// What came and what did not, for the message of a failure.
    fn evidence(&self) -> String {
        let came = self.h.counters().frames;
        let to_rune = lock(&self.eye.count).0;
        let seqs = lock(&self.eye.seqs).clone();
        let status = self.h.status();
        let st = lock(&self.h.0.st);
        let count = |f: &dyn Fn(&Value) -> bool| st.frames.iter().filter(|(_, r)| f(&meta(&r.meta))).count();
        let mut sizes: Vec<_> = st.frames.iter().map(|(_, r)| (r.w, r.h)).collect();
        sizes.dedup();
        let unseen: Vec<_> = st.frames.iter().map(|f| f.0).filter(|s| !self.cpu && !seqs.contains(s)).collect();
        format!(
            "{came} frames came, {to_rune} of them shared, {} drawn were reported; of the last {}: {} finished, {} copied \
             on the graphics card, sizes {sizes:?}, numbers of shared ones that the test did not see {unseen:?}\n\
             state {}, cpu {} {}\nnewest: {:?}\n{}",
            st.ready_count,
            st.frames.len(),
            count(&|m| m["conv"] == 1),
            count(&|m| m["via"] == "interop"),
            status.state,
            status.cpu,
            status.reason,
            st.frames.back().map(|(s, r)| (s, r.w, r.h, r.drawn, &r.meta)),
            self.said(),
        )
    }

    fn said(&self) -> String {
        std::fs::read_to_string(&self.log).unwrap_or_default()
    }

    /// Waits for the next producer after that one, and its first picture.
    fn starts_again(&self, pid: u32, size: (u32, u32)) {
        assert!(within(LIMIT, || self.h.child_pid() != pid && self.h.running()), "{}", self.evidence());
        self.settled(size, None);
    }

    fn end(self) {
        assert_eq!(self.h.status().cpu, self.cpu, "{}", self.evidence());
        assert_ne!(self.h.status().adapter, "CPU");
        self.h.stop();
        assert!(self.h.ended(LIMIT), "{}", self.evidence());
        let said = self.said();
        assert!(!said.contains("falling back") && !said.contains("by force"), "{said}");
    }
}

/// The host's JSON, whose spaces are its own affair.
fn meta(text: &str) -> Value {
    serde_json::from_str(text).unwrap_or_default()
}

/// All of them must end by themselves within this time.
fn soon() -> Instant {
    Instant::now() + Duration::from_secs(45)
}

#[test]
#[ignore = "draws on the graphics card"]
fn the_hydra_host_gives_the_same_picture_either_way() {
    let files = Files::new("hydra-host");
    let sizes = [FIRST, (333, 217), (1280, 720), (64, 48)];
    let until = soon();
    let run = |cpu: bool| {
        let v = Viewer::new(&files.0, cpu, until);
        let pictures = sizes.map(|size| {
            v.h.set_view_size(size.0, size.1, 1.0);
            v.settled(size, None)
        });
        println!("{}", v.evidence().lines().next().unwrap());
        // Many sizes in a row, then a new start: asked for, not by force.
        for i in 0..40 {
            v.h.set_view_size(400 + i * 7, 300 + i * 3, 1.0);
            v.settled((400 + i * 7, 300 + i * 3), None);
        }
        let pid = v.h.child_pid();
        v.h.restart();
        v.starts_again(pid, (673, 417));
        v.end();
        pictures
    };
    let (shared, pixels) = (run(false), run(true));
    let mut same = true;
    for ((size, a), b) in sizes.iter().zip(&shared).zip(&pixels) {
        let wrong = a.iter().zip(b).filter(|(a, b)| a != b).count();
        let most = a.iter().zip(b).map(|(a, b)| a.abs_diff(*b)).max().unwrap();
        println!("{size:?}: {wrong} of {} bytes differ, by {most} at most", a.len());
        assert!(a.chunks_exact(4).any(|p| p != &a[..4]), "one colour");
        same &= a == b;
    }
    assert!(same, "the pictures differ");
}

#[test]
#[ignore = "draws on the graphics card"]
fn the_hydra_host_rests_while_hidden_and_starts_again_when_it_ends() {
    let files = Files::new("hydra-hidden");
    let v = Viewer::new(&files.0, false, soon());
    let before = v.settled(FIRST, None);
    v.h.set_visible(false);
    let last = v.newest();
    let pose = br#"{"op":"viewport","freeCamera":{"target":[1.5,0,0],"yaw":0.9,"pitch":0.4,"distance":9,"fov":40}}"#;
    assert!(v.h.send_app(pose));
    assert!(stays_still(&v.eye) && v.newest() == last, "{}", v.evidence());
    v.h.set_visible(true);
    assert_ne!(v.settled(FIRST, last), before, "the change made while hidden is not shown");
    // The host ends by itself, in order, while its pictures are shown.
    let pid = v.h.child_pid();
    // SAFETY: the process is this test's own.
    assert_eq!(unsafe { libc::kill(pid as i32, libc::SIGTERM) }, 0);
    v.starts_again(pid, FIRST);
    v.end();
}

#[test]
#[ignore = "draws on the graphics card"]
fn the_hydra_host_ends_with_its_app() {
    an_app_goes("hydra-app", true, false);
}

/// Rune's own renderer without a window. It draws the newest frame over a colour, and gives back a row of what came out.
struct Drawer {
    device: gpu::Device,
    queue: gpu::Queue,
    renderer: SurfaceRenderer,
}

impl Drawer {
    const FORMAT: gpu::TextureFormat = gpu::TextureFormat::Rgba8Unorm;

    fn open() -> Self {
        let instance = gpu::Instance::new(gpu::InstanceDescriptor::new_without_display_handle());
        let adapter = gpu::pick::pick(&instance, None, false).expect("a graphics card").adapter;
        let limits = adapter.limits();
        let (device, queue) = rune::task::block_on(adapter.request_device(&gpu::DeviceDescriptor {
            required_features: adapter.features() & gpu::backend::free_features(&adapter),
            required_limits: gpu::Limits::default().using_resolution(limits.clone()).using_alignment(limits),
            ..Default::default()
        }))
        .expect("a device");
        device.on_uncaptured_error(Arc::new(|e| panic!("{e}")));
        note_device(&device, true);
        let renderer = SurfaceRenderer::new(&device, Self::FORMAT);
        Self { device, queue, renderer }
    }

    fn row(&mut self, surface: &NativeSurface, (w, h): (u32, u32), y: u32, behind: gpu::Color) -> Vec<u8> {
        let target = self.device.create_texture(&gpu::TextureDescriptor {
            label: None,
            size: gpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 },
            mip_level_count: 1,
            sample_count: 1,
            dimension: gpu::TextureDimension::D2,
            format: Self::FORMAT,
            usage: gpu::TextureUsages::RENDER_ATTACHMENT | gpu::TextureUsages::COPY_SRC,
            view_formats: &[],
        });
        let buffer = self.device.create_buffer(&gpu::BufferDescriptor {
            label: None,
            size: u64::from(w) * 4,
            usage: gpu::BufferUsages::COPY_DST | gpu::BufferUsages::MAP_READ,
            mapped_at_creation: false,
        });
        let draw = SurfaceDraw::new(surface.clone(), [0.0, 0.0, w as f32, h as f32]);
        self.renderer.prepare(&self.device, &self.queue, &[draw], (w, h));
        assert_eq!(surface.last_error(), None);
        let mut encoder = self.device.create_command_encoder(&Default::default());
        let view = target.create_view(&Default::default());
        let mut pass = encoder.begin_render_pass(&gpu::RenderPassDescriptor {
            color_attachments: &[Some(gpu::RenderPassColorAttachment {
                view: &view,
                depth_slice: None,
                resolve_target: None,
                ops: gpu::Operations { load: gpu::LoadOp::Clear(behind), store: gpu::StoreOp::Store },
            })],
            timestamp_writes: self.renderer.timestamp_writes(),
            ..Default::default()
        });
        for i in 0..self.renderer.len() {
            self.renderer.draw(&mut pass, i);
        }
        drop(pass);
        encoder.copy_texture_to_buffer(
            gpu::TexelCopyTextureInfo {
                texture: &target,
                mip_level: 0,
                origin: gpu::Origin3d { x: 0, y, z: 0 },
                aspect: gpu::TextureAspect::All,
            },
            gpu::TexelCopyBufferInfo {
                buffer: &buffer,
                layout: gpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: None, rows_per_image: None },
            },
            gpu::Extent3d { width: w, height: 1, depth_or_array_layers: 1 },
        );
        self.renderer.submit(&self.queue, encoder);
        let all = buffer.slice(..);
        all.map_async(gpu::MapMode::Read, |r| r.unwrap());
        self.device
            .poll(gpu::PollType::Wait { submission_index: None, timeout: Some(Duration::from_secs(5)) })
            .expect("the graphics card");
        all.get_mapped_range().expect("the row").to_vec()
    }
}

/// Rune multiplies the colours with their alpha: what the producer sends must not be multiplied already.
#[test]
#[ignore = "draws on the graphics card"]
fn rune_draws_transparent_parts_as_the_producer_means_them() {
    let size = (320, 200);
    let mut drawer = Drawer::open();
    for cpu in [false, true] {
        let Some((mut cfg, files)) = producer("surfaces-alpha", &["--share-surfaces", "--alpha"]) else { return };
        cfg.force_cpu = cpu;
        let view = View { w: size.0, h: size.1, dpr: 1.0, visible: true };
        let h = SurfaceHost::new(cfg, NativeSurface::new(), view, |_| {});
        assert!(wait(|| h.0.surface.latest().is_some_and(|f| f.size == [size.0, size.1])), "{}", files.log());
        // The parts of the producer's pattern with the alpha 0, 32, 128 and 255 of the colour 200 120 40.
        let clear = [[0, 0, 0, 0], [25, 15, 5, 32], [100, 60, 20, 128], [200, 120, 40, 255]];
        let green = [[0, 255, 0, 255], [25, 238, 5, 255], [100, 187, 20, 255], [200, 120, 40, 255]];
        for (behind, expected) in [(gpu::Color::TRANSPARENT, clear), (gpu::Color::GREEN, green)] {
            let row = drawer.row(&h.0.surface, size, size.1 / 2, behind);
            let parts = [54, 114, 174, 234].map(|x| <[u8; 4]>::try_from(&row[x * 4..x * 4 + 4]).unwrap());
            println!("cpu {cpu}: {parts:?}");
            let far = parts.as_flattened().iter().zip(expected.as_flattened()).any(|(a, b)| a.abs_diff(*b) > 1);
            assert!(!far, "{parts:?}, not {expected:?}");
        }
        assert_eq!(h.status().cpu, cpu, "{}", files.log());
        h.stop();
        assert!(h.ended(LONGEST));
    }
}
