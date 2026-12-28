// Checks which AOVs the host maps for display and what the mapping gives. No window, no graphics context.
#include "aov_display.h"

#include <cstdio>
#include <cstdlib>

static void Check(bool ok, char const *what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) std::exit(1);
}

static bool Near(std::array<float, 4> const &a, std::array<float, 4> const &b)
{
    for (int c = 0; c < 4; ++c)
        if (!(std::fabs(a[c] - b[c]) < 1e-3f)) return false;
    return true;
}

int main()
{
    using D = AovDisplay;
    struct Name { char const *aov; D mode; };
    for (Name const &n : {Name{"denoised", D::Encode}, {"albedo", D::Encode}, {"diffuse", D::Encode},
                          {"specular", D::Encode}, {"emission", D::Encode}, {"cameraDepth", D::Distance},
                          {"Neye", D::EyeNormal}, {"Pworld", D::Position}, {"Peye", D::Position},
                          {"color", D::Unchanged}, {"depth", D::Unchanged}, {"normal", D::Unchanged},
                          {"primId", D::Unchanged}, {"instanceId", D::Unchanged}, {"elementId", D::Unchanged},
                          {"primvars:st", D::Unchanged}, {"somethingElse", D::Unchanged}, {"", D::Unchanged}})
        Check(AovDisplayOf(n.aov, true) == n.mode, n.aov);
    Check(AovDisplayOf("albedo", false) == D::Unchanged && AovDisplayOf("Neye", false) == D::EyeNormal,
          "a linear display leaves colour AOVs linear");

    AovRange const none;
    Check(Near(AovDisplayPixel(D::Encode, {0.0f, 0.5f, 4.0f, 0.25f}, none), {0.0f, 0.735f, 1.0f, 0.25f}),
          "linear colour is encoded and clipped, alpha kept");
    Check(Near(AovDisplayPixel(D::EyeNormal, {0, 0, 0, 1}, none), {0.5f, 0.5f, 0.5f, 1}) &&
          Near(AovDisplayPixel(D::EyeNormal, {-1, 0, 1, 1}, none), {0, 0.5f, 1, 1}),
          "eye normals as colours, background grey");

    float const inf = std::numeric_limits<float>::infinity();
    float const depths[] = {inf, 2.0f, 6.0f, inf, 4.0f};
    AovRange const d = AovValueRange(depths, 5, 1, 1, false);
    Check(d.lo[0] == 2.0f && d.hi[0] == 6.0f, "the range of the finite depths");
    Check(Near(AovDisplayPixel(D::Distance, {2, 0, 0, 1}, d), {0, 0, 0, 1}) &&
          Near(AovDisplayPixel(D::Distance, {4, 0, 0, 1}, d), {0.5f, 0.5f, 0.5f, 1}) &&
          Near(AovDisplayPixel(D::Distance, {inf, 0, 0, 1}, d), {1, 1, 1, 1}),
          "near dark, far bright, background white");
    float const empty[] = {inf, inf};
    Check(Near(AovDisplayPixel(D::Distance, {inf, 0, 0, 1}, AovValueRange(empty, 2, 1, 1, false)), {1, 1, 1, 1}),
          "nothing but background is white");

    float const points[] = {0, 0, 0, 1,  -2, 1, 5, 1,  2, 3, 5, 1};
    AovRange const p = AovValueRange(points, 3, 4, 3, true);
    Check(p.lo[0] == -2 && p.hi[0] == 2 && p.lo[1] == 1 && p.hi[1] == 3 && p.lo[2] == 5 && p.hi[2] == 5,
          "the range of the positions, without the background");
    Check(Near(AovDisplayPixel(D::Position, {0, 2, 5, 1}, p), {0.5f, 0.5f, 0, 1}) &&
          Near(AovDisplayPixel(D::Position, {0, 0, 0, 1}, p), {0, 0, 0, 1}),
          "positions per axis, a flat axis as 0, background black");
    return 0;
}
