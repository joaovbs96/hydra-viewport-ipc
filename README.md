# hydra-viewport-ipc

Runs an OpenUSD Hydra renderer in a process of its own and shows its frames in your desktop app. That is the "ipc" in the name: inter-process communication. Your app sends back the pointer, the keys and its commands. A crash or a hanging driver ends the renderer's process, not your app.

On Windows the frames are textures that both processes share. On Linux and macOS their pixels come over a Unix domain socket.

It works with any Hydra render delegate: Storm, which comes with OpenUSD, [PrismRT](https://github.com/joaovbs96/prism-rt), or another one. There are two adapters: for apps on Electron, and for apps on the [Rune](https://github.com/anomalyco/rune) UI framework.

This is a preview: its interfaces can change. [PrismRT Viewer](https://github.com/joaovbs96/prism-rt-viewer) is an app that uses it.

![Your app and the renderer are two processes. Frames go to your app, input and messages come back.](docs/architecture.svg)

## What is here

- [`hydra-host/`](hydra-host/README.md): `hydra_viewport_host`, the program that draws. It opens a USD scene and has no window. Your app controls it with JSON messages: [`PROTOCOL.md`](hydra-host/PROTOCOL.md).
- [`surface/`](surface/README.md): the viewport surface, which passes frames, input and messages between two processes. It knows nothing about USD or Hydra, so a renderer without Hydra can use it too.
  - `producer/` is the part for the program that draws, a small C++ library.
  - [`electron/`](surface/README.md#the-electron-adapter) is the adapter for Electron, a `<hydra-viewport>` element for your page.
  - [`rune/`](surface/rune/README.md) is the adapter for Rune, a crate.

## What works where

| | Windows | Linux | macOS |
| --- | --- | --- | --- |
| Electron 40 or newer | shared textures | CPU frames | CPU frames |
| Rune | shared textures | CPU frames | CPU frames |

Shared textures stay on the graphics card. CPU frames are read back from it and sent through the connection, which takes longer, above all for a large window. Windows uses them too when a texture cannot be shared.

## Try it

Build the surface, which needs only CMake 3.20, Ninja and a C++20 compiler (Visual Studio 2022 on Windows):

```sh
surface/build.sh      # Windows: surface\build.bat
```

It comes with a test program that draws a moving pattern. Look at it in one of the two examples:

```sh
cd surface/electron/example
npm install
npm start
```

```sh
cd surface/rune
cargo run --example viewport -- ../build/test_producer
```

For a USD scene, build the host as [its page](hydra-host/README.md) says, and give it to the example, here with Storm. Write the full path of the scene: the host runs in its own folder.

```sh
npm start -- <hydra_viewport_host> <scene>
cargo run --example viewport -- <hydra_viewport_host> --renderer HdStormRendererPlugin --scene <scene>
```

## Use it in your app

There are no releases. Take the adapter and the program that draws from the same commit, and name that commit.

On Electron:

```sh
npm install "git+https://github.com/joaovbs96/hydra-viewport-ipc#<commit>"
```

```js
// The main process.
const { SurfaceHost } = require('hydra-viewport-ipc-electron');

const window = new BrowserWindow({ webPreferences: { preload: require.resolve('hydra-viewport-ipc-electron/preload.js') } });
new SurfaceHost({
  webContents: window.webContents,
  producerPath: '<hydra_viewport_host>',
  producerArgs: ['--renderer', 'HdStormRendererPlugin', '--scene', '<full path of the scene>'],
});
```

```html
<!-- The page. -->
<hydra-viewport style="height: 100vh"></hydra-viewport>
<script src="node_modules/hydra-viewport-ipc-electron/surface/electron/hydra-viewport.js"></script>
```

[`surface/README.md`](surface/README.md#the-electron-adapter) has the options, the events and the limits.

On Rune, the crate `hydra-viewport-ipc-rune` gives you a `SurfaceHost` that draws into a `NativeSurface`. [Its page](surface/rune/README.md) shows how.

With another framework, your app has to speak the protocol of the [viewport surface](surface/README.md) itself. [`protocol.h`](surface/producer/src/protocol.h) describes its messages, and [`wire.js`](surface/electron/wire.js) of the Electron adapter shows in one small file how to write and read them.

## Test

```sh
ctest --test-dir surface/build --output-on-failure     # with Python 3
node --test "surface/test/unit/*.test.js"              # the Electron adapter, with Node.js 22 or newer
cargo test --locked                                    # the Rune adapter, in surface/rune
```

They need no graphics card and open no window. Build the surface first: the tests of the adapters use its test program.

## Problems

Report problems in [this repository's issues](../../issues), and security problems privately, as PrismRT's [security policy](https://github.com/joaovbs96/prism-rt/blob/main/SECURITY.md) describes.

## Licence

Apache License 2.0, see [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE).
