// Linux: which dma-bufs a graphics card can read, from its EGL driver. Electron does not tell what it can import itself, but it
// draws with the same driver. The library is loaded only here, so the add-on also loads on a computer without it, and the
// declarations are its own, so that it needs no headers to build.
#include <dlfcn.h>

#include <algorithm>
#include <cstring>

#include "share.h"

namespace hvp::share {
namespace {

// EGL 1.5 with EGL_EXT_platform_device, EGL_EXT_device_drm_render_node and EGL_EXT_image_dma_buf_import_modifiers.
using Display = void*;
using Device = void*;
using Boolean = unsigned int;
constexpr int kExtensions = 0x3055, kRenderNodeFile = 0x3377;
constexpr unsigned kPlatformDevice = 0x313F;
constexpr int kMaxDevices = 32;

constexpr uint32_t Fourcc(const char (&s)[5]) { return uint32_t(s[0]) | uint32_t(s[1]) << 8 | uint32_t(s[2]) << 16 | uint32_t(s[3]) << 24; }
// In memory: bgra, rgba and rgbaf16.
constexpr uint32_t kFormats[] = {Fourcc("AR24"), Fourcc("AB24"), Fourcc("AB4H")};

struct Egl {
    void* library = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    template <class F>
    bool Load(F** function, const char* name)
    {
        using Get = void* (*)(const char*);
        const auto get = library ? reinterpret_cast<Get>(dlsym(library, "eglGetProcAddress")) : nullptr;
        void* p = library ? dlsym(library, name) : nullptr;
        if (!p && get) p = get(name);
        *function = reinterpret_cast<F*>(p);
        return p != nullptr;
    }
};

}  // namespace

std::vector<ImportFormat> ImportFormats(const std::string& node, std::string* error)
{
    Egl egl;
    const char* (*queryString)(Display, int);
    Boolean (*initialize)(Display, int*, int*);
    Boolean (*terminate)(Display);
    Boolean (*queryDevices)(int, Device*, int*);
    const char* (*queryDeviceString)(Device, int);
    Display (*getPlatformDisplay)(unsigned, void*, const int*);
    Boolean (*queryModifiers)(Display, int, int, uint64_t*, Boolean*, int*);
    if (!egl.Load(&queryString, "eglQueryString") || !egl.Load(&initialize, "eglInitialize") || !egl.Load(&terminate, "eglTerminate") ||
        !egl.Load(&queryDevices, "eglQueryDevicesEXT") || !egl.Load(&queryDeviceString, "eglQueryDeviceStringEXT") ||
        !egl.Load(&getPlatformDisplay, "eglGetPlatformDisplayEXT") || !egl.Load(&queryModifiers, "eglQueryDmaBufModifiersEXT")) {
        *error = "the EGL library is missing or too old";
        return {};
    }
    Device devices[kMaxDevices];
    int count = 0;
    if (!queryDevices(kMaxDevices, devices, &count)) count = 0;
    const auto isOurs = [&](Device device) {
        const char* extensions = queryDeviceString(device, kExtensions);
        if (!extensions || !std::strstr(extensions, "EGL_EXT_device_drm_render_node")) return false;
        const char* file = queryDeviceString(device, kRenderNodeFile);
        return file && node == file;
    };
    Device* const device = std::find_if(devices, devices + count, isOurs);
    if (device == devices + count) { *error = "EGL does not know the graphics card " + node; return {}; }
    const Display display = getPlatformDisplay(kPlatformDevice, *device, nullptr);
    if (!display || !initialize(display, nullptr, nullptr)) { *error = "EGL does not start on " + node; return {}; }

    std::vector<ImportFormat> formats;
    const char* extensions = queryString(display, kExtensions);
    if (extensions && std::strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers")) {
        for (const uint32_t fourcc : kFormats) {
            int most = 0, n = 0;
            if (!queryModifiers(display, int(fourcc), 0, nullptr, nullptr, &most) || most <= 0) continue;
            std::vector<uint64_t> modifiers(static_cast<size_t>(most));
            std::vector<Boolean> external(modifiers.size());  // only for textures that Electron does not use
            if (!queryModifiers(display, int(fourcc), most, modifiers.data(), external.data(), &n)) continue;
            for (int i = 0; i < std::min(n, most); ++i)
                if (!external[size_t(i)]) formats.push_back({fourcc, modifiers[size_t(i)]});
        }
    }
    terminate(display);
    if (formats.empty()) *error = "the driver of " + node + " can read no dma-buf";
    return formats;
}

}  // namespace hvp::share
