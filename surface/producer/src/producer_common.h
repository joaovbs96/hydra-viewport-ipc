// The platform-independent half of the producer: the event queue that the reader thread fills, the wire format and the
// main process's messages. The platform files own the pool slots, the connection and the process handling.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "hydra_viewport_producer.h"
#include "protocol.h"

namespace hvp::detail {

std::string JsonEscape(const std::string& s);
const char* FormatName(PixelFormat f, bool cpu);
const char* ColorSpaceName(ColorSpace c);
const char* AlphaName(Alpha a);
size_t BytesPerPixel(PixelFormat f);
// Copies a picture from RGBA8 to BGRA8, or back.
void SwapRedAndBlue(const void* src, size_t srcPitch, uint8_t* dst, size_t dstPitch, uint32_t w, uint32_t h);

// Reads the Welcome: a version from kMinProtocolVersion to kProtocolVersion, and the caps that the main process accepts
// (textures and CPU frames for a version 1 Welcome, which has none). False and `err` set otherwise.
bool ParseWelcome(const std::vector<uint8_t>& body, proto::Welcome* w, uint32_t* caps, std::string* err);

// What a main process with kCapDmabuf can import, from the end of its Welcome.
struct ImportTarget {
    std::string path;  // of its socket for descriptors, or empty
    std::string node;  // the render node of its graphics card, or empty
    std::vector<std::pair<uint32_t, uint64_t>> formats;  // DRM format and modifier
};
// False: the end is cut short or too long.
bool ParseImportTarget(const std::vector<uint8_t>& welcome, ImportTarget* target);

// Limits the time until the connection stands: nothing notices before that the parent is gone. 0: it stands.
void LimitConnect(uint32_t limitMs);

// Ends the process at once, without static destructors.
[[noreturn]] void ExitNow(int code);

// The CPU time that this process has used, all threads together.
double ProcessCpuMs();

// The byte stream to the main process: a named pipe on Windows, a Unix domain socket elsewhere.
class Channel {
public:
    virtual ~Channel() = default;
    virtual bool ReadExact(void* dst, size_t n) = 0;
    virtual bool WriteAll(const void* src, size_t n) = 0;
    std::mutex writeMutex;
};

class SurfaceCommon : public Surface {
public:
    // Connects, handshakes, builds the first pool and starts the threads. False and `err` set on failure.
    virtual bool Init(std::string* err) = 0;
    bool PollEvent(Event* out, uint32_t timeoutMs) override;
    void Cancel(const Slot& s) override { SetFree(s.gen, s.index); }
    bool SendApp(const void* bytes, size_t size) override;
    Stats GetStats() override;
    uint32_t Width() const override { return w_; }
    uint32_t Height() const override { return h_; }
    float Dpr() const override { return dpr_; }
    PixelFormat Format() const override { return opt_.format; }
    bool CpuMode() const override { return cpuMode_; }
    const std::string& AdapterName() const override { return adapterName_; }
    void Log(const std::string& t) override;

protected:
    explicit SurfaceCommon(const Options& o) : opt_(o) {}

    // Platform hooks.
    virtual bool BuildPool(uint32_t w, uint32_t h) = 0;
    virtual void SweepRetired() = 0;
    virtual void SetFree(uint32_t gen, int slot) = 0;
    virtual bool SupportsTextures() const = 0;  // false: frames always go as CPU rows

    // Builds the pool for this frame size. False: the size is too large or there is no memory, and the old pool stays.
    // Changes to CPU mode when the pictures cannot be shared.
    bool SetSize(uint32_t w, uint32_t h);
    // slotPart, then seq (PresentInfo::frame), w, h, bottomUp, cs (colour space), tUs (WallClockUs), meta (a string).
    std::string FrameJson(const PresentInfo& info, const std::string& slotPart, uint32_t w, uint32_t h);
    // Tells the main process how the frames come now.
    void SendMode();
    bool SendJson(uint16_t type, const std::string& json) { return SendFrame(type, json, nullptr, 0); }
    bool SendFrame(uint16_t type, const std::string& json, const void* tail, size_t tailSize);
    bool SendCpuFrame(const PresentInfo& info, PixelFormat f, uint32_t w, uint32_t h, const void* px, size_t pitch);
    bool ReadMessage(proto::Header* h, std::vector<uint8_t>* body);
    // Takes the window's pixel ratio, and queues an event if it is hidden. Before the reader starts.
    void SetWindow(const proto::Welcome& w);
    void Push(Event&& e);
    bool HandleMessage();
    void ReaderLoop();
    void RequestShutdown(const char* why, int exitCode = kExitConnectionLost);

    Options opt_;
    Channel* ch_ = nullptr;  // set by the platform class to its connection
    std::atomic<bool> stopping_{false};
    std::string adapterName_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Event> queue_;
    bool shutdownQueued_ = false;
    std::atomic<uint32_t> gen_{0};  // GetStats reads it on the reader's thread
    uint32_t w_ = 0, h_ = 0, nextSlot_ = 0;
    std::atomic<bool> cpuMode_{false};
    std::string cpuWhy_;  // why the frames go as CPU rows, when the main process did not ask for that
    float dpr_ = 1.0f;
    std::atomic<uint64_t> presented_{0}, misses_{0}, bytesSent_{0}, gpuWaitUs_{0};
};

// The platform's surface, before its Init.
std::unique_ptr<SurfaceCommon> MakeSurface(const Options& opt);

}  // namespace hvp::detail
