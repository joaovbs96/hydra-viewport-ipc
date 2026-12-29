# Hydra host

`hydra_viewport_host` opens a USD stage, draws it with a Hydra render delegate and hands every frame to another program through the [viewport surface](../surface/README.md). It has no window. Your app starts it and controls it; [`PROTOCOL.md`](PROTOCOL.md) describes how.

## Build

The host needs OpenUSD 26 with GPU imaging, OpenImageIO and OpenColorIO, the very builds that it runs with. `CMAKE_PREFIX_PATH` says where they are installed. It is tested with OpenUSD 26.11, OpenImageIO 3.1 and OpenColorIO 2.6.

**With an OpenUSD of your own**, name the folders of the three. OpenUSD's `build_usd.py` can build the other two into the same folder (`--openimageio --opencolorio`); then one name is enough.

```sh
CMAKE_PREFIX_PATH=<OpenUSD>:<OpenImageIO>:<OpenColorIO> hydra-host/build.sh
```

**With [PrismRT](https://github.com/joaovbs96/prism-rt)**, name only its install, which knows the libraries that it was built with. Its [build page](https://github.com/joaovbs96/prism-rt/blob/main/docs/building.md) says how to build it with Hydra. Install it into a folder of your choice:

```sh
cmake --install <PrismRT build> --config RelWithDebInfo --prefix <install>
CMAKE_PREFIX_PATH=<install> hydra-host/build.sh
```

On Windows, in PowerShell, with `;` between the folders:

```powershell
$env:CMAKE_PREFIX_PATH = "<install>"
hydra-host\build.bat
```

The programs are then in `hydra-host/build`. If CMake cannot find the Python that OpenUSD was built with, set `Python3_ROOT_DIR` to the folder of that Python.

## Test and run

```sh
ctest --test-dir hydra-host/build --output-on-failure
hydra-host/build/hydra_viewport_host --list-renderers
```

`ctest` runs the unit tests. Those with the label `gpu` draw into textures and are skipped without a graphics driver; the others draw nothing. `--list-renderers` prints the renderers that the host finds and shows that all libraries load; `--help` prints all options. OpenUSD's Storm is always there. For another render delegate, `PXR_PLUGINPATH_NAME` has to name the folder of its `plugInfo.json`, as for usdview.

On Windows, the folders with the DLLs of OpenUSD and the other libraries must be in `PATH`. An install of PrismRT sets all of this up:

```sh
. <install>/bin/prism_env.sh      # Windows: . <install>\bin\prism_env.ps1
```

PrismRT releases its graphics device in the background, and the end of the host could cut that off. So the host sets PrismRT's variable `PRISM_GPU_BACKGROUND_TEARDOWN` to 0, unless it is set already: the release then waits for the device. No other renderer reads it.

To see the host at work, give it to one of the [examples](../README.md#try-it). `test/settings_test.py <hydra_viewport_host>` checks the host with PrismRT, and needs a graphics card: PrismRT's render settings, the free camera, the selection and saved pictures. `test/electron_test.js` compares the frames on the graphics card with rows of pixels in Electron; the file says how to run it.

On Windows and Linux the host needs a driver with OpenGL 4.5 (compatibility profile), also when the renderer uses the CPU. On Linux it uses EGL and needs no display server; on a computer without a graphics card, Mesa's software driver is enough. To share its frames as dma-bufs, the host also needs a Vulkan 1.1 driver of the same graphics card with the extensions for dma-bufs, and the headers of Vulkan and OpenGL (`GL/glcorearb.h`) when it is built. Without one of these it sends CPU frames. On macOS the host uses Metal.

On Linux, `cmake --install hydra-host/build --prefix <PrismRT package>` puts the program into the `bin` folder of a PrismRT package that was built with the same libraries. It then uses those of the package.

## What is here

- `src/hydra_viewport_host.cpp`: the program, with its options, messages and frame loop. `src/js_values.h` and `src/settings_prim.h` read the values in both.
- `src/hydra_host.*`: the stage, the renderer and Hydra's scene indices between them, in the order of OpenUSD's `UsdImagingGLEngine`. `src/render_control.*` drives the renderer.
- `src/viewport_bridge.*`, `src/viewport_readback.cpp`, `src/texture_bytes.h`: the way of a picture from Hydra into a frame.
- `src/surface_bridge.*`: the same for macOS, into an IOSurface, with Metal.
- `src/image_io.*`: pictures saved into files.
- `src/selection_outline.*`: the outline of the selected prims, the same for every renderer.
- `src/fullscreen_pass.*`: a shader over a whole picture, for the outline and for how AOVs and colours are shown.
- `src/camera_manip.*`, `src/camera_pose.h`: the free camera and its pose in the messages.
- `src/aov_display.h`, `src/ocio_check.*`: how AOVs and colours are shown.
- `src/gl_context*`: the OpenGL context without a window.
- `src/host_thread_priority.h`, `src/utf8.manifest`: for Windows, the priority of the frame loop's thread and file names in UTF-8.
- `test/`: the tests.
- `repro/`: shows [a bug of OpenUSD](repro/README.md) that the host works around.
