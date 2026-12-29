// Viewport surface producer library: the parts every platform shares. See protocol.h for the wire format.
#include "producer_common.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <new>

namespace hvp {

// The whole text must be the number: a wrong one must not pass as 0, which is no limit.
template <typename T>
static bool ReadNumber(const std::string& text, T* out, int base)
{
    const char* end = text.data() + text.size();
    const std::from_chars_result r = std::from_chars(text.data(), end, *out, base);
    return r.ec == std::errc() && r.ptr == end;
}

bool ParseCommandLine(int argc, char** argv, Options* out, std::string* error)
{
    ShutdownLimits& limits = out->shutdownLimits;
    bool pipe = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i], v = i + 1 < argc ? argv[i + 1] : "";
        const char* needs = nullptr;  // what the option takes, when `v` is something else
        const auto number = [&](auto* n, int base) { if (!ReadNumber(v, n, base)) needs = "a number"; };
        if (a == "--hvp-pipe") { out->pipeName = v; pipe = true; if (v.empty()) needs = "a name"; }
        else if (a == "--hvp-luid") number(&out->adapterLuid, 16);
        else if (a == "--hvp-vendor") number(&out->vendorId, 10);
        else if (a == "--hvp-device") number(&out->deviceId, 10);
        else if (a == "--hvp-pool") { number(&out->poolSize, 10); out->poolSize = std::clamp(out->poolSize, 2u, 16u); }
        else if (a == "--hvp-answer-limit") number(&limits.answerMs, 10);
        else if (a == "--hvp-renderer-limit") number(&limits.rendererMs, 10);
        else if (a == "--hvp-step-limit") number(&limits.stepMs, 10);
        else if (a == "--hvp-exit-limit") number(&limits.exitMs, 10);
        else if (a == "--hvp-format") {
            if (v == "bgra8") out->format = PixelFormat::Bgra8;
            else if (v == "rgba8") out->format = PixelFormat::Rgba8;
            else if (v == "rgba16f") out->format = PixelFormat::Rgba16F;
            else needs = "bgra8, rgba8 or rgba16f";
        } else if (a == "--hvp-colorspace") {
            if (v == "srgb") out->colorSpace = ColorSpace::Srgb;
            else if (v == "linear") out->colorSpace = ColorSpace::LinearSrgb;
            else if (v == "p3") out->colorSpace = ColorSpace::DisplayP3;
            else needs = "srgb, linear or p3";
        } else if (a == "--hvp-alpha") {
            if (v == "premultiplied") out->alphaAsked = Alpha::Premultiplied;
            else if (v == "straight") out->alphaAsked = Alpha::Straight;
            else needs = "premultiplied or straight";
        }
        if (needs) {
            if (error) *error = a + " needs " + needs + (v.empty() ? "" : ", not " + v);
            return false;
        }
    }
    if (!pipe && error) *error = "--hvp-pipe <name> is required";
    return pipe;
}

std::unique_ptr<Surface> Surface::Create(const Options& opt, std::string* error)
{
    std::string e;
    auto s = detail::MakeSurface(opt);
    detail::LimitConnect(opt.shutdownLimits.answerMs);
    const bool connected = s->Init(&e);
    detail::LimitConnect(0);
    if (!connected) { if (error) *error = e; return nullptr; }
    return s;
}

namespace detail {

using namespace proto;

// Input beyond that many waiting events is dropped. Everything else must arrive, a quit request above all.
constexpr size_t kMaxQueuedInput = 8192;

constexpr uint32_t kMaxSide = 16384;  // of a Direct3D 11 texture
constexpr uint32_t kMaxMessage = 256u << 20;  // bytes: a longer one means that the stream is out of step

std::string JsonEscape(const std::string& s)
{
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
        else o += c;
    }
    return o;
}

const char* FormatName(PixelFormat f, bool cpu)
{
    if (f == PixelFormat::Rgba16F) return cpu ? "rgba16f" : "rgbaf16";
    if (f == PixelFormat::Rgba8) return cpu ? "rgba8" : "rgba";
    return cpu ? "bgra8" : "bgra";
}
const char* ColorSpaceName(ColorSpace c)
{
    return c == ColorSpace::LinearSrgb ? "linear" : c == ColorSpace::DisplayP3 ? "p3" : "srgb";
}
const char* AlphaName(Alpha a) { return a == Alpha::Straight ? "straight" : "premultiplied"; }
size_t BytesPerPixel(PixelFormat f) { return f == PixelFormat::Rgba16F ? 8 : 4; }

