// The bridge's CPU half: the colour texture's size and its readback into 8 bit RGBA. No D3D, so it
// builds on every platform; viewport_bridge.cpp holds the Windows interop path.
#include "eight_bits.h"
#include "texture_bytes.h"
#include "viewport_bridge.h"

#include <pxr/base/gf/half.h>

#include <cstring>

PXR_NAMESPACE_USING_DIRECTIVE

bool ViewportBridge::Size(HgiTextureHandle const &src, int *w, int *h)
{
    if (!src) return false;
    HgiTextureDesc const &d = src->GetDescriptor();
    *w = d.dimensions[0]; *h = d.dimensions[1];
    return true;
}

bool ViewportBridge::ReadBack(Hgi *hgi, HgiTextureHandle const &src, std::vector<uint8_t> *out, int *w, int *h)
{
    if (!src) return false;
    HgiTextureDesc const &d = src->GetDescriptor();
    std::vector<uint8_t> const raw = TextureBytes(hgi, src);
    *w = d.dimensions[0]; *h = d.dimensions[1];
    const size_t n = (size_t)(*w) * (*h);
    out->resize(n * 4);
    switch (d.format) {
    case HgiFormatFloat16Vec4: {
        auto const *s = reinterpret_cast<GfHalf const *>(raw.data());
        for (size_t i = 0; i < n * 4; ++i) (*out)[i] = EightBits(float(s[i]));
        break;
    }
    case HgiFormatFloat32Vec4: {
        auto const *s = reinterpret_cast<float const *>(raw.data());
        for (size_t i = 0; i < n * 4; ++i) (*out)[i] = EightBits(s[i]);
        break;
    }
    case HgiFormatUNorm8Vec4:
    case HgiFormatUNorm8Vec4srgb:
        std::memcpy(out->data(), raw.data(), n * 4);
        break;
    default: return false;
    }
    return true;
}
