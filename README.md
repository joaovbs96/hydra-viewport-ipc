# hydra-viewport-ipc

Add an OpenUSD viewport to your own desktop app. You get orbit controls, picking, selection outlines, AOVs, OpenColorIO views and your choice of Hydra renderer, without linking OpenUSD into your app.

There are adapters for [Electron](https://www.electronjs.org) and for [Rune](https://github.com/anomalyco/rune), a Rust UI framework. The renderer can be Storm, which comes with OpenUSD, [PrismRT](https://github.com/joaovbs96/prism-rt), or any other Hydra render delegate.

> **Preview:** this is an early version, and its interfaces may still change. [PrismRT Viewer](https://github.com/joaovbs96/prism-rt-viewer) is built on it.

## How it works

The renderer runs in a separate process, `hydra_viewport_host`, and talks to your app over IPC (inter-process communication). It sends finished frames to your app. Your app sends back mouse and keyboard input, the viewport's size, and commands such as "open this scene", which the host answers.

![Your app and the renderer run as two processes. Frames go to your app, input goes back, and JSON messages go both ways.](docs/architecture.svg)

Running it separately has a few advantages:

- **Your app survives a renderer crash.** If the renderer or its driver goes down, the adapter restarts it while your app keeps running. It gives up after three failures in a row.
- **Your UI stays responsive** while a large scene loads or shaders compile, even though the viewport itself has to wait.
- **Your build stays simple.** Only the host needs OpenUSD and its libraries. Your app only needs the adapter.

How frames reach your app depends on the platform:

| | Windows | Linux | macOS |
| --- | --- | --- | --- |
| Electron 40 or newer | shared textures | shared textures* | shared textures* |
| Rune | shared textures | shared textures | shared textures |

Shared textures never leave the graphics card. CPU frames are copied through main memory, which is slower, especially at large sizes. The frames change to them by themselves if a picture can't be shared.

\* With a small [add-on](surface/README.md#the-add-on-for-macos-and-linux), else CPU frames.

## Try it

You can try a viewport without building OpenUSD: the repository has a small test program that draws a moving pattern. To build it, you need CMake 3.20 or newer, Ninja and a C++20 compiler (Visual Studio 2022 on Windows):

```sh
surface/build.sh      # Windows: surface\build.bat
```

Then start one of the examples. The Electron one needs Node.js, and `npm install` downloads Electron:

```sh
cd surface/electron/example
npm install
npm start
```

The Rune one needs Rust 1.99 or newer:

```sh
cd surface/rune
cargo run --example viewport -- ../build/test_producer
```

To view a USD scene instead, [build the host](hydra-host/README.md#build) and pass it to the same example:

```sh
# in surface/electron/example
npm start -- <hydra_viewport_host> <scene>

# in surface/rune
cargo run --example viewport -- <hydra_viewport_host> --renderer HdStormRendererPlugin --scene <scene>
```

Use the full path of the scene, because the host runs in its own folder.

## Add it to your app

You need two things:

- **The host**, built against your own OpenUSD 26, OpenImageIO and OpenColorIO ([instructions](hydra-host/README.md#build)). It's a separate program that you ship with your app, along with those libraries. On Windows and Linux it needs a graphics driver with OpenGL 4.5.
- **The adapter** for your framework.

There is no release yet, so pick a commit and use the same one for both.

### Electron

Install the adapter:

```sh
npm install "git+https://github.com/joaovbs96/hydra-viewport-ipc#<commit>"
```

On macOS and Linux, also build the add-on that lets frames stay on the graphics card. Without it your app works too, but frames are slower:

```sh
sh node_modules/hydra-viewport-ipc-electron/surface/electron/native/build.sh
```

You need a C++ compiler for that. Once there is a release, its package will have the add-on ready built: see [the add-on](surface/README.md#the-add-on-for-macos-and-linux). There is nothing to change in your code.

Start the host from your main process, once Electron is ready:

```js
const { BrowserWindow } = require('electron');
const { SurfaceHost } = require('hydra-viewport-ipc-electron');

const window = new BrowserWindow({
  webPreferences: { preload: require.resolve('hydra-viewport-ipc-electron/preload.js') },
});
new SurfaceHost({
  webContents: window.webContents,
  producerPath: '<hydra_viewport_host>',
  producerArgs: ['--renderer', 'HdStormRendererPlugin', '--scene', '<full path of the scene>'],
});
```

Then put the viewport in your page:

```html
<hydra-viewport style="height: 100vh"></hydra-viewport>
<script src="node_modules/hydra-viewport-ipc-electron/surface/electron/hydra-viewport.js"></script>
```

The [example app](surface/electron/example) has the complete code. The [Electron guide](surface/README.md#the-electron-adapter) covers all options and events, several viewports in one window, and using your own preload script.

> **Security:** a page can tell the host to open and save files, so load only pages you trust in a window that has a viewport.

### Rune

Add the crate to your `Cargo.toml`:

```toml
[dependencies]
hydra-viewport-ipc-rune = { git = "https://github.com/joaovbs96/hydra-viewport-ipc", rev = "<commit>" }
```

It gives you a `SurfaceHost` that draws into a Rune `NativeSurface`. The [Rune guide](surface/rune/README.md) has a complete example and tells you which Rune commit to pin.

### Another framework

You can write your own adapter. The protocol is described in [`protocol.h`](surface/producer/src/protocol.h), and the Electron adapter's [`wire.js`](surface/electron/wire.js) shows how to read and write it in one small file.

Planned for later: a small shared library with a plain C interface that starts the host, connects to it and receives its frames. The Electron and Rune adapters would build on it too, and an adapter for another framework would mostly have to show the picture and pass on the input.

## Control the viewport

In Electron, you can orbit, pan and zoom with the mouse right away. In Rune, your app passes pointer and key events on with `host.input`, as [the example](surface/rune/examples/viewport.rs) does for dragging.

For everything else, your app sends the host JSON messages. In an Electron page, a button that opens another scene looks like this:

```js
const viewport = document.querySelector('hydra-viewport');

openButton.addEventListener('click', () => {
  viewport.sendApp(JSON.stringify({ id: 1, op: 'open', scene: '/scenes/kitchen.usd' }));
});

// The host's answers and events.
viewport.addEventListener('nv-app', (event) => {
  console.log(JSON.parse(new TextDecoder().decode(event.detail.bytes)));
});
```

Two things to know:

- Messages are dropped until the viewport is running. The `nv-status` event tells you when its `state` is `running`.
- After a crash, the host starts again with its original command line. Your app has to send again what it changed since then.

There are messages to pick objects, edit the stage, switch renderers and cameras, change render settings, show AOVs and save pictures. [`PROTOCOL.md`](hydra-host/PROTOCOL.md) describes them all.

## Use your own renderer

If your renderer doesn't use Hydra, you can still use the adapters. The [viewport surface](surface/README.md), the part that moves frames and input between the two processes, knows nothing about USD. Link its small C++ library ([`hydra_viewport_producer.h`](surface/producer/include/hydra_viewport_producer.h)) into your renderer, and your app can show its frames in the same way. The [test program](surface/test/producer/test_producer.cpp) is a good starting point.

## Repository layout

| Folder | Contents |
| --- | --- |
| [`hydra-host/`](hydra-host/README.md) | `hydra_viewport_host`, the program that opens USD scenes and renders them |
| [`surface/producer/`](surface/README.md) | The C++ library that sends frames and receives input |
| [`surface/electron/`](surface/README.md#the-electron-adapter) | The Electron adapter |
| [`surface/rune/`](surface/rune/README.md) | The Rune adapter |

## Run the tests

Build the surface first, because the adapter tests use its test program. The tests need no graphics card and open no windows.

```sh
ctest --test-dir surface/build --output-on-failure     # some tests need Python 3
node --test "surface/test/unit/*.test.js"              # Electron adapter, needs Node.js 22 or newer
(cd surface/rune && cargo test --locked)               # Rune adapter
```

## Get help

Found a bug or have a question? [Open an issue](../../issues). Please report security problems privately, as described in PrismRT's [security policy](https://github.com/joaovbs96/prism-rt/blob/main/SECURITY.md).

## Licence

Apache License 2.0. See [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE).