void SwapRedAndBlue(const void* src, size_t srcPitch, uint8_t* dst, size_t dstPitch, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; ++y) {
        const auto* s = static_cast<const uint8_t*>(src) + y * srcPitch;
        uint8_t* d = dst + y * dstPitch;
        for (uint32_t x = 0; x < w; ++x) { d[4 * x] = s[4 * x + 2]; d[4 * x + 1] = s[4 * x + 1]; d[4 * x + 2] = s[4 * x]; d[4 * x + 3] = s[4 * x + 3]; }
    }
}

// Apps divide by the pixel ratio: 1 for a value that no screen has.
static float ValidDpr(float dpr) { return dpr >= 0.1f && dpr <= 100.0f ? dpr : 1.0f; }

bool ParseWelcome(const std::vector<uint8_t>& body, Welcome* w, uint32_t* caps, std::string* err)
{
    if (body.size() < sizeof(Welcome)) { *err = "no welcome from main"; return false; }
    std::memcpy(w, body.data(), sizeof *w);
    w->dpr = ValidDpr(w->dpr);
    if (w->version < kMinProtocolVersion || w->version > kProtocolVersion) {
        *err = "protocol version " + std::to_string(w->version) + " not supported (producer " +
               std::to_string(kMinProtocolVersion) + " to " + std::to_string(kProtocolVersion) + ")";
        return false;
    }
    *caps = kCapTexture | kCapCpu;
    if (w->version >= 2 && body.size() >= sizeof(Welcome) + 4) std::memcpy(caps, body.data() + sizeof(Welcome), 4);
    return true;
}

bool ParseImportTarget(const std::vector<uint8_t>& welcome, ImportTarget* target)
{
    size_t at = sizeof(Welcome) + 4;
    const auto read = [&](void* to, size_t n) {
        if (welcome.size() < at || welcome.size() - at < n) return false;
        if (n) std::memcpy(to, welcome.data() + at, n);
        at += n;
        return true;
    };
    uint16_t n = 0;
    const auto text = [&](std::string* to, uint32_t most) {
        if (!read(&n, 2) || n > most) return false;
        to->resize(n);
        return read(to->data(), n);
    };
    if (!text(&target->path, kMaxPath) || !text(&target->node, kMaxNode) || !read(&n, 2) || n > kMaxFormats) return false;
    target->formats.resize(n);
    for (auto& [fourcc, modifier] : target->formats) if (!read(&fourcc, 4) || !read(&modifier, 8)) return false;
    return true;
}

// ------------------------------------------------------------------- events
bool SurfaceCommon::PollEvent(Event* out, uint32_t timeoutMs)
{
    SweepRetired();
    Event ev;
    {
        std::unique_lock<std::mutex> lk(m_);
        if (!cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return !queue_.empty(); })) return false;
        ev = std::move(queue_.front());
        queue_.pop_front();
        // Only the newest resize matters.
        while (ev.type == EventType::Resize && !queue_.empty() && queue_.front().type == EventType::Resize) {
            ev = std::move(queue_.front());
            queue_.pop_front();
        }
    }
    if (ev.type == EventType::Resize) {
        dpr_ = ev.dpr;
        const bool cpu = cpuMode_;
        if (ev.width != w_ || ev.height != h_) SetSize(ev.width, ev.height);
        if (cpuMode_ != cpu) SendMode();
    } else if (ev.type == EventType::ModeChanged) {
        if (!SupportsTextures()) ev.cpuMode = true;
        if (ev.cpuMode != cpuMode_) {
            cpuMode_ = ev.cpuMode;
            if (!cpuMode_) cpuWhy_.clear();
            // The main process has no textures to show then: the frames keep going as CPU rows.
            if (!SetSize(w_, h_) && !cpuMode_) cpuMode_ = true;
            ev.cpuMode = cpuMode_;
        }
        SendMode();
    }
    *out = std::move(ev);
    return true;
}

bool SurfaceCommon::SetSize(uint32_t w, uint32_t h)
{
    if (w > kMaxSide || h > kMaxSide) return false;
    try { return BuildPool(w, h); } catch (std::bad_alloc const&) { return false; }
}

