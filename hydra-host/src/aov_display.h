// AOVs that are unreadable as raw values: which mapping the host shows each with, chosen by name, and the mapping
// itself as a function, which the display pass repeats in its shader. Any other AOV stays as Hydra shows it.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>

// The values are the shader's `mode`.
enum class AovDisplay { Unchanged = 0, Encode = 1, Distance = 2, EyeNormal = 3, Position = 4 };

// `encodes`: the colour picture is encoded for the display, so linear colour AOVs are too.
inline AovDisplay AovDisplayOf(std::string const &aov, bool encodes)
{
    for (char const *linear : {"denoised", "albedo", "diffuse", "specular", "emission"})
        if (aov == linear) return encodes ? AovDisplay::Encode : AovDisplay::Unchanged;
    if (aov == "cameraDepth") return AovDisplay::Distance;
    if (aov == "Neye") return AovDisplay::EyeNormal;
    if (aov == "Pworld" || aov == "Peye") return AovDisplay::Position;
    return AovDisplay::Unchanged;
}

// The values that show as 0 and 1, per channel.
struct AovRange {
    float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
};

inline float AovScale(float lo, float hi) { return hi > lo ? 1.0f / (hi - lo) : 0.0f; }

// The range of the finite values among `count` pixels of `stride` floats, in their first `used` channels.
// `skipZero` leaves out pixels that are zero in all of them: the background of a position AOV.
inline AovRange AovValueRange(float const *px, size_t count, int stride, int used, bool skipZero)
{
    AovRange r;
    for (int c = 0; c < used; ++c) {
        r.lo[c] = std::numeric_limits<float>::max();
        r.hi[c] = std::numeric_limits<float>::lowest();
    }
    for (size_t i = 0; i < count; ++i, px += stride) {
        if (skipZero && std::all_of(px, px + used, [](float v) { return v == 0.0f; })) continue;
        for (int c = 0; c < used; ++c) {
            if (!std::isfinite(px[c])) continue;
            r.lo[c] = std::min(r.lo[c], px[c]);
            r.hi[c] = std::max(r.hi[c], px[c]);
        }
    }
    for (int c = 0; c < used; ++c)
        if (r.lo[c] > r.hi[c]) r.lo[c] = r.hi[c] = 0.0f;
    return r;
}

// One pixel as shown.
inline std::array<float, 4> AovDisplayPixel(AovDisplay mode, std::array<float, 4> const &in, AovRange const &r)
{
    auto unit = [](float v) { return std::min(std::max(v, 0.0f), 1.0f); };
    std::array<float, 4> out{in[0], in[1], in[2], 1.0f};
    switch (mode) {
    case AovDisplay::Unchanged: return in;
    case AovDisplay::Encode:
        for (int c = 0; c < 3; ++c) {
            float const v = unit(in[c]);
            out[c] = v < 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        }
        out[3] = in[3];
        break;
    case AovDisplay::Distance: {
        // Beyond the farthest finite value (the background is infinite): white.
        float const g = in[0] <= r.hi[0] ? unit((in[0] - r.lo[0]) * AovScale(r.lo[0], r.hi[0])) : 1.0f;
        out[0] = out[1] = out[2] = g;
        break;
    }
    case AovDisplay::EyeNormal:
        for (int c = 0; c < 3; ++c) out[c] = 0.5f * in[c] + 0.5f;
        break;
    case AovDisplay::Position: {
        bool const background = in[0] == 0.0f && in[1] == 0.0f && in[2] == 0.0f;
        for (int c = 0; c < 3; ++c) out[c] = background ? 0.0f : unit((in[c] - r.lo[c]) * AovScale(r.lo[c], r.hi[c]));
        break;
    }
    }
    return out;
}
