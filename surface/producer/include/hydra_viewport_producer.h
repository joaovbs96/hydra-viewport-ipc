// Viewport surface producer library. No USD, no Hydra: frames out, input in.
// A renderer fills pool slots (GPU copy or CPU upload) and presents them. Windows shares D3D11 textures with the
// main process, the one with the window. Linux and macOS share the pictures that a BufferSource makes, and without one
// send every frame as CPU rows over a Unix domain socket.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
#endif

namespace hvp {

// The hello's `v` is the oldest version this library speaks (a version 1 main process accepts no other value) and its
// `vmax` the newest; the welcome names the one to use.
constexpr uint32_t kProtocolVersion = 2;
constexpr uint32_t kMinProtocolVersion = 1;

enum class PixelFormat : uint32_t { Bgra8 = 1, Rgba8 = 2, Rgba16F = 3 };
// Declared with the pool: the main process shows the textures in this colour space.
enum class ColorSpace : uint32_t { Srgb = 1, LinearSrgb = 2, DisplayP3 = 3 };
// Whether the colours are multiplied with their alpha. Opaque pictures are the same either way.
enum class Alpha : uint32_t { Premultiplied = 1, Straight = 2 };

// Limits of the shutdown, 0 for none. The first two are long: an app can be healthy and busy for as long as a large
// scene opens or a graphics driver compiles.
struct ShutdownLimits {
    uint32_t answerMs = 180000;    // until the app takes up the request, and before that for the connection
    uint32_t rendererMs = 180000;  // for the step that releases the renderer
    uint32_t stepMs = 20000;       // for each other step
#ifdef _WIN32
    uint32_t exitMs = 20000;       // for the exit, which runs no handlers here
#else
    uint32_t exitMs = 60000;       // for exit(), whose handlers may wait for a renderer's last work
#endif
};

#ifndef _WIN32
// A picture that both processes can use. The library sends the main process a reference of its own.
struct SharedBuffer {
    int fd = -1;                      // Dmabuf: the descriptor
#ifdef __APPLE__
    void* surface = nullptr;          // IOSurface: the IOSurfaceRef
#endif
    uint32_t stride = 0, offset = 0;  // of the rows, in bytes
};
struct SharedPictures {
    uint32_t fourcc = 0;              // Dmabuf: the DRM format; IOSurface: the pixel format
    uint64_t modifier = 0;            // Dmabuf: of the DRM format, 0 for linear
    std::vector<SharedBuffer> buffers;
};
struct ImportFormat { uint32_t fourcc; uint64_t modifier; };

// Makes the pictures of the slots on the graphics card, and keeps them until Drop. It has to outlive the surface, which
// calls it from Surface::Create, PollEvent, ReleaseFrames and its destructor.
class BufferSource {
public:
    enum class Kind { IOSurface, Dmabuf };
    virtual ~BufferSource() = default;
    virtual Kind BufferKind() const = 0;
    // The graphics card's name, for people: Surface::AdapterName. Empty: not known.
    virtual std::string AdapterName() const { return {}; }
    // Linux: the render node of the graphics card, as in /dev/dri/renderD128. Empty: not known.
    virtual std::string RenderNode() const { return {}; }
    // `count` pictures for the pool `gen`: a slot's `gen` and `index` name one of them. For Dmabuf only in one of the
    // `formats`, which the main process can import. False: `error` says why there are none, and the frames go as CPU rows.
    virtual bool Make(uint32_t gen, uint32_t width, uint32_t height, PixelFormat format, uint32_t count,
                      const std::vector<ImportFormat>& formats, SharedPictures* out, std::string* error) = 0;
    // The library is done with the pool. The main process may still show one of its pictures, so nothing may draw into it.
    virtual void Drop(uint32_t gen) = 0;
};
#endif

struct Options {
    std::string pipeName;            // pipe (Windows) or socket path that the main process made for this launch
    uint64_t adapterLuid = 0;        // the main process's graphics card; 0: by vendorId and deviceId
    uint32_t vendorId = 0, deviceId = 0;  // its PCI ids; 0: the fastest card, or any device of the vendor
    uint32_t poolSize = 6;           // 2 to 16; a BufferSource is asked for 3 at most
    PixelFormat format = PixelFormat::Bgra8;
    ColorSpace colorSpace = ColorSpace::Srgb;
    // What the pictures have, as it is told to the main process. Only the producer knows it: the command line leaves it alone.
    Alpha alpha = Alpha::Premultiplied;
    // What the main process asks for with --hvp-alpha. A producer that draws its pictures so sets `alpha` to it.
    Alpha alphaAsked = Alpha::Premultiplied;
    ShutdownLimits shutdownLimits;   // see BeginShutdown
    bool cpuOnly = false;            // no graphics device: only PresentPixels
#ifndef _WIN32
    // Null, or HVP_FRAMES=cpu in the environment: every frame goes as CPU rows. macOS: see hydra_viewport_iosurface.h.
    BufferSource* buffers = nullptr;
#endif
    uint32_t connectTimeoutMs = 10000;
};

// Reads --hvp-pipe, --hvp-luid, --hvp-vendor, --hvp-device, --hvp-pool, --hvp-format, --hvp-colorspace, --hvp-alpha,
// --hvp-answer-limit, --hvp-renderer-limit, --hvp-step-limit and --hvp-exit-limit (ShutdownLimits, in milliseconds). Skips
// any other argument.
// False without --hvp-pipe, or for a value that its option does not take: `error`, if given, says why.
bool ParseCommandLine(int argc, char** argv, Options* out, std::string* error);

// Exit codes: kExitNoSurface without a surface, else the one that the Shutdown event has.
constexpr int kExitQuit = 0;            // the main process asked for it
constexpr int kExitNoSurface = 3;       // Surface::Create failed: no connection, or no device for the frames
constexpr int kExitConnectionLost = 4;  // the main process or the connection went away
constexpr int kExitDeviceLost = 5;      // the D3D11 device was removed (driver reset, TDR), or a shutdown step failed
constexpr int kExitShutdownLimit = 7;   // a step of the shutdown took longer than its limit

// Ready: a frame was drawn and the next one is wanted.
enum class EventType : uint32_t { None, Resize, Input, Visibility, Ready, App, ModeChanged, Shutdown };
enum class InputKind : uint8_t { PointerDown = 1, PointerUp, PointerMove, Wheel, KeyDown, KeyUp, PointerLeave };

struct Event {
    EventType type = EventType::None;
    // Resize: the frame size asked for, in pixels. Surface::Width() and Height() keep the old one if it cannot be made.
    uint32_t width = 0, height = 0;
    float dpr = 1.0f;                // Resize
    bool visible = true;             // Visibility: the first event when the window is hidden at the start
    bool cpuMode = false;            // ModeChanged: present the current picture again, the last one may not have been shown
    InputKind inputKind = InputKind::PointerMove;
    uint8_t button = 0;
    uint16_t mods = 0;               // 1 shift, 2 ctrl, 4 alt, 8 meta
    uint32_t buttons = 0;
    float x = 0, y = 0, dx = 0, dy = 0;  // frame pixels; dx, dy: wheel delta or move delta
    char key[24] = {};               // named as in the web's KeyboardEvent.key, null terminated
    std::vector<uint8_t> app;        // App: opaque bytes from the main process
    std::string reason;              // Shutdown; ModeChanged: why, if the main process says so
    int exitCode = kExitQuit;        // Shutdown: the code the process should exit with
};

// Its memory is the library's, and valid until the slot is presented or cancelled. Do that before the next PollEvent:
// a resize drops the old pool soon after, also with slots that did not come back. ReleaseFrames ends all slots at once.
struct Slot {
    int index = -1;
    uint32_t gen = 0;
#ifdef _WIN32
    ID3D11Texture2D* texture = nullptr;
#else
    uint8_t* pixels = nullptr;       // null: the picture is the BufferSource's
    size_t rowPitch = 0;
#endif
    uint32_t width = 0, height = 0;
    PixelFormat format = PixelFormat::Bgra8;
};

struct PresentInfo {
    uint64_t frame = 0;              // its number, never lower than that of the frame before
    bool bottomUp = false;           // row 0 is the bottom of the picture
    std::string metadata;            // opaque to the library, sent with the frame
#ifndef _WIN32
    // Dmabuf: a sync_file that is signalled when the picture is finished. The library closes it. Without one the picture
    // has to be finished before Present.
    int fence = -1;
#endif
};

struct Stats {
    uint64_t presented = 0;
    uint64_t acquireMisses = 0;      // acquire found no free slot
    uint64_t bytesSent = 0;
    uint32_t gen = 0;
    bool cpuMode = false;
    double processCpuMs = 0;
    double gpuWaitMsMean = 0;
};

class Surface {
public:
    virtual ~Surface() = default;
    // Connects, handshakes, builds the first pool. Null on failure: `error`, if given, says why.
    // On Linux and macOS it ignores SIGPIPE unless the program handles it: the shutdown writes also when nobody reads.
    static std::unique_ptr<Surface> Create(const Options& opt, std::string* error);