bool SurfaceCommon::SendApp(const void* bytes, size_t size)
{
    Header h{uint32_t(size), kApp, 0};
    std::lock_guard<std::mutex> lk(ch_->writeMutex);
    return ch_->WriteAll(&h, sizeof h) && (size == 0 || ch_->WriteAll(bytes, size));
}

void SurfaceCommon::Log(const std::string& t)
{
    SendJson(kLog, "{\"text\":\"" + JsonEscape(t) + "\"}");
}

Stats SurfaceCommon::GetStats()
{
    Stats s;
    s.presented = presented_;
    s.acquireMisses = misses_;
    s.bytesSent = bytesSent_;
    s.gen = gen_;
    s.cpuMode = cpuMode_;
    s.processCpuMs = ProcessCpuMs();
    s.gpuWaitMsMean = s.presented ? double(gpuWaitUs_) / double(s.presented) / 1000.0 : 0;
    return s;
}

// --------------------------------------------------------------------- wire
std::string SurfaceCommon::FrameJson(const PresentInfo& info, const std::string& slotPart, uint32_t w, uint32_t h)
{
    char head[256];
    std::snprintf(head, sizeof head, "{%s\"seq\":%llu,\"w\":%u,\"h\":%u,\"bottomUp\":%s,\"cs\":\"%s\",\"tUs\":%llu,\"meta\":\"",
                  slotPart.c_str(), static_cast<unsigned long long>(info.frame), w, h, info.bottomUp ? "true" : "false",
                  ColorSpaceName(opt_.colorSpace), static_cast<unsigned long long>(WallClockUs()));
    return std::string(head) + JsonEscape(info.metadata) + "\"}";
}

void SurfaceCommon::SendMode()
{
    const std::string why = cpuMode_ && !cpuWhy_.empty() ? ",\"why\":\"" + JsonEscape(cpuWhy_) + "\"" : "";
    SendJson(kMode, std::string("{\"mode\":\"") + (cpuMode_ ? "cpu" : "texture") + "\",\"gen\":" + std::to_string(gen_) + why + "}");
}

bool SurfaceCommon::SendFrame(uint16_t type, const std::string& json, const void* tail, size_t tailSize)
{
    const uint32_t jl = uint32_t(json.size());
    Header h{uint32_t(4 + json.size() + tailSize), type, 0};
    std::lock_guard<std::mutex> lk(ch_->writeMutex);
    bytesSent_ += sizeof h + h.length;
    return ch_->WriteAll(&h, sizeof h) && ch_->WriteAll(&jl, 4) && ch_->WriteAll(json.data(), json.size()) &&
           (tailSize == 0 || ch_->WriteAll(tail, tailSize));
}

bool SurfaceCommon::SendCpuFrame(const PresentInfo& info, PixelFormat f, uint32_t w, uint32_t h, const void* px, size_t pitch)
{
    const std::string json = FrameJson(info, std::string("\"fmt\":\"") + FormatName(f, true) + "\",\"alpha\":\"" + AlphaName(opt_.alpha) + "\",", w, h);
    const size_t tight = size_t(w) * BytesPerPixel(f);
    const uint32_t jl = uint32_t(json.size());
    Header head{uint32_t(4 + json.size() + tight * h), kCpuFrame, 0};
    std::lock_guard<std::mutex> lk(ch_->writeMutex);
    bytesSent_ += sizeof head + head.length;
    if (!ch_->WriteAll(&head, sizeof head) || !ch_->WriteAll(&jl, 4) || !ch_->WriteAll(json.data(), json.size())) return false;
    if (pitch == tight) { if (!ch_->WriteAll(px, tight * h)) return false; }
    else for (uint32_t y = 0; y < h; ++y)
        if (!ch_->WriteAll(static_cast<const uint8_t*>(px) + y * pitch, tight)) return false;
    presented_++;
    return true;
}

bool SurfaceCommon::ReadMessage(Header* h, std::vector<uint8_t>* body)
{
    if (!ch_->ReadExact(h, sizeof *h) || h->length > kMaxMessage) return false;
    body->resize(h->length);
    return h->length == 0 || ch_->ReadExact(body->data(), h->length);
}

void SurfaceCommon::SetWindow(const Welcome& w)
{
    dpr_ = w.dpr;
    if (w.visible) return;  // as an app takes it to be without an event
    Event e;
    e.type = EventType::Visibility;
    e.visible = false;
    Push(std::move(e));
}

