#include "image_io.h"

#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>

static void Write(std::string const &file, std::string const &format, int w, int h, OIIO::TypeDesc t, void const *data, int channels)
{
    auto out = OIIO::ImageOutput::create(format);
    if (!out) throw std::runtime_error("no OIIO writer for " + format);
    OIIO::ImageSpec spec(w, h, channels, t);
    if (channels == 4 && t == OIIO::TypeDesc::UINT8) spec.attribute("oiio:UnassociatedAlpha", 1);
    if (!out->open(file, spec) || !out->write_image(t, data) || !out->close()) throw std::runtime_error(out->geterror());
}

void WriteFloatImage(std::string const &file, std::string const &format, std::vector<float> const &px, int w, int h, int channels)
{
    Write(file, format, w, h, OIIO::TypeDesc::FLOAT, px.data(), channels);
}

void WriteUnorm8Image(std::string const &file, std::string const &format, std::vector<float> const &px, int w, int h, int channels)
{
    std::vector<uint8_t> u8(px.size());
    for (size_t i = 0; i < px.size(); ++i) u8[i] = (uint8_t)std::lround(std::min(std::max(0.0f, px[i]), 1.0f) * 255.0f);  // NaN: 0
    Write(file, format, w, h, OIIO::TypeDesc::UINT8, u8.data(), channels);
}

void Unpremultiply(std::vector<float> &rgba)
{
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        const float a = rgba[i + 3];
        if (a != 1.0f)
            for (int c = 0; c < 3; ++c) rgba[i + c] = a > 0.0f ? rgba[i + c] / a : 0.0f;
    }
}

void MakeOpaque(std::vector<float> &rgba)
{
    for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 1.0f;
}
