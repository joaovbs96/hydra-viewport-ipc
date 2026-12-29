#include "surface_bridge.h"

#include <pxr/imaging/hgi/tokens.h>
#include <pxr/imaging/hgiMetal/hgi.h>
#include <pxr/imaging/hgiMetal/texture.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {
// The rounding of ReadBack. Not a number gives 0, as there.
NSString *const kShader = @R"(
#include <metal_stdlib>
using namespace metal;
kernel void Convert(texture2d<float, access::read> from [[texture(0)]], texture2d<float, access::write> to [[texture(1)]],
                    uint2 p [[thread_position_in_grid]])
{
    const float4 v = from.read(p);
    const float4 bytes = select(float4(0.0f), select(float4(255.0f), floor(fma(v, 255.0f, 0.5f)), v < 1.0f), v > 0.0f);
    to.write(bytes / 255.0f, p);
}
)";

std::string TextOf(NSError *e) { return e ? std::string(e.localizedDescription.UTF8String) : std::string("no details"); }
}  // namespace

struct SurfaceBridge::Impl {
    HgiMetal *hgi = nullptr;
    id<MTLComputePipelineState> convert = nil;
    std::string error;
};

SurfaceBridge::SurfaceBridge(Hgi *hgi) : _i(std::make_unique<Impl>())
{
    @autoreleasepool {
        _i->hgi = hgi->GetAPIName() == HgiTokens->Metal ? static_cast<HgiMetal *>(hgi) : nullptr;
        if (!_i->hgi) { _i->error = "Hydra does not draw with Metal"; return; }
        id<MTLDevice> const device = _i->hgi->GetPrimaryDevice();
        MTLCompileOptions *const options = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // its successor needs macOS 15
        options.fastMathEnabled = NO;  // it would drop the test for values that are no number
#pragma clang diagnostic pop
        NSError *e = nil;
        id<MTLLibrary> const library = [device newLibraryWithSource:kShader options:options error:&e];
        if (library) _i->convert = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"Convert"] error:&e];
        if (!_i->convert) _i->error = "Metal: " + TextOf(e);
    }
}

SurfaceBridge::~SurfaceBridge() = default;

std::string const &SurfaceBridge::Error() const { return _i->error; }

bool SurfaceBridge::Copy(HgiTextureHandle const &src, IOSurfaceRef to, BridgeTiming *t)
{
    if (!src || !to || !_i->error.empty()) return false;
    @autoreleasepool {
        id<MTLTexture> from = static_cast<HgiMetalTexture *>(src.Get())->GetTextureId();
        if (!from || from.textureType != MTLTextureType2D || from.width != IOSurfaceGetWidth(to) || from.height != IOSurfaceGetHeight(to) ||
            (from.usage != MTLTextureUsageUnknown && !(from.usage & MTLTextureUsageShaderRead)))
            return false;
        switch (from.pixelFormat) {
        case MTLPixelFormatRGBA8Unorm_sRGB:  // the bytes as they are
            from = [from newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
            break;
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRGBA32Float: break;
        default: return false;
        }
        MTLTextureDescriptor *const d = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:IOSurfaceGetPixelFormat(to) == 'BGRA' ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm
                                         width:from.width height:from.height mipmapped:NO];
        // With its default storage mode: Intel's and AMD's cards have no textures in shared memory.
        d.usage = MTLTextureUsageShaderWrite;
        id<MTLTexture> const target = [_i->hgi->GetPrimaryDevice() newTextureWithDescriptor:d iosurface:to plane:0];
        if (!from || !target) return false;
        // Hydra's own commands first, on the same queue.
        _i->hgi->CommitPrimaryCommandBuffer();
        id<MTLCommandBuffer> const commands = [_i->hgi->GetQueue() commandBuffer];
        id<MTLComputeCommandEncoder> const encoder = [commands computeCommandEncoder];
        if (!encoder) return false;
        [encoder setComputePipelineState:_i->convert];
        [encoder setTexture:from atIndex:0];
        [encoder setTexture:target atIndex:1];
        const NSUInteger width = _i->convert.threadExecutionWidth;
        [encoder dispatchThreads:MTLSizeMake(from.width, from.height, 1)
            threadsPerThreadgroup:MTLSizeMake(width, _i->convert.maxTotalThreadsPerThreadgroup / width, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return false;
        t->blitMs = (commands.GPUEndTime - commands.GPUStartTime) * 1000;
        return true;
    }
}

bool SurfaceBridge::Upload(uint8_t const *rgba8, uint32_t w, uint32_t h, IOSurfaceRef to)
{
    if (!to || IOSurfaceGetWidth(to) != w || IOSurfaceGetHeight(to) != h || IOSurfaceLock(to, 0, nullptr) != 0) return false;
    auto *const rows = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(to));
    const size_t pitch = IOSurfaceGetBytesPerRow(to);
    const int red = IOSurfaceGetPixelFormat(to) == 'BGRA' ? 2 : 0;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t const *const s = rgba8 + (size_t(y) * w + x) * 4;
            uint8_t *const d = rows + y * pitch + size_t(x) * 4;
            d[red] = s[0]; d[1] = s[1]; d[2 - red] = s[2]; d[3] = s[3];
        }
    IOSurfaceUnlock(to, 0, nullptr);
    return true;
}

std::string HostPictures::AdapterName() const
{
    @autoreleasepool {
        id<MTLDevice> const device = MTLCreateSystemDefaultDevice();
        return device ? std::string(device.name.UTF8String) : std::string();
    }
}
