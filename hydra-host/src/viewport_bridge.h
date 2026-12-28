// Front-end side of the frame path: Hydra's colour texture (HgiGL) to a slot of the viewport surface (D3D11).
// GPU path: WGL_NV_DX_interop2 into a private D3D11 texture, then CopyResource into the slot.
// CPU fallback: CopyTextureGpuToCpu into 8 bit RGBA. Not part of the Hydra core.
#pragma once
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/imaging/hgi/texture.h>

#include <cstdint>
#include <memory>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

struct BridgeTiming {
    double blitMs = 0;  // of the GPU's work with syncTiming (glFinish around the blit), else of its calls
};

class ViewportBridge {
public:
    // The GL context must be current. InteropOk() tells whether the GPU path is usable.
    ViewportBridge(ID3D11Device *dev, ID3D11DeviceContext *ctx);
    ~ViewportBridge();
    bool InteropOk() const;
    // The size of the source texture; false when there is no texture.
    static bool Size(PXR_NS::HgiTextureHandle const &src, int *w, int *h);
    bool CopyToSlot(PXR_NS::HgiTextureHandle const &src, ID3D11Texture2D *slot, bool syncTiming, BridgeTiming *t);
    // The rows stay bottom-up, as the frame's flag says.
    static bool ReadBack(PXR_NS::Hgi *hgi, PXR_NS::HgiTextureHandle const &src, std::vector<uint8_t> *rgba8, int *w, int *h);

private:
    struct Impl;
    std::unique_ptr<Impl> _i;
};
