//! Dma-bufs on a graphics card, drawn by Rune's own renderer into a texture, and read back. `HVP_TEST_CARD` is the command
//! line of a producer that shares its pictures and ends each of them with metadata that says `"conv":1` once it stays,
//! such as `hydra_viewport_host --renderer <id> --scene <file>`. Without it these tests say so and check nothing. With
//! `HVP_TEST_OTHER_CARD` the producer draws on another graphics card than Rune, which `WGPU_ADAPTER_NAME` chooses.

use super::shared::{Importer, Picture, Pictures};
use super::*;
use crate::InputKind;
use crate::proto::ImportTarget;
use crate::testing::{Files, LONGEST, file_log, wait};
use rune::gpu;
use rune::native_surface::{SurfaceDraw, SurfaceRenderer, note_device};

const WAIT_FOR_CARD: Duration = Duration::from_secs(5);

/// Rune's device and its renderer, as a window has them.
struct Eye {
    device: gpu::Device,
    queue: gpu::Queue,
    renderer: SurfaceRenderer,
    /// What shows through where a frame is transparent.
    behind: gpu::Color,
}

const FORMAT: gpu::TextureFormat = gpu::TextureFormat::Rgba8Unorm;

/// A frame as Rune draws it, pixel for pixel: RGBA, top row first.
#[derive(PartialEq)]
struct Seen {
    id: u64,
    size: [u32; 2],
    px: Vec<u8>,
}