    // Call once per frame. Pool changes (resize, mode) are applied inside.
    virtual bool PollEvent(Event* out, uint32_t timeoutMs) = 0;

    // Free slot, or false: the main process holds all of them (counted as a miss), or there is no memory for one.
    virtual bool AcquireSlot(Slot* out) = 0;
    // Copies host pixels into the slot texture (RGBA8, BGRA8 or RGBA16F rows).
    virtual bool UploadCpu(const Slot& slot, const void* pixels, size_t rowPitch, PixelFormat srcFormat) = 0;
    // Announces the slot (texture mode) or sends its pixels (CPU mode). On Windows it first waits for the GPU.
    virtual bool Present(const Slot& slot, const PresentInfo& info) = 0;
    // Gives an acquired slot back without presenting it.
    virtual void Cancel(const Slot& slot) = 0;
#ifndef _WIN32
    // The pictures of the BufferSource cannot be filled any more: the frames go as CPU rows after the next ModeChanged event.
    // Only on the thread that calls PollEvent.
    virtual void StopSharing(const std::string& why) = 0;
#endif
    // Sends host pixels as a CPU frame, on Windows through a slot in texture mode; width and height are the pool size.
    virtual bool PresentPixels(const void* pixels, size_t rowPitch, PixelFormat srcFormat, const PresentInfo& info) = 0;

