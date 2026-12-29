// macOS: Hydra's colour texture (HgiMetal) to an IOSurface that the main process shows, converted by the graphics card to
// the same bytes as ViewportBridge::ReadBack gives.
#pragma once
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/imaging/hgi/texture.h>

#include <IOSurface/IOSurfaceRef.h>

#include <cstdint>
#include <memory>
#include <string>

#include "hydra_viewport_iosurface.h"
#include "viewport_bridge.h"

class SurfaceBridge {
public:
    explicit SurfaceBridge(PXR_NS::Hgi *hgi);
    ~SurfaceBridge();
    // Why the graphics card cannot copy, or empty. Then the pictures are read back and go through Upload.
    std::string const &Error() const;
    // Waits for the copy: the picture is finished on return. The IOSurface has the size of the texture. False: not copied.
    bool Copy(PXR_NS::HgiTextureHandle const &src, IOSurfaceRef to, BridgeTiming *t);
    // Rows of 8 bit RGBA, without padding, with the processor.
    static bool Upload(uint8_t const *rgba8, uint32_t w, uint32_t h, IOSurfaceRef to);

private:
    struct Impl;
    std::unique_ptr<Impl> _i;
};

// The shared pictures of the host.
class HostPictures final : public hvp::IOSurfaceSource {
public:
    // The graphics card that Hgi takes.
    std::string AdapterName() const override;
};
