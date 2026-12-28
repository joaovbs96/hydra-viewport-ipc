// FullscreenPass puts each value into its pixel, takes new sources and other targets, and makes no Hgi objects
// from draw to draw. Exits with 77 without a usable graphics driver.
#include "fullscreen_pass.h"
#include "gl_context.h"

#include <pxr/imaging/hgi/blitCmds.h>
#include <pxr/imaging/hgi/blitCmdsOps.h>
#include <pxr/imaging/hgi/hgi.h>

#include <cstdio>
#include <optional>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {
constexpr int kWidth = 7, kHeight = 5;
using Pixels = std::vector<GfVec4f>;

HgiTextureHandle MakeTexture(Hgi &hgi, HgiFormat format, Pixels const *pixels)
{
    HgiTextureDesc desc;
    desc.debugName = "test";
    desc.format = format;
    desc.dimensions = GfVec3i(kWidth, kHeight, 1);
    desc.usage = HgiTextureUsageBitsShaderRead | HgiTextureUsageBitsColorTarget;
    if (pixels) {
        desc.initialData = pixels->data();
        desc.pixelsByteSize = pixels->size() * sizeof(GfVec4f);
    }
    return hgi.CreateTexture(desc);
}

template <class Pixel>
std::vector<Pixel> Read(Hgi &hgi, HgiTextureHandle const &texture)
{
    std::vector<Pixel> pixels(size_t(kWidth) * kHeight);
    HgiTextureGpuToCpuOp copy;
    copy.gpuSourceTexture = texture;
    copy.cpuDestinationBuffer = pixels.data();
    copy.destinationBufferByteSize = pixels.size() * sizeof(Pixel);
    HgiBlitCmdsUniquePtr commands = hgi.CreateBlitCmds();
    commands->CopyTextureGpuToCpu(copy);
    hgi.SubmitCmds(commands.get(), HgiSubmitWaitTypeWaitUntilCompleted);
    return pixels;
}

// Every Hgi object takes the next number of its Hgi: how many `work` made.
template <class Work>
uint64_t ObjectsMade(Hgi &hgi, Work const &work)
{
    auto next = [&] {
        HgiSamplerHandle probe = hgi.CreateSampler(HgiSamplerDesc());
        const uint64_t id = probe.GetId();
        hgi.DestroySampler(&probe);
        return id;
    };
    const uint64_t before = next();
    work();
    return next() - before - 1;
}

int failed = 0;
void Check(bool ok, char const *what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failed;
}
}  // namespace

int main()
{
    std::optional<HiddenGlContext> gl;
    try {
        gl.emplace();
    } catch (GlContextError const &e) {
        std::printf("skipped: %s\n", e.what());
        return 77;
    }
    gl->MakeCurrent();
    HgiUniquePtr hgi = Hgi::CreatePlatformDefaultHgi();
    if (!hgi || !hgi->IsBackendSupported()) {
        std::printf("skipped: Hgi has no driver here\n");
        return 77;
    }

    Pixels first, second, other;
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x) {
            first.emplace_back(x, y, 0.25f, 1.0f);
            second.emplace_back(0.5f, 0.0f, x * y, 0.0f);
            other.emplace_back(-x, 2.0f, y, 0.0f);
        }
    auto expected = [&](Pixels const &added, float scale) {
        Pixels sum;
        for (size_t i = 0; i < first.size(); ++i) sum.push_back(first[i] * scale + added[i]);
        return sum;
    };

    HgiShaderFunctionDesc fragment;
    fragment.debugName = "sum";
    HgiShaderFunctionAddTexture(&fragment, "first", 0);
    HgiShaderFunctionAddTexture(&fragment, "second", 1);
    HgiShaderFunctionAddConstantParam(&fragment, "size", "vec2");
    HgiShaderFunctionAddConstantParam(&fragment, "scale", "float");
    fragment.shaderCode = R"(
void main(void) {
    ivec2 p = ivec2(uvOut * size);
    hd_FragColor = HgiTexelFetch_first(p) * scale + HgiTexelFetch_second(p);
}
)";
    struct Constants { float size[2], scale, pad; } constants{{float(kWidth), float(kHeight)}, 2.0f, 0.0f};
    HgiTextureHandle a = MakeTexture(*hgi, HgiFormatFloat32Vec4, &first), b = MakeTexture(*hgi, HgiFormatFloat32Vec4, &second),
                     c = MakeTexture(*hgi, HgiFormatFloat32Vec4, &other), target = MakeTexture(*hgi, HgiFormatFloat32Vec4, nullptr),
                     halfTarget = MakeTexture(*hgi, HgiFormatFloat16Vec4, nullptr);
    {
        FullscreenPass pass(hgi.get(), fragment, uint32_t(sizeof(constants)));
        pass.Draw({a, b}, target, &constants);
        Check(Read<GfVec4f>(*hgi, target) == expected(second, 2.0f), "every value lands in its pixel");
        const uint64_t made = ObjectsMade(*hgi, [&] { for (int i = 0; i < 20; ++i) pass.Draw({a, b}, target, &constants); });
        std::printf("     20 draws made %llu Hgi objects\n", static_cast<unsigned long long>(made));
        Check(made == 0, "draws make no Hgi objects");
        constants.scale = 3.0f;
        pass.Draw({a, c}, target, &constants);
        Check(Read<GfVec4f>(*hgi, target) == expected(other, 3.0f), "a new source and new constants are used");
        pass.Draw({a, c}, halfTarget, &constants);
        Pixels sum;
        for (GfVec4h const &pixel : Read<GfVec4h>(*hgi, halfTarget)) sum.emplace_back(pixel);
        Check(sum == expected(other, 3.0f), "a target of another format is drawn");
        pass.Draw({a, b}, target, &constants);
        Check(Read<GfVec4f>(*hgi, target) == expected(second, 3.0f), "and the first target again");
    }
    for (HgiTextureHandle *texture : {&a, &b, &c, &target, &halfTarget}) hgi->DestroyTexture(texture);
    return failed ? 1 : 0;
}
