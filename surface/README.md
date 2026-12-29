# Viewport surface

The viewport surface hands the frames of a renderer to an app with a window, and brings back the window's size, the pointer, the keys and the app's messages. Two processes take part: the producer draws, the main process has the window. The surface knows nothing about USD or Hydra.

The main process makes a named pipe (Windows) or a Unix domain socket (Linux, macOS) and starts the producer with its name. On Windows the frames are Direct3D 11 textures that both processes share. On Linux they can be dma-bufs, on macOS IOSurfaces. In every other case their pixels go through the connection: CPU frames. See [How the frames travel](#how-the-frames-travel).

- `producer/`: a small C++ library for the producer. [`hydra_viewport_producer.h`](producer/include/hydra_viewport_producer.h) is its interface, and [`protocol.h`](producer/src/protocol.h) describes the messages on the connection, versions 1 and 2.
- `electron/`: the main process's part for an app on Electron, see [The Electron adapter](#the-electron-adapter). It speaks both versions.
- [`rune/`](rune/README.md): the same for an app on the Rune UI framework, a crate. It speaks both versions too.
- `test/producer/`: `test_producer`, which shows a moving pattern. It is also the example for the library. `library_test` beside it checks the bytes of the messages and the command line.
- `test/stand_in_main.py`: a main process for the tests of the library. `test/unit/` and `test/electron_check.js`: the tests of the Electron adapter.

## Build and test

```sh
surface/build.sh      # Windows: surface\build.bat
ctest --test-dir surface/build --output-on-failure
```

You need CMake 3.20 or newer, Ninja and a C++20 compiler. The tests check the bytes of the messages, the command line and, if there is a Python 3, the transport, the shared pictures (with files in place of dma-bufs) and the shutdown of `test_producer`. On macOS they also send IOSurfaces from one process to another. They need no graphics card.

The tests of the Electron adapter need Node.js 22 or newer and the build above, but not Electron:

```sh
node --test "surface/test/unit/*.test.js"
```

They run with stand-ins for Electron and for the page. On macOS and Linux, `surface/electron/native/build.sh --test` builds what the tests of the shared pictures need; without it they are skipped. `test/electron_check.js` checks the picture, the input and the end of the producer in Electron itself, without showing a window. It draws on the graphics card, and on Windows it is the only check of the shared textures:

```sh
cd surface/electron/example
npm install
npx electron ../../test/electron_check.js
```

With `--shared` at the end it also fails when the frames do not come as shared textures. What follows goes to the test producer. On macOS, build the add-on first and use `--shared --share-surfaces`.

On Linux the test producer cannot share pictures of a graphics card, so `--shared` fails there. Build the add-on and use the test of [`hydra_viewport_host`](../hydra-host/README.md) instead, which compares the shared pictures with rows of pixels: `npx electron ../../../hydra-host/test/electron_test.js --shared <hydra_viewport_host> --renderer HdStormRendererPlugin --scene <file.usd>`. The host has to draw on the graphics card that Electron uses; without `--shared` the test says why the frames come as rows.

## The producer's options

`hvp::ParseCommandLine` reads these options of the producer:

| Option | Meaning | Default |
| --- | --- | --- |
| `--hvp-pipe <name>` | The name of the pipe or the path of the socket. Required. | |
| `--hvp-luid <hexadecimal>` | Windows: the graphics card of the main process, by its LUID. | the fastest card |
| `--hvp-vendor <number>`, `--hvp-device <number>` | Windows: the same by its PCI ids, for a main process that does not know the LUID. | |
| `--hvp-pool <number>` | The number of frames that can be on their way, 2 to 16. Of shared pictures on Linux and macOS there are at most 3. | 6 |
| `--hvp-format <name>` | `bgra8`, `rgba8` or `rgba16f`. | `bgra8` |
| `--hvp-colorspace <name>` | `srgb`, `linear` or `p3`: how the main process shows the values. | `srgb` |
| `--hvp-alpha <name>` | `premultiplied` or `straight`: whether the main process takes colours that are multiplied with their alpha. The Rune adapter asks for `straight`. | `premultiplied` |
| `--hvp-answer-limit`, `--hvp-renderer-limit`, `--hvp-step-limit`, `--hvp-exit-limit` | Limits of the shutdown, see below. | |

The function fails without `--hvp-pipe`, for an option without its value and for a value that the option does not take. It skips options that are not its own.

## How the frames travel

| Frames | System | Condition |
| --- | --- | --- |
| Direct3D 11 textures | Windows | Both sides use the same graphics card. |
| dma-bufs | Linux | The producer gives the library a `BufferSource`, which makes the pictures, and the main process can import them. The Rune adapter does, and the Electron adapter with [its add-on](#the-add-on-for-macos-and-linux). |
| IOSurfaces | macOS | The producer gives the library an `IOSurfaceSource` or a `BufferSource` of its own, and the main process gives it a Mach port at the start. The Rune adapter does, and the Electron adapter with [its add-on](#the-add-on-for-macos-and-linux). |
| CPU frames | all | None. Every main process has to take them on Linux and macOS. |

Shared pictures stay on the graphics card. CPU frames are copied through main memory.

The two sides agree at the start, in the messages `kHello` and `kWelcome`. Frames are shared when both sides know the same way, use the same graphics card, and the main process can import the format. If one of these is missing, or something fails later, the frames go on as CPU frames, and the producer sends the current picture again. The connection stays. Producers and main processes of different ages work together as long as they have a protocol version in common: a side ignores the ways that it does not know.

To see which way is in use, look at the producer's message `kMode`, which has the reason, or at the status and the log of your adapter. To have CPU frames in any case:

- for a producer on Linux or macOS, set `HVP_FRAMES=cpu` in its environment
- in the Electron adapter, set `forceCpu`
- in the Rune adapter, set `Config::force_cpu`

### Share pictures from a producer of your own

On macOS, [`hydra_viewport_iosurface.h`](producer/include/hydra_viewport_iosurface.h) has the `BufferSource`. Give it to `Options::buffers`, ask it for the picture of each slot, draw into that with Metal, and wait until the command buffer is completed before you call `Present`. `test_producer --share-surfaces` is an example that draws with the processor. On Linux you write the `BufferSource` for your graphics interface.

Say in `Options::alpha` whether the colours of your pictures are multiplied with their alpha. They are by default. The main process asks for the kind that it can show, which `ParseCommandLine` puts into `Options::alphaAsked`: if you can draw your pictures so, do it and set `alpha` to the same.

### Take dma-bufs in an adapter of your own

[`protocol.h`](producer/src/protocol.h) has the bytes, and these are the rules. The descriptors of the pictures do not come through the connection but through a second Unix domain socket, which your app makes and names in `kWelcome`, with the render node of its graphics card and the formats that it can import.

- The path has to fit the address of a socket: 107 bytes on Linux, 103 on macOS. With a longer one there are no shared pictures.
- The producer connects before it sends the first `kPool`. Accept it when that message comes, and wait only for a short time.
- Check the other end with `SO_PEERCRED`: the user must be your own, and the process must be the `pid` of `kHello`. The producer checks the user too, and compares the process with the `mainPid` of `kWelcome`.
- The descriptors are sent before the message that they belong to. Take one message from the socket for every `kPool` and for every `kFrame` with `fence`, also for the frames that you drop: those of a hidden window, of an earlier pool, or after your `kSetMode`.
- Compare the pool's `gen` and the frame's `seq`. Close the descriptors of an older message and take the next one. For the order, `gen` counts first, then the pool comes before its fences, and these go by `seq`, which must not fall. If a newer one comes, or none, or the wrong number of descriptors, stop: close the socket and ask for CPU frames with `kSetMode`, with the reason as its text.
- Wait for the fence before you read the picture.
- Answer every frame with `kRelease`: when your graphics card has finished reading it, when another frame replaced it before it was drawn, and when it could not be imported. Without it the producer runs out of pictures.

The producer never waits for the second socket. If it is full or closed, the producer changes to CPU frames and says so in `kMode`.

### Take IOSurfaces in an adapter of your own

[`surface_port.h`](producer/src/surface_port.h) has the message and the rules. An adapter in C++ can compile `surface_port.cpp`, which needs nothing else of this repository. The app needs to know nothing of the graphics card.

- Start the producer with `posix_spawn` inside `SurfacePort::Start`: it registers a private Mach port that the new process inherits. A process that was forked has no port, so with a start script between the two the frames are CPU frames, unless the script replaces itself with the producer (`exec`).
- All surfaces of a pool come in one message, before the `kPool` with the same `gen`. Call `SurfacePort::Take` for every `kPool`, also for one that you drop, with the `pid` of `kHello` and the number of `buffers`. It checks the sender, passes over older pools and waits only for a short time.
- When it fails, ask for CPU frames with `kSetMode`, with the reason as its text.
- A frame has no message and no fence: its picture is finished when `kFrame` comes. Answer it with `kRelease` in the same cases as above.

## How a producer ends

A producer ends when the main process asks for it (the message `kQuit`, or SIGTERM on Linux and macOS), or when the connection or the main process is gone. It stops its work, waits for the graphics card, lets go of the shared frames and then of its graphics context. Every step prints a line on stderr that starts with `[shutdown] `.

The main process should wait for that and not kill the producer: a process that goes away while the graphics card works for it can make the driver fail for the whole system.

A step that fails does not stop the others. The exit code is then 5. Each step has a limit, in milliseconds; 0 is none. When a step takes longer, the producer names it and ends itself with exit code 7.

| Limit | For | Default |
| --- | --- | --- |
| `--hvp-answer-limit` | The connection at the start, and the time until the program takes up the request to end. It may be opening a large scene. | 180000 |
| `--hvp-renderer-limit` | The release of the renderer, which may be compiling. | 180000 |
| `--hvp-step-limit` | Every other step. | 20000 |
| `--hvp-exit-limit` | The end of the process itself. | 60000, on Windows 20000 |

The exit codes are 0 after a request to end, 3 when the producer got no connection or no graphics device at the start, 4 when the connection or the main process went away, 5 when the graphics device was lost or a step failed, and 7 when a step took too long. A main process may go away after it has asked: the code is still 0.

## The two adapters

Both start the producer, watch over it and start it again when it ends by itself: after 250 ms, and the second time after 1 s. They give up after three failures in a row, and count from zero again after a run of a minute that showed frames. Your app can choose other numbers.

They differ in two things:

- The Electron adapter starts the next producer when the old one is gone. The Rune adapter starts it beside the old one when that needs more than 2.5 seconds to end, but never beside two.
- A producer that is still there 5 seconds after all its limits is ended by force. The Electron adapter ends the one process. On Linux and macOS, the Rune adapter sends SIGTERM first, and also ends the processes that the producer started.

## The Electron adapter

The scripts in `electron/` are the package `hydra-viewport-ipc-electron`, for Electron 40 or newer. Its [`package.json`](../package.json) is at the root of the repository, where npm looks for it. [`electron/example/`](electron/example) is a whole app with one viewport. The parts of the package:

- `main.js`, for the main process: a `SurfaceHost` starts the producer of one viewport, watches over it and passes on its frames.
- `preload.js`, the window's preload script: draws the frames. If your window has a preload script of its own, register this one beside it, with `session.registerPreloadScript({ type: 'frame', filePath: require.resolve('hydra-viewport-ipc-electron/preload.js') })`.
- `hydra-viewport.js`, for the page: the element `<hydra-viewport>`. A bundler finds it as `hydra-viewport-ipc-electron/hydra-viewport.js`.

### In the main process

`new SurfaceHost(options)` belongs to one element of one window:

| Option | Meaning |
| --- | --- |
| `webContents` | The window's. Required. |
| `producerPath`, `producerArgs`, `env` | How the producer is started. Only the path is required. The producer runs in its own folder, so files in its arguments need their full paths. The adapter adds the `--hvp-` options itself. |
| `id` | The `viewport-id` of the element, `main` by default. A page can have several viewports. |
| `format`, `colorSpace`, `poolSize` | The `--hvp-` options of these names. |
| `forceCpu` | CPU frames also where textures could be shared. |
| `log` | A function that gets every line of the adapter and of the producer's output. Without it they go to the console. |

The limits and the numbers of restarts have defaults: `DEFAULTS` in [`main.js`](electron/main.js) lists and explains them. The constructor throws for a `poolSize` or a limit of the shutdown that the producer does not take.

The producer starts when its element is in the page, and goes on when the page is loaded again. When the host gives up on it, the host has the state `failed` and emits `failed` with `{reason, exitCode, signal, detail, failures}`. It also emits `state` with the name of every new state, and `fallback` with the reason when it changes from shared textures to CPU frames.

- `stop()` ends the producer and returns a promise for the time when it is gone. It happens by itself when the window closes.
- `restart()` starts the producer again, also after the host has given up.
- `retryTexture()` tries shared textures again after a change to CPU frames.
- `watchWindow(window)` is for a window with `backgroundThrottling: false`. The page of such a window does not learn that it is hidden, and the producer would go on drawing.

### The add-on for macOS and Linux

On macOS and Linux a producer hands its pictures over in a way that Node.js cannot receive by itself. A small add-on can. Without it everything works, with CPU frames. On Windows you need none.

There are two ways to get it. There is no release yet, so for now build it yourself:

- **Ready built, from the first release on.** A release will have the adapter as a file, `hydra-viewport-ipc-electron-<version>.tgz`, with the add-on for macOS (Apple and Intel processors) and for Linux (x64, with glibc 2.35 or newer, as in Ubuntu 22.04). Install that file in place of the repository, and you need no compiler:

  ```sh
  npm install https://github.com/joaovbs96/hydra-viewport-ipc/releases/download/<tag>/hydra-viewport-ipc-electron-<version>.tgz
  ```

- **Built by you.** You need a C++20 compiler (on macOS, Apple's command line tools) and Node.js with its headers, as from nodejs.org:

  ```sh
  sh node_modules/hydra-viewport-ipc-electron/surface/electron/native/build.sh
  ```

  `npm install` does not do this, and removes the add-on when it installs the package again. If you always want it, call the script from `postinstall` in your app's `package.json`. If your headers are somewhere else, name their folder in `NODE_INCLUDE`.

What to know:

- The adapter finds the add-on by itself at the next start of your app, first one that you built. If there is none for a system, the frames are CPU frames. If one does not load, the log says why.
- One build works with every version of Electron and Node.js.
- The producer has to share its pictures too. On Linux it also has to draw on the same graphics card as Electron. The adapter knows that card by the name of the driver that draws the page. If it cannot tell which card it is, as with two of the same maker that Electron both has open, there are CPU frames.
- If a driver takes a picture without an error but shows nothing, the adapter cannot see that. The option `forceCpu` gives CPU frames then.
- To see whether it works, look at `mode` in the status: `texture`, or `cpu` with the reason in `fallbackReason`: `no-textures`, `adapter-mismatch`, `import-error`, `transfer-error`, `draw-error` or `slots-starved`, some with a text after a colon. [`main.d.ts`](electron/main.d.ts) says what each means.
- If you bundle your main process into one file, leave this package out of the bundle. The adapter looks for the add-on beside its own files.
- The add-on is not signed. If you sign your app, sign it with the rest.

### In the page

`<hydra-viewport>` has these attributes:

| Attribute | Meaning |
| --- | --- |
| `viewport-id` | The `id` of its `SurfaceHost`. |
| `render-size` | `<width>x<height>`: a fixed size for the frames. Without it they have the size of the element in pixels of the screen. |
| `alpha` | The page shows through where a frame is transparent. The colours are premultiplied, unless the producer says that they have straight alpha. |

It sends the producer the pointer, the wheel and, while it has the focus, the keys. `sendApp(data)` sends a message of your own, a text or bytes. The element has these events:

| Event | `detail` |
| --- | --- |
| `nv-status` | The status, which the property `status` has too. `state` is `starting`, `running`, `restarting`, `failed` or `stopped`, or `no-host` or `no-preload` when a part of the adapter is missing. `mode` is `texture` or `cpu`; `fallbackReason` and `failure` say why something does not work; `adapter` is the graphics card. |
| `nv-frame` | A frame was drawn: its number `frame`, `width`, `height`, `mode`, and in `metadata` the text that the producer gave it. |
| `nv-app` | A message of the producer, in `bytes`. |

### What to know

- The page can send the producer any message. `hydra_viewport_host` opens and saves files when it is told to. So show only pages of your own in a window with a viewport, and let it go to no other: see `will-navigate` in the example.
- When the app quits, it does not wait for the producer. The producer runs on until its work on the graphics card is done, and ends by itself.
- After a crash of the producer on Windows, the app keeps the memory of its textures until the app ends.
- A page that was loaded again gets a new picture, but no message a second time. It has to ask your producer for what it needs.
