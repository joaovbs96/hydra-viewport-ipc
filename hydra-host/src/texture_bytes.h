#pragma once
#include <pxr/pxr.h>
#include <pxr/imaging/hgi/blitCmds.h>
#include <pxr/imaging/hgi/blitCmdsOps.h>
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/imaging/hgi/texture.h>
#include <pxr/imaging/hgi/types.h>

#include <cstdint>
#include <vector>

// The pixels of a texture in its own format, copied to the CPU. Waits for the GPU.
inline std::vector<uint8_t> TextureBytes(PXR_NS::Hgi *hgi, PXR_NS::HgiTextureHandle const &tex)
{
    PXR_NS::HgiTextureDesc const &d = tex->GetDescriptor();
    std::vector<uint8_t> bytes(PXR_NS::HgiGetDataSize(d.format, d.dimensions));
    PXR_NS::HgiTextureGpuToCpuOp op;
    op.gpuSourceTexture = tex;
    op.cpuDestinationBuffer = bytes.data();
    op.destinationBufferByteSize = bytes.size();
    PXR_NS::HgiBlitCmdsUniquePtr blit = hgi->CreateBlitCmds();
    blit->CopyTextureGpuToCpu(op);
    hgi->SubmitCmds(blit.get(), PXR_NS::HgiSubmitWaitTypeWaitUntilCompleted);
    return bytes;
}
