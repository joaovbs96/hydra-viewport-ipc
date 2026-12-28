# Viewport surface

The viewport surface hands the frames of a renderer to an app with a window, and brings back the window's size, the pointer, the keys and the app's messages. Two processes take part: the producer draws, the main process has the window. The surface knows nothing about USD or Hydra.

The main process makes a named pipe (Windows) or a Unix domain socket (Linux, macOS) and starts the producer with its name. On Windows the frames are Direct3D 11 textures that both processes share. On Linux and macOS, and on Windows when textures cannot be shared, their pixels go through the connection: CPU frames.

- `producer/`: a small C++ library for the producer. [`hydra_viewport_producer.h`](producer/include/hydra_viewport_producer.h) is its interface, and [`protocol.h`](producer/src/protocol.h) describes the messages on the connection, versions 1 and 2.
- `electron/`: the main process's part for an app on Electron, see [The Electron adapter](#the-electron-adapter). It speaks version 1.
- [`rune/`](rune/README.md): the same for an app on the Rune UI framework, a crate. It speaks both versions.
- `test/producer/`: `test_producer`, which shows a moving pattern. It is also the example for the library. `library_test` beside it checks the bytes of the messages and the command line.
- `test/stand_in_main.py`: a main process for the tests of the library. `test/unit/` and `test/electron_check.js`: the tests of the Electron adapter.

## Build and test

```sh
surface/build.sh      # Windows: surface\build.bat
ctest --test-dir surface/build --output-on-failure
```

You need CMake 3.20 or newer, Ninja and a C++20 compiler. The tests check the bytes of the messages, the command line and, if there is a Python 3, the transport and the shutdown of `test_producer`. They need no graphics card.

The tests of the Electron adapter need Node.js 22 or newer and the build above, but not Electron:

```sh
node --test "surface/test/unit/*.test.js"
```

They run with stand-ins for Electron and for the page. `test/electron_check.js` checks the picture, the input and the end of the producer in Electron itself, without showing a window. It draws on the graphics card, and on Windows it is the only check of the shared textures:

```sh
cd surface/electron/example
npm install
npx electron ../../test/electron_check.js
```

## The producer's options

`hvp::ParseCommandLine` reads these options of the producer:

| Option | Meaning | Default |
| --- | --- | --- |
| `--hvp-pipe <name>` | The name of the pipe or the path of the socket. Required. | |
| `--hvp-luid <hexadecimal>` | Windows: the graphics card of the main process, by its LUID. | the fastest card |
| `--hvp-vendor <number>`, `--hvp-device <number>` | Windows: the same by its PCI ids, for a main process that does not know the LUID. | |
| `--hvp-pool <number>` | The number of frames that can be on their way, 2 to 16. | 6 |
| `--hvp-format <name>` | `bgra8`, `rgba8` or `rgba16f`. | `bgra8` |
| `--hvp-colorspace <name>` | `srgb`, `linear` or `p3`: how the main process shows the values. | `srgb` |
| `--hvp-answer-limit`, `--hvp-renderer-limit`, `--hvp-step-limit`, `--hvp-exit-limit` | Limits of the shutdown, see below. | |

The function fails without `--hvp-pipe`, for an option without its value and for a value that the option does not take. It skips options that are not its own.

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
| `forceCpu` | CPU frames on Windows too. |
| `log` | A function that gets every line of the adapter and of the producer's output. Without it they go to the console. |

The limits and the numbers of restarts have defaults: `DEFAULTS` in [`main.js`](electron/main.js) lists and explains them. The constructor throws for a `poolSize` or a limit of the shutdown that the producer does not take.

The producer starts when its element is in the page, and goes on when the page is loaded again. When the host gives up on it, the host has the state `failed` and emits `failed` with `{reason, exitCode, signal, detail, failures}`. It also emits `state` with the name of every new state, and `fallback` with the reason when it changes from shared textures to CPU frames.

- `stop()` ends the producer and returns a promise for the time when it is gone. It happens by itself when the window closes.
- `restart()` starts the producer again, also after the host has given up.
- `retryTexture()` tries shared textures again after a change to CPU frames.
- `watchWindow(window)` is for a window with `backgroundThrottling: false`. The page of such a window does not learn that it is hidden, and the producer would go on drawing.

### In the page

`<hydra-viewport>` has these attributes:

| Attribute | Meaning |
| --- | --- |
| `viewport-id` | The `id` of its `SurfaceHost`. |
| `render-size` | `<width>x<height>`: a fixed size for the frames. Without it they have the size of the element in pixels of the screen. |
| `alpha` | The page shows through where a frame is transparent. The colours of the frame are premultiplied. |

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
