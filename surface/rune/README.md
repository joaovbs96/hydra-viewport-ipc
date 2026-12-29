# Rune adapter

Shows a viewport in an app on the [Rune](https://github.com/anomalyco/rune) UI framework: the crate `hydra-viewport-ipc-rune`, for Windows, Linux and macOS.

The renderer runs in a process of its own, the producer: the [Hydra host](../../hydra-host/README.md) of this repository, or any other program on the [producer library](../README.md). The adapter starts the producer, watches over it and starts it again after a crash. It puts the frames into a Rune `NativeSurface`, and it sends the producer the size, the visibility, the pointer, the keys and your app's own messages. It knows nothing about USD or Hydra.

## Use it

```toml
[dependencies]
hydra-viewport-ipc-rune = { git = "https://github.com/joaovbs96/hydra-viewport-ipc", rev = "<commit>" }
# The commit that Cargo.toml here names. With another one there are two different `NativeSurface` types.
rune = { git = "https://github.com/anomalyco/rune", rev = "0dec4efcb3ea2f101bf4a6f3124228cd5d084fc7" }
```

Build the producer from the same commit of this repository.

```rust,no_run
use hydra_viewport_ipc_rune::{Config, Event, SurfaceHost, View};
use rune::NativeSurface;
use std::sync::Arc;

// Your view shows it: `el().native_surface(&surface, SurfaceFit::Fit)`.
let surface = NativeSurface::new();

let mut config = Config::new("/opt/app/my_renderer");
config.args = vec!["/assets/scene.usd".into()];
config.log = Some(Arc::new(|level, line| eprintln!("{level:?} {line}")));

let view = View { w: 1280, h: 720, dpr: 1.0, visible: true };
let host = SurfaceHost::new(config, surface.clone(), view, |event| match event {
    Event::Status => {}        // Ask `status` and `problem` what is new.
    Event::App(message) => {}  // What your producer has to say to your app.
    Event::Drawn(frame) => {}  // A frame is on screen, with the producer's metadata.
});

host.set_view_size(1600, 900, 2.0);
host.send_app(b"anything that your producer understands");

// When your window is gone:
host.stop();
host.ended(host.end_limit());
```

[`examples/viewport.rs`](examples/viewport.rs) is a whole app with a window. This shows the moving pattern of the surface's test program:

```sh
../build.sh      # Windows: ..\build.bat
cargo run --example viewport -- ../build/test_producer
```

## What your app decides

All of it is in `Config`, with a default for everything but the program:

| Field | Meaning |
| --- | --- |
| `exe`, `args`, `env` | How the producer is started. It runs in its own folder, so files in its arguments need their full paths. |
| `pool`, `force_cpu` | How many frames can be on their way, and whether they come as pixels from the start. |
| `ping` | A message of your app that the producer's main loop answers. Without one a silent producer is not reported. |
| `limits` | How long to wait for the start of the producer, for Rune's drawing, and before silence is reported. |
| `shutdown` | How long each step of the producer's own shutdown may take. |
| `restarts`, `explain` | How often and how soon it is started again, and after which ends that is no use. |
| `producers` | One count for all hosts of your app, so that a new producer waits while two older ones still end. |
| `log` | Takes each line of the adapter and of the producer's output. |

`SurfaceHost` answers questions at any time: `status`, `problem`, `quiet`, `counters`, and `snapshot` for the newest frame. States and problems are values, so that your app can use its own words for them. `State`, `NotShown` and `Stop` also have a neutral English text, their `Display`.

`SurfaceHost::new` panics for a `pool` outside 2 to 16 and for a limit in `shutdown` above `u32::MAX` milliseconds, which the producer does not take.

## Start and end

- On Windows, create the host when `rune::native_surface::windows::adapter_luid()` is known. Then both processes use the same graphics card, and the frames need no copy through memory.
- On Linux, create the host after the app's first window has its graphics card: `rune::native_surface::linux::render_gpu_info()` is known then. If the producer draws on the same card, the frames stay on it as dma-bufs. Otherwise, and for a host that was created earlier, they come as CPU frames.
- A producer that ends by itself is started again. After three failures in a row it is not: `problem` then says why, with the last lines of its error output, until your app calls `restart`.
- Call `rune::orderly_exit` before `rune::run`, so that `run` returns when the window and its graphics are gone. Then call `stop`, and wait with `ended`. The producer finishes its work on the graphics card first, which can take minutes while a driver compiles shaders.
- The adapter ends a producer by force only when it is past all its own limits. The whole end takes at most `end_limit`. A process that is ended while the graphics card works for it can make the driver fail for the whole system.
- When your app crashes, the producer sees that the connection is gone and ends by itself.

## Limits

- One commit of Rune, which has no releases, and Rust 1.99 or newer.
- Versions 1 and 2 of the [protocol](../producer/src/protocol.h).
- Frames in 8-bit sRGB (`bgra8`).
- Rune multiplies the colours with their alpha itself, so the adapter asks the producer for straight alpha (`--hvp-alpha straight`). A producer that shares pictures with parts that are half transparent and does not know this option shows them too dark. Frames that come as pixels are converted.
- Frames stay on the graphics card only with a producer that shares its pictures, as the [Hydra host](../../hydra-host/README.md) does: Direct3D 11 textures on Windows, dma-bufs on Linux, IOSurfaces on macOS. On macOS your app also has to start that program itself: a script that starts it in a process of its own gets no shared textures.
- Calls that send something, such as `input` and `send_app`, wait while the connection is full. So does Rune's drawing, on the window's thread, because the producer hears of every frame that was drawn or given back. That happens when the whole producer stands still, as in a debugger, and lasts until it goes on, or until its connection closes 2.5 seconds after a `stop` or `restart`.
- When sharing fails once, a `SurfaceHost` takes pixels until it ends, also from the producers that it starts later. A new `SurfaceHost` tries again.
- `snapshot` gives only frames that came as pixels.
- `Problem::NotShown` comes only on Linux and macOS. On Windows the log has a frame that Rune rejects, but nothing says that Rune cannot draw one.
- On Windows the producer must be the very program that your app starts. A script that starts it, or the `python.exe` of a virtual environment, cannot connect.

## Tests

```sh
cargo test --locked
```

The tests open no window and need no graphics card. Some of them use the surface's test program, from `../build/` or from the path in `HVP_TEST_PRODUCER`; without it they say so and check nothing. On Linux and macOS, some need `python3`.

On Linux, one test lets the producer draw on a graphics card and reads its dma-bufs. It runs only when `HVP_TEST_CARD` is set; without it, it says so and checks nothing.

Format your changes with `cargo fmt`; the tests on GitHub check it too.

The feature `testing` gives the tests of your app a producer that needs no renderer: your test program, started again. [`src/testing.rs`](src/testing.rs) says how.
