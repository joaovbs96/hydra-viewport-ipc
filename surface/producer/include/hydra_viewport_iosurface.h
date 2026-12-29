// macOS: a BufferSource whose pictures are IOSurfaces. The producer draws into them with Metal
// ([device newTextureWithDescriptor:iosurface:plane:]) or, while it holds IOSurfaceLock, with the processor. A picture has to
// be finished before Surface::Present: wait for the command buffer.
#pragma once
#include <IOSurface/IOSurfaceRef.h>

#include <map>

#include "hydra_viewport_producer.h"

namespace hvp {

class IOSurfaceSource : public BufferSource {
public:
    ~IOSurfaceSource() override;
    Kind BufferKind() const override { return Kind::IOSurface; }
    // Bgra8 and Rgba8.
    bool Make(uint32_t gen, uint32_t width, uint32_t height, PixelFormat format, uint32_t count,
              const std::vector<ImportFormat>& formats, SharedPictures* out, std::string* error) override;
    void Drop(uint32_t gen) override;
    // The picture of a slot, valid until the slot is presented or cancelled. Null for a slot that has pixels.
    IOSurfaceRef Picture(const Slot& slot) const;

private:
    std::map<uint32_t, std::vector<IOSurfaceRef>> pools_;
};

}  // namespace hvp
