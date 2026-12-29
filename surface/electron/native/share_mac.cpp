// macOS: IOSurfaces, by the Mach port of the producer library.
#include <CoreFoundation/CoreFoundation.h>

#include "../../producer/src/surface_port.h"
#include "share.h"

namespace hvp::share {
namespace {

// The producer sends the pictures before it announces them, so this passes only when they do not come at all.
constexpr uint32_t kTakeMs = 100;

const char* FormatName(OSType format)
{
    switch (format) {
    case 'BGRA': return "bgra";
    case 'RGBA': return "rgba";
    case 'RGhA': return "rgbaf16";
    default: return "";
    }
}

class Surface final : public Picture {
public:
    explicit Surface(IOSurfaceRef surface) : surface_(surface) {}
    ~Surface() override { CFRelease(surface_); }

    // width, height, format, and what Electron's importSharedTexture takes as `handle.ioSurface`: the bytes of the IOSurfaceRef.
    bool Describe(napi_env env, napi_value object) const override
    {
        napi_value width, height, format, bytes;
        return napi_create_uint32(env, uint32_t(IOSurfaceGetWidth(surface_)), &width) == napi_ok &&
               napi_create_uint32(env, uint32_t(IOSurfaceGetHeight(surface_)), &height) == napi_ok &&
               napi_create_string_utf8(env, FormatName(IOSurfaceGetPixelFormat(surface_)), NAPI_AUTO_LENGTH, &format) == napi_ok &&
               napi_create_buffer_copy(env, sizeof surface_, &surface_, nullptr, &bytes) == napi_ok &&
               napi_set_named_property(env, object, "width", width) == napi_ok &&
               napi_set_named_property(env, object, "height", height) == napi_ok &&
               napi_set_named_property(env, object, "format", format) == napi_ok &&
               napi_set_named_property(env, object, "ioSurface", bytes) == napi_ok;
    }

private:
    IOSurfaceRef surface_;
};

class PortChannel final : public Channel {
public:
    void WithChild(const std::function<void()>& spawn) override { port_.Start([&] { spawn(); return true; }); }

    bool Take(int from, uint32_t gen, uint32_t count, std::vector<std::unique_ptr<Picture>>* pictures, std::string* error) override
    {
        std::vector<IOSurfaceRef> surfaces;
        if (!port_.Take(from, gen, count, kTakeMs, &surfaces, error)) return false;
        for (IOSurfaceRef surface : surfaces) pictures->push_back(std::make_unique<Surface>(surface));
        return true;
    }

    // A picture is finished when its frame comes.
    std::unique_ptr<Fence> TakeFence(int, uint32_t, uint64_t, std::string* error) override
    {
        *error = "no fences on macOS";
        return nullptr;
    }

private:
    SurfacePort port_;
};

}  // namespace

std::unique_ptr<Channel> Channel::Make(const std::string&, std::string*) { return std::make_unique<PortChannel>(); }

std::vector<ImportFormat> ImportFormats(const std::string&, std::string* error)
{
    *error = "no dma-bufs on macOS";
    return {};
}

}  // namespace hvp::share
