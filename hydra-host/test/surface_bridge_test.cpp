// A picture that the graphics card copies into an IOSurface has the same bytes as one that is read back, in every format
// that Hydra's colour texture can have. Exits with 77 without a usable graphics driver.
#include "surface_bridge.h"

#include <pxr/base/gf/half.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {
int failed = 0;
void Check(bool ok, std::string const &what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failed;
}

std::vector<uint8_t> Rows(IOSurfaceRef s)
{
    const size_t tight = IOSurfaceGetWidth(s) * 4, h = IOSurfaceGetHeight(s);
    std::vector<uint8_t> rows(tight * h);
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr);
    for (size_t y = 0; y < h; ++y)
        std::memcpy(rows.data() + y * tight, static_cast<uint8_t const *>(IOSurfaceGetBaseAddress(s)) + y * IOSurfaceGetBytesPerRow(s), tight);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
    return rows;
}

void Compare(Hgi &hgi, SurfaceBridge &bridge, char const *name, HgiFormat format, int w, int h, void const *pixels, hvp::PixelFormat to, int allowed)
{
    HgiTextureDesc desc;
    desc.debugName = name;
    desc.format = format;
    desc.dimensions = GfVec3i(w, h, 1);
    desc.usage = HgiTextureUsageBitsShaderRead | HgiTextureUsageBitsColorTarget;
    desc.initialData = pixels;
    desc.pixelsByteSize = HgiGetDataSize(format, desc.dimensions);
    HgiTextureHandle texture = hgi.CreateTexture(desc);

    hvp::IOSurfaceSource source;
    hvp::SharedPictures made;
    std::string error;
    std::vector<uint8_t> read;
    int rw = 0, rh = 0;
    BridgeTiming t;
    bool ok = source.Make(1, uint32_t(w), uint32_t(h), to, 2, {}, &made, &error);
    auto *const copied = ok ? static_cast<IOSurfaceRef>(made.buffers[0].surface) : nullptr;
    auto *const uploaded = ok ? static_cast<IOSurfaceRef>(made.buffers[1].surface) : nullptr;
    ok = ok && bridge.Copy(texture, copied, &t) && ViewportBridge::ReadBack(&hgi, texture, &read, &rw, &rh) &&
         SurfaceBridge::Upload(read.data(), uint32_t(rw), uint32_t(rh), uploaded);
    int most = 0;
    size_t wrong = 0;
    if (ok) {
        std::vector<uint8_t> const a = Rows(copied), b = Rows(uploaded);
        for (size_t i = 0; i < a.size(); ++i) {
            most = std::max(most, std::abs(int(a[i]) - int(b[i])));
            wrong += a[i] != b[i];
        }
        ok = most <= allowed && std::any_of(a.begin(), a.end(), [&](uint8_t v) { return v != a[0]; });
    }
    Check(ok, std::string(name) + (to == hvp::PixelFormat::Bgra8 ? " to BGRA, " : " to RGBA, ") + std::to_string(w) + "x" + std::to_string(h) + ": " +
                  std::to_string(wrong) + " bytes differ, by " + std::to_string(most) + " at most");
    hgi.DestroyTexture(&texture);
}
}  // namespace

int main()
{
    HgiUniquePtr hgi = Hgi::CreatePlatformDefaultHgi();
    if (!hgi || !hgi->IsBackendSupported()) {
        std::printf("skipped: Hgi has no driver here\n");
        return 77;
    }
    std::printf("on %s\n", HostPictures().AdapterName().c_str());
    SurfaceBridge bridge(hgi.get());
    Check(bridge.Error().empty(), "the bridge works " + bridge.Error());

    std::mt19937 random(1);
    auto number = [&](float from, float to) { return std::uniform_real_distribution<float>(from, to)(random); };

    // Every half float there is, not a number and the infinities too.
    std::vector<uint16_t> halves(65536);
    for (size_t i = 0; i < halves.size(); ++i) halves[i] = uint16_t(i);
    // The values where the rounding turns, those beside them, special ones, and any.
    std::vector<float> floats;
    for (int i = 0; i < 256; ++i) {
        const float turn = (float(i) + 0.5f) / 255.0f, whole = float(i) / 255.0f;
        for (float v : {turn, whole}) { floats.push_back(v); floats.push_back(std::nextafter(v, 0.0f)); floats.push_back(std::nextafter(v, 2.0f)); }
    }
    using Limits = std::numeric_limits<float>;
    for (float v : {Limits::quiet_NaN(), -Limits::quiet_NaN(), Limits::infinity(), -Limits::infinity(), Limits::max(), Limits::denorm_min(), -0.0f, -1.0f, 1.0f})
        floats.push_back(v);
    while (floats.size() < 129 * 67 * 4) floats.push_back(number(-0.1f, 1.1f));
    std::vector<uint8_t> bytes(131 * 71 * 4);
    for (uint8_t &b : bytes) b = uint8_t(random());

    for (hvp::PixelFormat to : {hvp::PixelFormat::Bgra8, hvp::PixelFormat::Rgba8}) {
        Compare(*hgi, bridge, "UNorm8", HgiFormatUNorm8Vec4, 131, 71, bytes.data(), to, 0);
        Compare(*hgi, bridge, "UNorm8 sRGB", HgiFormatUNorm8Vec4srgb, 131, 71, bytes.data(), to, 0);
        Compare(*hgi, bridge, "Float16", HgiFormatFloat16Vec4, 128, 128, halves.data(), to, 0);
#ifdef __aarch64__
        const int allowed = 0;
#else
        const int allowed = 1;  // the processor multiplies and adds in two steps, the graphics card in one
#endif
        Compare(*hgi, bridge, "Float32", HgiFormatFloat32Vec4, 129, 67, floats.data(), to, allowed);
    }
    Compare(*hgi, bridge, "UNorm8", HgiFormatUNorm8Vec4, 1, 1, "\x01\x02\x03\x04", hvp::PixelFormat::Bgra8, 0);

    // Many copies, each finished when the call returns.
    bool right = true;
    HgiTextureDesc desc;
    desc.format = HgiFormatFloat32Vec4;
    desc.dimensions = GfVec3i(640, 360, 1);
    desc.usage = HgiTextureUsageBitsShaderRead;
    hvp::IOSurfaceSource source;
    hvp::SharedPictures made;
    std::string error;
    right = source.Make(1, 640, 360, hvp::PixelFormat::Bgra8, 1, {}, &made, &error);
    for (int i = 0; right && i < 200; ++i) {
        std::vector<GfVec4f> const flat(640 * 360, GfVec4f(float(i) / 255.0f, 0, 0, 1));
        desc.initialData = flat.data();
        desc.pixelsByteSize = flat.size() * sizeof flat[0];
        HgiTextureHandle texture = hgi->CreateTexture(desc);
        BridgeTiming t;
        auto *const surface = static_cast<IOSurfaceRef>(made.buffers[0].surface);
        right = bridge.Copy(texture, surface, &t);
        std::vector<uint8_t> const rows = Rows(surface);
        for (size_t p = 0; right && p < rows.size(); p += 4) right = rows[p + 2] == i && rows[p] == 0 && rows[p + 3] == 255;
        hgi->DestroyTexture(&texture);
    }
    Check(right, "200 pictures one after the other");
    return failed ? 1 : 0;
}
