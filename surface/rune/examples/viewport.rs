//! A window that shows what a producer renders and sends it the pointer.
//!
//! `cargo run --example viewport -- <producer> [its arguments]`, for example with the surface's test producer.

use hydra_viewport_ipc_rune::{Config, Event, Input, InputKind, SurfaceHost, View};
use rune::{AppSpec, Cx, Drag, El, NativeSurface, Phase, SurfaceFit, Tx, Waker, el};
use std::sync::{Arc, LazyLock, Mutex, OnceLock};

static SURFACE: LazyLock<NativeSurface> = LazyLock::new(NativeSurface::new);
static HOST: OnceLock<SurfaceHost> = OnceLock::new();
/// The view to start with: the window can have its layout before the producer is started.
static VIEW: Mutex<View> = Mutex::new(View { w: 1280, h: 720, dpr: 1.0, visible: true });

#[derive(Default)]
struct App {
    dpr: f32,
}

fn view(_: &App, _: &mut Cx<App>) -> El {
    el().key("viewport")
        .w_full()
        .h_full()
        .native_surface(&*SURFACE, SurfaceFit::Fit)
        .on_layout_tx(on_layout)
        .on_drag(on_drag)
}

fn on_layout(app: &mut App, [_, _, w, h]: [f32; 4], tx: &mut Tx) {
    tx.live_only();
    app.dpr = tx.scale();
    let mut view = VIEW.lock().unwrap();
    (view.w, view.h, view.dpr) = ((w * app.dpr) as u32, (h * app.dpr) as u32, app.dpr);
    if let Some(host) = HOST.get() {
        host.set_view_size(view.w, view.h, view.dpr);
    }
}

fn on_drag(app: &mut App, drag: &mut Drag, tx: &mut Tx) {
    tx.live_only();
    let (kind, buttons) = match drag.phase {
        Phase::Down => (InputKind::PointerDown, 1),
        Phase::Move => (InputKind::PointerMove, 1),
        Phase::Up => (InputKind::PointerUp, 0),
    };
    if let Some(host) = HOST.get() {
        host.input(&Input::pointer(kind, 0, buttons, drag.x * app.dpr, drag.y * app.dpr));
    }
}

fn setup(_: &mut App, waker: Waker) {
    SURFACE.set_waker(waker);
    std::thread::spawn(|| {
        // The producer has to render on the graphics card that Rune draws on.
        #[cfg(windows)]
        while rune::native_surface::windows::adapter_luid().is_none() {
            std::thread::sleep(std::time::Duration::from_millis(5));
        }
        let mut args = std::env::args().skip(1);
        let mut config = Config::new(args.next().unwrap_or_default());
        config.args = args.collect();
        config.log = Some(Arc::new(|_, line| eprintln!("{line}")));
        let view = VIEW.lock().unwrap();
        let _ = HOST.set(SurfaceHost::new(config, SURFACE.clone(), *view, |event| {
            if let (Event::Status, Some(problem)) = (event, HOST.get().and_then(SurfaceHost::problem)) {
                eprintln!("{problem:?}");
            }
        }));
    });
}

fn main() {
    if std::env::args().len() < 2 {
        eprintln!("usage: viewport <producer> [its arguments]");
        std::process::exit(2);
    }
    // `run` returns when the window and its graphics are gone. Only then the producer is asked to quit, and it is waited
    // for: a process that is ended while the graphics card works for it can make the driver fail.
    rune::orderly_exit();
    rune::run(AppSpec { setup: Some(setup), ..AppSpec::new("Viewport", (960.0, 540.0), App::default, view) });
    if let Some(host) = HOST.get() {
        host.stop();
        if !host.ended(host.end_limit()) {
            eprintln!("the producer does not end");
        }
    }
}
