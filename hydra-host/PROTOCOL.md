# The messages of hydra_viewport_host

`hydra_viewport_host` renders for another program, your app or whatever starts it: the main process. The viewport surface ([`../surface/README.md`](../surface/README.md)) carries the frames, the window's size, the pointer and the keys between the two. This page describes the rest: the command line, the JSON messages, the JSON that comes with every frame, and the exit codes.

The version of these messages is 1 (`protocol` in the reply to `discover`).

## Command line

| Option | Meaning |
| --- | --- |
| `--help` | Prints the options and ends. |
| `--list-renderers` | Prints the id, a tab and the name of each Hydra renderer, one per line, and ends. Needs no main process. |
| `--renderer <id>` | The renderer to start with. Required. |
| `--scene <file>` | The stage to open. Without it the host starts with an empty stage. |
| `--camera <path>` | The camera prim where the free camera starts. Without it, or without such a prim, the free camera shows the whole stage from the front. |
| `--usda <slot>=<file>` | Fills a slot (see `usda`) before the first frame. Can be repeated. |
| `--setting <name>=<value>` | Writes a render setting (see [Render settings](#render-settings)): `true` and `false` as a bool, whole numbers of 32 bits as an int, other numbers as a float, anything else as a string. Can be repeated. |
| `--headlight` | Starts with the headlight on. |
| `--no-interop` | Reads every frame back instead of copying it on the graphics card. |
| `--sync-timing` | Windows: waits for the graphics card before and after each copy, so that `bl` in the frame's metadata is the time of the copy itself. |
| `--hvp-...` | The viewport surface's own options. |

The host ignores options that it does not know. Files need their full paths: both adapters start the host in its own folder, not in your app's.

## Requests and replies

A request is a JSON object with the name of an operation in `op`. The host answers the requests in their order:

```json
{"id": 7, "op": "pick", "x": 120, "y": 80}
{"re": 7, "op": "pick", "ok": true, "rev": 12, "hit": true, "path": "/World/Sphere", "point": [0.1, 1.2, 3.0]}
```

- `re`: the request's `id`, null if it had none.
- `ok`: false when the operation failed; `error` then says why.
- `rev`: the number of changes so far. A frame whose metadata has an `rv` of at least this value was drawn after the request.

The host answers between two frames. It does not answer while it opens a stage, builds a renderer or compiles its programs, so a late reply can mean a busy host. A message that is not a JSON object gets no reply.

In the host's messages, `null` in the place of a number means that the number is infinite or undefined.

### The stage

- **`open {scene, camera?}`** replaces the stage. The renderer and all slots stay. `scene` is a file, or `""` for an empty stage. The free camera starts as with `--camera`, and nothing is selected. The reply has `openMs` and everything that `query` returns. If the file cannot be opened, the old stage stays. A file that is open already is not read from the disk again.
- **`query`** describes the stage: `scene` (as given), `upAxis`, `metersPerUnit`, `bounds {min, max}` (null for an empty stage), and the paths of its `cameras` and `materials`. Prims inside instances are not listed.
- **`usda {slot?, text}`** edits the stage. A slot is a layer above the scene, in the stage's session layer. `text`, a complete `.usda` layer, replaces what the slot held; if it cannot be read, the slot keeps its content. A slot that was made later is stronger. Without `slot` the name is `user`.
- **`usda-clear {slot?}`** empties a slot.

The stage is shown at its start time code, or at 0 if it has none.

### The view

**`viewport {...}`** changes the view. All members are optional, and those for the camera apply in the order of the table. An unknown renderer, camera, display mode, pose or selection does not keep the others from being applied. The reply has `camera` (`"free"`, or the path of the scene's camera in use) and `renderer`.

| Member | Meaning |
| --- | --- |
| `renderer` | The id of the renderer to switch to. The stage, the slots, the camera and the selection stay. The reply has `rebuildMs`. If the renderer cannot be built, the previous one is built again and the rest of the message is skipped. |
| `camera` | The path of a camera prim to look through, or `"free"`. The free camera then starts where the scene's camera was, without its roll. |
| `frameAll` | `true`: the free camera moves until it shows the whole stage. |
| `home` | `true`: the free camera goes back to where it started for this stage. |
| `freeCamera` | An object sets the free camera's pose and uses it: `{target: [x, y, z], yaw, pitch, distance, fov}`, the centre of the orbit, the angles around it in radians, the distance from it and the vertical field of view in degrees. Any other value, such as `true`, only asks. The reply has the pose in `freeCamera`, unless a camera of the scene is in use. |
| `select` | The paths of the selected prims, which get an outline. `[]` selects nothing. A list with something that is no full path changes nothing. |
| `selectionColor` | `[r, g, b, a]`, the colour of the outline. |
| `aov` | The AOV to show. The host starts with `color`. |
| `display` | The display transform of `color`, see below. |
| `clear` | `[r, g, b, a]`, the colour where nothing is drawn. Without it the renderer decides. |
| `headlight` | `true` or `false`: a light at the camera, for a renderer that takes lights which are not in the scene. |
| `pause` | `true` pauses the renderer, `false` resumes it. In the reply, `pauseOk` is false for a renderer that cannot do it. |

`display` is `{mode?, config?, display?, view?, colorspace?}`:

- `mode`: `sRGB` (the default), `openColorIO` or `disabled`.
- `config`: an OpenColorIO config, a file or a URI. Without it, the one that `$OCIO` names. `$OCIO` must be set in both cases.
- `display`, `view`: names in the config. Without them, the config's defaults; in OpenColorIO's studio config the default view is `Un-tone-mapped`, which like the mode `sRGB` maps no tones.
- `colorspace`: the colour space of the renderer's picture. Without it, the config's `default`, else its `scene_linear`.

The reply has `displayMode`, the mode in use. When the host cannot show the view, that is `sRGB` and `displayError` says why. A view that needs tables which Hydra cannot apply is converted, in memory, to a single 3D table.

With an alpha below 1 in `clear`, the picture has transparent parts. The display transform then works on the colours without alpha. Afterwards the colours are multiplied with their alpha, unless the app asks for straight ones: see [Frames](#frames).

Some AOVs have values that are no colours. The host maps them, by their name:

| AOV | Shown as |
| --- | --- |
| `denoised`, `albedo`, `diffuse`, `specular`, `emission` | sRGB, cut off at 1; unchanged with the mode `disabled` |
| `cameraDepth` | the range of its values from black to white; the background is white |
| `Neye` | 0.5 n + 0.5 |
| `Pworld` | the position in the stage's bounds, per axis; the background is black |
| `Peye` | the range of its values, per axis; the background is black |

Any other AOV looks as Hydra shows it.

**`pick {x, y}`** says what is at a pixel of the frame, counted from the top left: `hit`, and with a hit `path` and `point`. `path` is empty when the thing is no prim, such as a renderer's own backdrop. Nothing is hit outside the frame.

**`save {path, aov?, format?}`** writes a picture. `path` is absolute. `format` is `exr`, `png` or `jpg`; without it, the file name's ending decides. `aov` is `color` by default.

- `exr`: the renderer's values as floats, before the display transform. The renderer must be drawing that AOV, as it does the one that is shown.
- `png`, `jpg`: 8 bits, as shown but without the outline of the selection. Only the AOV that is shown can be saved. A `png` of `color` keeps its alpha; any other picture is opaque, as over black.

The reply has `path`, `format`, `aov`, `width`, `height`, `channels` and `ms`.

### The renderer

**`discover {settingValues?, aovCandidates?, colorspace?}`** says what the host and its renderer offer:

| Member | Meaning |
| --- | --- |
| `protocol` | The version of these messages. |
| `usdVersion` | The OpenUSD that the host was built with, 2611 for 26.11. |
| `renderers` | `[{id, name}]`, as from `--list-renderers`. |
| `current` | The id of the renderer in use. |
| `settings` | The settings that the renderer declares: `[{key, name, type, default, value?}]`. `default` is text; `value` is the same as JSON, if JSON can hold it. |
| `settingValues` | The present values of the settings that the request names in `settingValues`, declared or not. Those that JSON cannot hold are left out. |
| `aovs` | The AOVs that the renderer offers, out of Hydra's usual ones and the names in the request's `aovCandidates`. |
| `commands` | The renderer's commands: `[{name, description}]`. |
| `ocioConfig` | The value of `$OCIO`. |
| `ocioDisplays` | The displays of that config: `[{name, views: [{name, usable, why?}]}]`. `usable` is false for a view that Hydra cannot apply itself to a picture in the request's `colorspace`, with the reason in `why`. |

- **`views {config?}`** lists the displays and views of an OpenColorIO config, by default the one that `$OCIO` names: `defaultDisplay` and `displays`, `[{name, defaultView, views}]`.
- **`renderer {settings?}`** builds the renderer again. `settings` maps names to values that the new renderer gets before it sees any prim. The render settings below apply after that. The reply has `renderer`, `rebuildMs` and, for values that are no single number, text or bool, their names in `skipped`.
- **`invoke {command, args?}`** runs a command of the renderer. `args` maps names to single values.
- **`ping`** does nothing. Its reply shows that the host is answering.
- **`stats`** returns measurements: `renders` and `executeMsMean` (runs of Hydra's tasks), `presented` (frames sent), `acquireMisses` (times when no shared texture was free), `bridgeFrames`, `bridgeMsMean` and `blitMsMean` (frames copied on the graphics card), `cpuPathFrames` (frames read back), `gpuWaitMsMean` (the wait for the graphics card before a frame is sent), `cpuMode` (frames go through memory), `interop` (the graphics card copies the frames: OpenGL and Direct3D share textures, or OpenGL or Metal fills the shared picture), `gpuGl` (the OpenGL version and device), `processCpuMs`, and the renderer's own statistics as text in `renderStats` and as JSON in `renderStatsJson`.

## Render settings

Render settings are attributes of the prim `/__HydraHost/Settings`, which the host reads before every frame. `--setting` writes it, in the slot `settings`. To change a setting, write that slot again with `usda`:

```
#usda 1.0
def Scope "__HydraHost"
{
    def RenderSettings "Settings"
    {
        int convergedSamplesPerPixel = 64
    }
}
```

An attribute reaches the renderer if the renderer declares a setting of that name, or a namespace that the name starts with. A declared setting goes back to its default when the attribute is gone. A RenderSettings prim of the scene is not read.

## Pointer and keys

The host moves the free camera itself. Dragging with the left button turns it around the scene, with the middle button (or Shift and the left button) moves it sideways, and with the right button changes its distance, as the wheel does. The F key shows the whole stage. While a camera of the scene is in use, only F does something: it goes back to the free camera.

## Events

Messages that no request asked for have `event` and no `re`:

- `{"event": "stage-opened", "scene": "...", "ms": 100.0}`: at the start and after each `open`. `ms` is the time it took.
- `{"event": "renderer-ready", "renderer": "<id>", "ms": 100.0}`: a renderer was built, at the start, after a switch or after `renderer`.
- `{"event": "first-sample", "renderer": "<id>", "fr": 12, "rv": 3, "ms": 100.0}`: the first frame with samples after one of the two events above. `fr` and `rv` are those of the frame, `ms` is the time since that event.
- `{"event": "resize-failed", "width": 20000, "height": 100}`: the host has no frames of that size, because the memory is short or a side is above 16384 pixels. The old size stays.

## Frames

A frame is a picture that both programs share on the graphics card, or its pixels in the connection. The two sides agree on that at the start, and `cpuMode` in the reply to `stats` says which it is. When pictures cannot be shared, or can no longer be, the pixels go through the connection, and the reason is in the message `kMode`. [How the frames travel](../surface/README.md#how-the-frames-travel) has the conditions.

On macOS the shared pictures are IOSurfaces, which the host sends to a Mach port that it inherits from the app: [Take IOSurfaces](../surface/README.md#take-iosurfaces-in-an-adapter-of-your-own) has the rules. On Linux they are dma-bufs, whose descriptors go through a second socket: [Take dma-bufs](../surface/README.md#take-dma-bufs-in-an-adapter-of-your-own) has the rules.

The colours of a frame are multiplied with their alpha, as shown and not as linear light. With the option `--hvp-alpha straight` the host divides them by it again as its last step, for an app that multiplies them itself when it draws; the Rune adapter adds that option. The member `alpha` of `kPool` and `kCpuFrame` says which it is, `premultiplied` or `straight`; without it, the colours are premultiplied. Straight colours are 0 where alpha is 0, so light that a renderer adds without any alpha is only in premultiplied ones. What `save` writes does not depend on the option.

Every frame comes with a JSON object:

| Member | Meaning |
| --- | --- |
| `r`, `aov` | The renderer and the AOV shown. |
| `fr` | The number of the frame, from 0. |
| `rv` | The number of changes that the frame shows, see `rev`. |
| `conv` | 1 when the renderer has finished the picture. |
| `pd` | The progress from 0 to 100, for a renderer that reports `percentDone`, or `numCompletedSamples` and a setting `convergedSamplesPerPixel`. |
| `buf` | `[width, height]` of the buffer that the renderer draws. |
| `in`, `k` | In the first frame after a change, the time when the change arrived (microseconds since 1970) and its kind. Else 0 and empty. |
| `ex` | The time of Hydra's tasks, in milliseconds. |
| `br`, `bl` | The time to get the picture out of Hydra, and the part of it for the copy on the graphics card. |
| `via` | `interop` for a copy on the graphics card, `cpu` for a picture read back. |
| `stats` | The renderer's own statistics, those that JSON can hold. |

When frames come too slowly, these times say where the host waits. On macOS `br` ends only when the graphics card has filled the picture, and `bl` is the time the card worked on it. There is no limit on that wait: the card could still write into a picture that the app already shows.

- A long `ex`: the renderer or Hydra's tasks.
- A long `br` with a short `bl`: on macOS the copy waits on the graphics card behind other work, such as the renderer's or the app's.
- A long `bl`: the copy itself.
- None of them is long, but `acquireMisses` in the reply to `stats` grows: the app holds all the shared pictures.

Take the times from many frames, at the same size, and compare them with those of a host that was started with `--no-interop`.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | The main process asked the host to quit. Also after `--help` and `--list-renderers`. |
| 2 | The host could not start or go on: a wrong option, no such renderer, a scene that cannot be opened. The reason follows `ERROR: ` on stderr; without any option, the text of `--help` is there instead. |
| 3 | No way to hand over frames: no connection to the main process or, on Windows, no Direct3D 11 device. The reason follows `surface: ` on stderr. |
| 4 | The main process or the connection went away. |
| 5 | The graphics device was lost, or a step of the shutdown failed. |
| 6 | No OpenGL 4.5. The reason follows `OpenGL: ` on stderr. |
| 7 | A step of the shutdown took longer than its limit, see [`../surface/README.md`](../surface/README.md). |