void SurfaceCommon::Push(Event&& e)
{
    std::lock_guard<std::mutex> lk(m_);
    if (e.type == EventType::Input && e.inputKind == InputKind::PointerMove && !queue_.empty() &&
        queue_.back().type == EventType::Input && queue_.back().inputKind == InputKind::PointerMove) {
        queue_.back() = std::move(e);  // coalesce moves
    } else if (e.type != EventType::Input || queue_.size() < kMaxQueuedInput) queue_.push_back(std::move(e));
    cv_.notify_one();
}

// Reads and handles one message. False when none follows.
bool SurfaceCommon::HandleMessage()
{
    Header h;
    std::vector<uint8_t> b;
    if (!ReadMessage(&h, &b)) { RequestShutdown("pipe closed"); return false; }
    Event e;
    switch (h.type) {
    case kRelease:
        if (b.size() >= sizeof(Release)) { Release r; std::memcpy(&r, b.data(), sizeof r); SetFree(r.gen, int(r.slot)); }
        break;
    case kInput:
        if (b.size() >= sizeof(InputMsg)) {
            InputMsg m; std::memcpy(&m, b.data(), sizeof m);
            if (!std::isfinite(m.x + m.y + m.dx + m.dy)) break;
            e.type = EventType::Input; e.inputKind = InputKind(m.kind); e.button = m.button; e.mods = m.mods;
            e.buttons = m.buttons; e.x = m.x; e.y = m.y; e.dx = m.dx; e.dy = m.dy;
            std::memcpy(e.key, m.key, sizeof e.key); e.key[sizeof e.key - 1] = 0;
            Push(std::move(e));
        }
        break;
    case kResize:
        if (b.size() >= sizeof(ResizeMsg)) {
            ResizeMsg m; std::memcpy(&m, b.data(), sizeof m);
            e.type = EventType::Resize; e.width = std::max(1u, m.width); e.height = std::max(1u, m.height); e.dpr = ValidDpr(m.dpr);
            Push(std::move(e));
        }
        break;
    case kVisibility:
        if (!b.empty()) { e.type = EventType::Visibility; e.visible = b[0] != 0; Push(std::move(e)); }
        break;
    case kReady:
        e.type = EventType::Ready; Push(std::move(e));
        break;
    case kAppIn:
        e.type = EventType::App; e.app = std::move(b); Push(std::move(e));
        break;
    case kSetMode:
        if (!b.empty()) {
            e.type = EventType::ModeChanged;
            e.cpuMode = b[0] == 1;
            e.reason.assign(b.begin() + 1, b.begin() + 1 + std::min<size_t>(b.size() - 1, kMaxReason));
            for (char& c : e.reason) if (static_cast<unsigned char>(c) < 0x20) c = ' ';
            Push(std::move(e));
        }
        break;
    case kStatsReq: {
        const Stats s = GetStats();  // counters are atomics; safe from the reader thread
        char j[320];
        std::snprintf(j, sizeof j,
                      "{\"presented\":%llu,\"misses\":%llu,\"bytes\":%llu,\"gen\":%u,\"cpuMs\":%.1f,\"gpuWaitMs\":%.3f,\"cpu\":%s}",
                      static_cast<unsigned long long>(s.presented), static_cast<unsigned long long>(s.acquireMisses),
                      static_cast<unsigned long long>(s.bytesSent), s.gen, s.processCpuMs, s.gpuWaitMsMean, s.cpuMode ? "true" : "false");
        SendJson(kStats, j);
        break;
    }
    case kQuit:
        RequestShutdown("quit requested", kExitQuit);
        return false;
    default: break;
    }
    return true;
}

void SurfaceCommon::ReaderLoop()
{
    // Out of memory, say. An exception that leaves the thread would end the process without its shutdown.
    try { while (HandleMessage()) {} } catch (std::exception const& e) { RequestShutdown(e.what()); }
}

// The first cause counts: a main process that has asked for the end may be gone before the app takes up the event.
void SurfaceCommon::RequestShutdown(const char* why, int exitCode)
{
    if (stopping_) return;
    BeginShutdown(opt_.shutdownLimits);
    Event e;
    e.type = EventType::Shutdown;
    e.reason = why;
    e.exitCode = exitCode;
    std::lock_guard<std::mutex> lk(m_);
    if (shutdownQueued_) return;
    queue_.push_back(std::move(e));
    shutdownQueued_ = true;
    cv_.notify_one();
}

}  // namespace detail
}  // namespace hvp
