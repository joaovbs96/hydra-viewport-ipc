#include "hydra_viewport_iosurface.h"

#include <CoreFoundation/CoreFoundation.h>

namespace hvp {

static IOSurfaceRef MakePicture(uint32_t w, uint32_t h, uint32_t fourcc)
{
    const int64_t values[] = {w, h, 4, int64_t(IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, size_t(w) * 4)), fourcc};
    const void* keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfaceBytesPerRow, kIOSurfacePixelFormat};
    const void* numbers[5];
    for (int i = 0; i < 5; ++i) numbers[i] = CFNumberCreate(nullptr, kCFNumberSInt64Type, &values[i]);
    CFDictionaryRef d = CFDictionaryCreate(nullptr, keys, numbers, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(d);
    for (const void* n : numbers) CFRelease(n);
    return s;
}

IOSurfaceSource::~IOSurfaceSource() { while (!pools_.empty()) IOSurfaceSource::Drop(pools_.begin()->first); }

bool IOSurfaceSource::Make(uint32_t gen, uint32_t width, uint32_t height, PixelFormat format, uint32_t count,
                           const std::vector<ImportFormat>&, SharedPictures* out, std::string* error)
{
    if (format == PixelFormat::Rgba16F) { *error = "no shared pictures of half floats"; return false; }
    out->fourcc = format == PixelFormat::Bgra8 ? 'BGRA' : 'RGBA';
    auto& pool = pools_[gen];
    for (uint32_t i = 0; i < count; ++i) {
        IOSurfaceRef s = MakePicture(width, height, out->fourcc);
        if (!s) { IOSurfaceSource::Drop(gen); *error = "no IOSurface of this size"; return false; }
        pool.push_back(s);
        SharedBuffer b;
        b.surface = s;
        b.stride = uint32_t(IOSurfaceGetBytesPerRow(s));
        out->buffers.push_back(b);
    }
    return true;
}

void IOSurfaceSource::Drop(uint32_t gen)
{
    const auto pool = pools_.find(gen);
    if (pool == pools_.end()) return;
    for (IOSurfaceRef s : pool->second) CFRelease(s);
    pools_.erase(pool);
}

IOSurfaceRef IOSurfaceSource::Picture(const Slot& slot) const
{
    const auto pool = pools_.find(slot.gen);
    if (slot.pixels || pool == pools_.end() || slot.index < 0 || size_t(slot.index) >= pool->second.size()) return nullptr;
    return pool->second[size_t(slot.index)];
}

}  // namespace hvp