impl Eye {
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
        eprintln!("Rune on {}", adapter.get_info().name);
        device.on_uncaptured_error(Arc::new(|e| panic!("{e}")));
        // As a window does.
        note_device(&device, true);
        let renderer = SurfaceRenderer::new(&device, FORMAT);
        Self { device, queue, renderer, behind: gpu::Color::RED }
    }

    /// Draws the newest frame, which tells the host so, and reads what came out.
    fn look(&mut self, h: &SurfaceHost) -> Option<Seen> {
        let newest = h.0.surface.latest()?;
        let size = newest.size;
        let row = (size[0] * 4).next_multiple_of(256);
        let extent = gpu::Extent3d { width: size[0], height: size[1], depth_or_array_layers: 1 };
        let target = self.device.create_texture(&gpu::TextureDescriptor {
            label: None,
            size: extent,
            mip_level_count: 1,
            sample_count: 1,
            dimension: gpu::TextureDimension::D2,
            format: FORMAT,
            usage: gpu::TextureUsages::RENDER_ATTACHMENT | gpu::TextureUsages::COPY_SRC,
            view_formats: &[],
        });
        let buffer = self.device.create_buffer(&gpu::BufferDescriptor {
            label: None,
            size: u64::from(row) * u64::from(size[1]),
            usage: gpu::BufferUsages::COPY_DST | gpu::BufferUsages::MAP_READ,
            mapped_at_creation: false,
        });
        let draw = SurfaceDraw::new(h.0.surface.clone(), [0.0, 0.0, size[0] as f32, size[1] as f32]);
        self.renderer.prepare(&self.device, &self.queue, &[draw], (size[0], size[1]));
        assert_eq!(h.0.surface.last_error(), None);
        // Whether it was still the newest when the renderer took it.
        let same = h.0.surface.latest().is_some_and(|f| f.id == newest.id);
        let mut encoder = self.device.create_command_encoder(&Default::default());
        let view = target.create_view(&Default::default());
        let mut pass = encoder.begin_render_pass(&gpu::RenderPassDescriptor {
            color_attachments: &[Some(gpu::RenderPassColorAttachment {
                view: &view,
                depth_slice: None,
                resolve_target: None,
                ops: gpu::Operations { load: gpu::LoadOp::Clear(self.behind), store: gpu::StoreOp::Store },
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
                origin: gpu::Origin3d::ZERO,
                aspect: gpu::TextureAspect::All,
            },
            gpu::TexelCopyBufferInfo {
                buffer: &buffer,
                layout: gpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(row), rows_per_image: None },
            },
            extent,
        );
        self.renderer.submit(&self.queue, encoder);
        let all = buffer.slice(..);
        all.map_async(gpu::MapMode::Read, |r| r.unwrap());
        self.device
            .poll(gpu::PollType::Wait { submission_index: None, timeout: Some(WAIT_FOR_CARD) })
            .expect("the graphics card");
        let mut px = Vec::with_capacity(size[0] as usize * size[1] as usize * 4);
        for line in all.get_mapped_range().expect("the rows").chunks_exact(row as usize) {
            px.extend_from_slice(&line[..size[0] as usize * 4]);
        }
        same.then_some(Seen { id: newest.id, size, px })
    }

    /// The picture of this size that stays.
    fn last(&mut self, h: &SurfaceHost, size: [u32; 2], files: &Files) -> Seen {
        let end = Instant::now() + LONGEST;
        while Instant::now() < end {
            if let Some(seen) = self.look(h).filter(|s| s.size == size && stays(h, s.id)) {
                if seen.px.chunks_exact(4).any(|p| *p != seen.px[..4]) {
                    return seen;
                }
                // A renderer's first picture can be empty. This key asks for the same view again.
                eprintln!("frame {} is empty", seen.id);
                h.input(&Input { key: "f".into(), ..Input::pointer(InputKind::KeyDown, 0, 0, 0.0, 0.0) });
                std::thread::sleep(Duration::from_millis(200));
            }
            std::thread::sleep(Duration::from_millis(2));
        }
        let last = lock(&h.0.st).frames.back().map(|f| (f.0, f.1.w, f.1.h, f.1.meta.clone()));
        panic!("no picture of {size:?} that stays: {:?}\n{last:?}\n{}", h.status(), files.log());
    }
}

/// Whether this frame, the newest one, is the last until something changes.
fn stays(h: &SurfaceHost, id: u64) -> bool {
    let st = lock(&h.0.st);
    let says = |meta: &str| meta.split_whitespace().collect::<String>().contains("\"conv\":1");
    st.frames.back().is_some_and(|(seq, rec)| *seq == id && says(&rec.meta))
}

fn producer(test: &str) -> Option<(Config, Files)> {
    let Ok(line) = std::env::var("HVP_TEST_CARD") else {
        eprintln!("skipped: no HVP_TEST_CARD");
        return None;
    };
    let mut words = line.split_whitespace().map(String::from);
    let files = Files::new(test);
    let mut cfg = Config::new(words.next()?);
    cfg.args = words.collect();
    cfg.log = Some(file_log(files.0.with_extension("log")));
    Some((cfg, files))
}

fn start(cfg: Config, [w, h]: [u32; 2]) -> SurfaceHost {
    SurfaceHost::new(cfg, NativeSurface::new(), View { w, h, dpr: 1.0, visible: true }, |_| {})
}

fn end(h: SurfaceHost) {
    h.stop();
    assert!(h.ended(LONGEST));
}

/// The largest difference of two pictures, and how many bytes differ.
fn difference(a: &Seen, b: &Seen) -> (u8, usize) {
    assert_eq!((a.size, a.px.len()), (b.size, b.px.len()));
    let each = || a.px.iter().zip(&b.px).map(|(a, b)| a.abs_diff(*b));
    (each().max().unwrap_or(0), each().filter(|d| *d != 0).count())
}

/// One test: a process has one graphics device here, and the parts would disturb each other.
#[test]
fn a_producer_on_the_graphics_card() {
    let Some((cfg, files)) = producer("card") else { return };
    let mut eye = Eye::open();
    const SIZES: [[u32; 2]; 4] = [[640, 480], [1283, 721], [1920, 1080], [333, 1000]];

    // The same pictures through the connection.
    let h = start(Config { force_cpu: true, ..cfg.clone() }, SIZES[0]);
    let mut bytes = Vec::new();
    for size in SIZES {
        h.set_view_size(size[0], size[1], 1.0);
        let seen = eye.last(&h, size, &files);
        assert!(h.status().cpu);
        // What Rune draws is what came through the connection, wherever nothing shows through.
        eye.behind = gpu::Color::BLACK;
        let black = eye.last(&h, size, &files);
        eye.behind = gpu::Color::RED;
        let came = h.snapshot().unwrap().px;
        let opaque = |((s, b), _): &((&[u8], &[u8]), &[u8])| s == b;
        let pixels = || seen.px.chunks_exact(4).zip(black.px.chunks_exact(4)).zip(came.chunks_exact(4)).filter(opaque);
        assert!(pixels().all(|((s, _), c)| s == c), "{size:?}");
        let colours = pixels().map(|((s, _), _)| s).collect::<std::collections::HashSet<_>>().len();
        assert!(colours > 16, "an empty picture, frame {}: {:?}\n{}", seen.id, &seen.px[..4], files.log());
        bytes.push(seen);
    }
    end(h);

    if std::env::var_os("HVP_TEST_OTHER_CARD").is_some() {
        let h = start(cfg, SIZES[0]);
        assert_eq!(difference(&eye.last(&h, SIZES[0], &files), &bytes[0]), (0, 0));
        eprintln!("{:?}", h.status());
        assert!(h.status().cpu && h.status().reason.contains("another graphics card"), "{}", files.log());
        return end(h);
    }

    let h = start(cfg.clone(), SIZES[0]);
    for (size, bytes) in SIZES.iter().zip(&bytes) {
        h.set_view_size(size[0], size[1], 1.0);
        let shared = eye.last(&h, *size, &files);
        assert!(!h.status().cpu, "{:?}\n{}", h.status(), files.log());
        eprintln!("{size:?}: difference {:?}", difference(&shared, bytes));
        assert_eq!(difference(&shared, bytes), (0, 0));
    }

    // Many sizes, faster than the pictures come. Then the first again.
    for i in 0..200 {
        h.set_view_size(320 + i * 7 % 900, 240 + i * 13 % 700, 1.0);
        eye.look(&h);
        std::thread::sleep(Duration::from_millis(u64::from(i % 4) * 5));
    }
    h.set_view_size(SIZES[0][0], SIZES[0][1], 1.0);
    assert_eq!(difference(&eye.last(&h, SIZES[0], &files), &bytes[0]), (0, 0));

    // Hidden and shown again, at any moment of a frame.
    for i in 0..40 {
        h.set_visible(false);
        h.set_view_size(640 + i % 2, 480, 1.0);
        std::thread::sleep(Duration::from_millis(u64::from(i) % 7 * 4));
        h.set_visible(true);
        eye.look(&h);
    }
    h.set_view_size(SIZES[0][0], SIZES[0][1], 1.0);
    assert_eq!(difference(&eye.last(&h, SIZES[0], &files), &bytes[0]), (0, 0));

    // Every frame of a view that turns. The slots come back, or the frames would stop.
    let (t0, mut seen, mut last) = (Instant::now(), 0, None);
    let input = |kind, x| Input::pointer(kind, 0, 1, x, 200.0);
    h.input(&input(InputKind::PointerDown, 200.0));
    for i in 0..2000 {
        h.input(&input(InputKind::PointerMove, 200.0 + (i % 100) as f32));
        if let Some(s) = eye.look(&h)
            && last != Some(s.id)
        {
            (seen, last) = (seen + 1, Some(s.id));
        }
    }
    h.input(&input(InputKind::PointerUp, 200.0));
    eprintln!("{seen} frames of a turning view in {:?}", t0.elapsed());
    assert!(seen > 100, "{}", files.log());
    assert!(!h.status().cpu, "{:?}", h.status());

    // Another producer takes over, and shares its pictures too.
    let frames = || lock(&h.0.counters).frames;
    for _ in 0..3 {
        let (pid, n) = (h.child_pid(), frames());
        h.restart();
        assert!(wait(|| h.child_pid() != pid && h.running() && frames() > n), "{}", files.log());
        assert_eq!(difference(&eye.last(&h, SIZES[0], &files), &bytes[0]), (0, 0));
        assert!(!h.status().cpu, "{:?}\n{}", h.status(), files.log());
    }

    // The app says at any time that it takes no more of them.
    let n = frames();
    h.0.fallback("a test");
    assert!(wait(|| frames() > n), "{}", files.log());
    assert_eq!(difference(&eye.last(&h, SIZES[0], &files), &bytes[0]), (0, 0));
    assert_eq!((h.status().cpu, h.status().reason.as_str()), (true, "a test"));
    end(h);

    // A large view turns when the app takes no more pictures, or closes: a copy often runs then.
    for i in 0..20u64 {
        let h = start(cfg.clone(), [2560, 1440]);
        eye.last(&h, [2560, 1440], &files);
        h.input(&input(InputKind::PointerDown, 200.0));
        for k in 0..10 + i * 3 {
            h.input(&input(InputKind::PointerMove, 200.0 + (k % 100) as f32));
            eye.look(&h);
        }
        assert!(!h.status().cpu, "{:?}\n{}", h.status(), files.log());
        std::thread::sleep(Duration::from_millis(i % 5));
        if i % 2 == 0 {
            let n = lock(&h.0.counters).frames;
            h.0.fallback("in a copy");
            h.input(&input(InputKind::PointerMove, 300.0));
            assert!(wait(|| lock(&h.0.counters).frames > n), "{}", files.log());
            assert!(h.status().cpu);
        }
        end(h);
    }

    // The producer is told of another graphics card, or of layouts that it does not have.
    for (what, change) in [
        ("card", (|t: &mut ImportTarget| t.node = "/dev/null".into()) as fn(&mut ImportTarget)),
        ("layouts", |t| t.formats.iter_mut().for_each(|f| f.1 = 0x00ff_ffff_ffff_fff0)),
    ] {
        let view = View { w: SIZES[0][0], h: SIZES[0][1], dpr: 1.0, visible: true };
        let h = SurfaceHost::with(
            cfg.clone(),
            NativeSurface::new(),
            view,
            Box::new(|_| {}),
            Some(Box::new(Other(super::dmabuf::Dmabufs, change))),
        );
        assert_eq!(difference(&eye.last(&h, SIZES[0], &files), &bytes[0]), (0, 0));
        assert!(h.status().cpu);
        eprintln!("other {what}: {}", h.status().reason);
        end(h);
    }
}

/// The real importer with something else in its welcome.
struct Other(super::dmabuf::Dmabufs, fn(&mut ImportTarget));

impl Importer for Other {
    fn cap(&self) -> u32 {
        self.0.cap()
    }

    fn target(&self) -> ImportTarget {
        let mut target = self.0.target();
        self.1(&mut target);
        target
    }

    fn import(&self, pool: Pictures, producer: u32) -> Result<Vec<Box<dyn Picture>>, String> {
        self.0.import(pool, producer)
    }
}
