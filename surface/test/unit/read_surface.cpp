// An add-on for the tests in place of Electron's import: read(ioSurface) gives the rows, without padding, of the IOSurface in the
// buffer that importSharedTexture takes, and references(ioSurface) the number of references that this process has to it.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <node_api.h>

#include <cstring>

namespace {

IOSurfaceRef Argument(napi_env env, napi_callback_info info)
{
    napi_value value;
    size_t count = 1, size = 0;
    void* bytes = nullptr;
    IOSurfaceRef surface = nullptr;
    if (napi_get_cb_info(env, info, &count, &value, nullptr, nullptr) == napi_ok &&
        napi_get_buffer_info(env, value, &bytes, &size) == napi_ok && size == sizeof surface) std::memcpy(&surface, bytes, size);
    else napi_throw_error(env, nullptr, "no handle");
    return surface;
}

napi_value Read(napi_env env, napi_callback_info info)
{
    IOSurfaceRef s = Argument(env, info);
    if (!s) return nullptr;
    const size_t height = IOSurfaceGetHeight(s), row = IOSurfaceGetWidth(s) * IOSurfaceGetBytesPerElement(s);
    void* to = nullptr;
    napi_value rows = nullptr;
    if (napi_create_buffer(env, row * height, &to, &rows) != napi_ok) return nullptr;
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr);
    const auto* from = static_cast<const char*>(IOSurfaceGetBaseAddress(s));
    for (size_t y = 0; y < height; ++y) std::memcpy(static_cast<char*>(to) + y * row, from + y * IOSurfaceGetBytesPerRow(s), row);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
    return rows;
}

napi_value References(napi_env env, napi_callback_info info)
{
    IOSurfaceRef s = Argument(env, info);
    napi_value count = nullptr;
    if (s) napi_create_int64(env, CFGetRetainCount(s), &count);
    return count;
}

}  // namespace

NAPI_MODULE_INIT()
{
    const napi_property_descriptor functions[] = {
        {"read", nullptr, Read, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
        {"references", nullptr, References, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
    };
    napi_define_properties(env, exports, 2, functions);
    return exports;
}