    virtual bool SendApp(const void* bytes, size_t size) = 0;
    virtual Stats GetStats() = 0;
    virtual uint32_t Width() const = 0;
    virtual uint32_t Height() const = 0;
    virtual float Dpr() const = 0;   // the window's device pixel ratio
    virtual PixelFormat Format() const = 0;
    virtual bool CpuMode() const = 0;
#ifdef _WIN32
    virtual ID3D11Device* Device() = 0;
    virtual ID3D11DeviceContext* Context() = 0;
#endif
    virtual const std::string& AdapterName() const = 0;
    virtual void Log(const std::string& text) = 0;

    // Waits until the GPU has done everything submitted on Context(). False when the device is lost: nothing runs then.
    virtual bool WaitGpuIdle() = 0;
    // Lets go of the pool, here and in the main process. No frame can be acquired afterwards.
    virtual void ReleaseFrames() = 0;
};

// The process's end, in the order the app gives: stop the work, wait for the GPU, let go of the frames, then of the
// graphics context and the surface. Each step logs one line on stderr with its time.

// Starts the limits, once. The surface calls it when it is asked to quit or its connection or parent is lost,
// before its Shutdown event, so that they also cover an app that is busy then. Past a limit the process says which
// step it stands at and ends itself with kExitShutdownLimit.
void BeginShutdown(const ShutdownLimits& limits);
// Runs a step. One that throws is logged, the next ones still run, and a clean exit code becomes kExitDeviceLost.
void ShutdownStep(const char* name, const std::function<void()>& run, uint32_t ShutdownLimits::*limit = &ShutdownLimits::stepMs);
// The last step. On Windows without DLL teardown, on Linux and macOS with exit().
[[noreturn]] void EndProcess(int code);

// Wall clock in microseconds since 1970, the clock every frame stamp uses.
uint64_t WallClockUs();

}  // namespace hvp
