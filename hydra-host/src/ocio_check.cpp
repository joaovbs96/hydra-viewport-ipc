#include "ocio_check.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/base/work/loops.h>
#include <OpenColorIO/OpenColorIO.h>

#include <cmath>
#include <map>

namespace OCIO = OCIO_NAMESPACE;

// The config the process started with, while another one is current.
static OCIO::ConstConfigRcPtr s_started;

static OCIO::ConstConfigRcPtr Started() { return s_started ? s_started : OCIO::GetCurrentConfig(); }

static void MakeCurrent(OCIO::ConstConfigRcPtr const &config)
{
    if (!s_started) s_started = OCIO::GetCurrentConfig();
    OCIO::SetCurrentConfig(config);
}

void OcioRestore()
{
    if (!s_started) return;
    OCIO::SetCurrentConfig(s_started);
    s_started.reset();
}

std::string OcioConfigName() { return PXR_NS::TfGetenv("OCIO"); }

static bool Has(OCIO::ConstConfigRcPtr const &cfg, std::string const &display, std::string const &view)
{
    for (int i = 0; i < cfg->getNumDisplays(); ++i) {
        if (display != cfg->getDisplay(i)) continue;
        for (int j = 0; j < cfg->getNumViews(display.c_str()); ++j)
            if (view == cfg->getView(display.c_str(), j)) return true;
    }
    return false;
}

// The task's own fallback when no colour space is given: the config's "default", else scene_linear.
static std::string SourceSpace(OCIO::ConstConfigRcPtr const &cfg, std::string const &colorspace)
{
    if (!colorspace.empty()) return colorspace;
    return cfg->getColorSpace("default") ? "default" : OCIO::ROLE_SCENE_LINEAR;
}

static bool Check(OCIO::ConstConfigRcPtr const &cfg, std::string const &display, std::string const &view,
                  std::string const &colorspace, std::string *why)
{
    if (!Has(cfg, display, view)) { *why = "no view '" + view + "' on display '" + display + "' in the OpenColorIO config"; return false; }
    std::string const src = SourceSpace(cfg, colorspace);
    if (!cfg->getColorSpace(src.c_str())) { *why = "no colour space '" + src + "' in the OpenColorIO config"; return false; }
    OCIO::DisplayViewTransformRcPtr t = OCIO::DisplayViewTransform::Create();
    t->setSrc(src.c_str());
    t->setDisplay(display.c_str());
    t->setView(view.c_str());
    OCIO::GpuShaderDescRcPtr desc = OCIO::GpuShaderDesc::CreateShaderDesc();
    desc->setLanguage(OCIO::GPU_LANGUAGE_GLSL_4_0);
    desc->setFunctionName("OCIODisplay");
    cfg->getProcessor(t)->getDefaultGPUProcessor()->extractGpuShaderInfo(desc);
    if (desc->getNumTextures() > 0) {
        *why = "view '" + view + "' needs 1D/2D LUT textures, which OpenUSD's colour correction cannot bind";
        return false;
    }
    return true;
}

bool OcioUsable(std::string const &display, std::string const &view, std::string const &colorspace, std::string *why)
{
    std::string dummy;
    if (!why) why = &dummy;
    if (OcioConfigName().empty()) { *why = "OCIO is not set for the Hydra host"; return false; }
    try {
        return Check(Started(), display, view, colorspace, why);
    } catch (OCIO::Exception const &e) {
        *why = std::string("OpenColorIO: ") + e.what();
        return false;
    }
}

namespace {

// The table's domain, per channel: log2(x + offset) from kLow to kHigh.
constexpr int kEdge = 65;
constexpr float kLow = -12.0f, kHigh = 12.0f, kOffset = 1.0f / 4096.0f;

struct Baked { OCIO::ConstConfigRcPtr config; OcioShown shown; };

// The matrix from one linear space to another, read off a processor. False when the step is not one.
bool Matrix(OCIO::ConstConfigRcPtr const &cfg, std::string const &from, char const *to, double m[16])
{
    auto cpu = cfg->getProcessor(from.c_str(), to)->getDefaultCPUProcessor();
    float column[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    for (auto &c : column) cpu->applyRGB(c);
    float const in[3] = {2.0f, -0.25f, 7.0f};
    float probe[3] = {in[0], in[1], in[2]};
    cpu->applyRGB(probe);
    for (int i = 0; i < 16; ++i) m[i] = i % 5 == 0 ? 1.0 : 0.0;
    for (int r = 0; r < 3; ++r) {
        double sum = 0;
        for (int c = 0; c < 3; ++c) {
            m[r * 4 + c] = column[c][r];
            sum += double(column[c][r]) * in[c];
        }
        if (std::abs(sum - probe[r]) > 1e-3) return false;
    }
    return true;
}

// A config of its own: the picture's space and one view made of a matrix into the config's working space (where
// the negative values of a narrower gamut are positive), the shaper and the table.
Baked Bake(OCIO::ConstConfigRcPtr const &cfg, std::string const &src, std::string const &display,
           std::string const &view, int serial)
{
    double m[16];
    bool const wide = cfg->getColorSpace(OCIO::ROLE_SCENE_LINEAR) && Matrix(cfg, src, OCIO::ROLE_SCENE_LINEAR, m);
    auto transform = OCIO::DisplayViewTransform::Create();
    transform->setSrc(wide ? OCIO::ROLE_SCENE_LINEAR : src.c_str());
    transform->setDisplay(display.c_str());
    transform->setView(view.c_str());
    auto cpu = cfg->getProcessor(transform)->getDefaultCPUProcessor();

    float axis[kEdge];
    for (int i = 0; i < kEdge; ++i)
        axis[i] = std::exp2(kLow + (kHigh - kLow) * float(i) / float(kEdge - 1)) - kOffset;
    std::vector<float> table(size_t(kEdge) * kEdge * kEdge * 3);
    PXR_NS::WorkParallelForN(kEdge, [&](size_t first, size_t last) {
        for (size_t r = first; r < last; ++r) {
            float *slab = table.data() + r * kEdge * kEdge * 3;
            for (int g = 0; g < kEdge; ++g)
                for (int b = 0; b < kEdge; ++b) {
                    float *c = slab + (size_t(g) * kEdge + b) * 3;
                    c[0] = axis[r]; c[1] = axis[g]; c[2] = axis[b];
                }
            OCIO::PackedImageDesc image(slab, kEdge * kEdge, 1, 3);
            cpu->apply(image);
        }
    });
    auto lut = OCIO::Lut3DTransform::Create(kEdge);
    lut->setInterpolation(OCIO::INTERP_TETRAHEDRAL);
    for (int r = 0; r < kEdge; ++r)
        for (int g = 0; g < kEdge; ++g)
            for (int b = 0; b < kEdge; ++b) {
                float const *c = &table[((size_t(r) * kEdge + g) * kEdge + b) * 3];
                lut->setValue(r, g, b, c[0], c[1], c[2]);
            }

    auto chain = OCIO::GroupTransform::Create();
    if (wide) {
        auto matrix = OCIO::MatrixTransform::Create();
        matrix->setMatrix(m);
        chain->appendTransform(matrix);
    }
    auto shaper = OCIO::AllocationTransform::Create();
    float const vars[3] = {kLow, kHigh, kOffset};
    shaper->setAllocation(OCIO::ALLOCATION_LG2);
    shaper->setVars(3, vars);
    chain->appendTransform(shaper);
    auto clamp = OCIO::RangeTransform::Create();
    clamp->setMinInValue(0.0); clamp->setMinOutValue(0.0);
    clamp->setMaxInValue(1.0); clamp->setMaxOutValue(1.0);
    chain->appendTransform(clamp);
    chain->appendTransform(lut);

    Baked out;
    out.shown = {"baked", "view" + std::to_string(serial), "picture"};
    auto config = OCIO::Config::CreateRaw()->createEditableCopy();
    auto picture = OCIO::ColorSpace::Create();
    picture->setName(out.shown.colorspace.c_str());
    config->addColorSpace(picture);
    auto shown = OCIO::ColorSpace::Create();
    std::string const name = "shown" + std::to_string(serial);
    shown->setName(name.c_str());
    shown->setTransform(chain, OCIO::COLORSPACE_DIR_FROM_REFERENCE);
    config->addColorSpace(shown);
    config->setRole(OCIO::ROLE_DEFAULT, out.shown.colorspace.c_str());
    config->setRole(OCIO::ROLE_SCENE_LINEAR, out.shown.colorspace.c_str());
    config->addDisplayView(out.shown.display.c_str(), out.shown.view.c_str(), name.c_str(), "");
    out.config = config;
    return out;
}

// The config's own spelling of a name, which may differ in case.
template <class Get>
std::string Spelled(int count, Get get, std::string const &name)
{
    for (int i = 0; i < count; ++i)
        if (PXR_NS::TfStringToLowerAscii(get(i)) == PXR_NS::TfStringToLowerAscii(name)) return get(i);
    return name;
}

}  // namespace

// The started config, or a file's own, which is read once. Throws when it cannot be read.
static OCIO::ConstConfigRcPtr Named(std::string const &config)
{
    static std::map<std::string, OCIO::ConstConfigRcPtr> files;
    if (config.empty()) return Started();
    auto &held = files[config];
    if (!held) held = OCIO::Config::CreateFromFile(config.c_str());
    return held;
}

// The view for a display named without one: in the built-in studio config Un-tone-mapped where the display has it, which
// like the mode sRGB maps no tones, else the config's own default.
static std::string DefaultView(OCIO::ConstConfigRcPtr const &cfg, std::string const &config, std::string const &display)
{
    std::string const &name = config.empty() ? OcioConfigName() : config;
    if (name.rfind("ocio://studio-config", 0) == 0)
        for (int i = 0; i < cfg->getNumViews(display.c_str()); ++i)
            if (std::string(cfg->getView(display.c_str(), i)) == "Un-tone-mapped") return "Un-tone-mapped";
    return cfg->getDefaultView(display.c_str());
}

bool OcioViews(std::string const &config, OcioViewList *out, std::string *why)
{
    *out = {};
    if (OcioConfigName().empty()) { *why = "OCIO is not set for the Hydra host"; return false; }
    try {
        OCIO::ConstConfigRcPtr const cfg = Named(config);
        out->defaultDisplay = cfg->getDefaultDisplay();
        for (int i = 0; i < cfg->getNumDisplays(); ++i) {
            OcioViewNames d;
            d.name = cfg->getDisplay(i);
            d.defaultView = DefaultView(cfg, config, d.name);
            for (int j = 0; j < cfg->getNumViews(d.name.c_str()); ++j) d.views.push_back(cfg->getView(d.name.c_str(), j));
            out->displays.push_back(d);
        }
    } catch (OCIO::Exception const &e) {
        *out = {};
        *why = std::string("OpenColorIO: ") + e.what();
        return false;
    }
    return true;
}

bool OcioShow(std::string const &config, std::string const &display, std::string const &view,
              std::string const &colorspace, OcioShown *out, std::string *why)
{
    std::string dummy;
    if (!why) why = &dummy;
    if (OcioConfigName().empty()) { *why = "OCIO is not set for the Hydra host"; return false; }
    try {
        OCIO::ConstConfigRcPtr cfg = Named(config);
        std::string const d = display.empty()
            ? std::string(cfg->getDefaultDisplay())
            : Spelled(cfg->getNumDisplays(), [&](int i) { return std::string(cfg->getDisplay(i)); }, display);
        std::string const v = view.empty()
            ? DefaultView(cfg, config, d)
            : Spelled(cfg->getNumViews(d.c_str()), [&](int i) { return std::string(cfg->getView(d.c_str(), i)); }, view);
        std::string const src = SourceSpace(cfg, colorspace);
        if (Check(cfg, d, v, src, why)) {
            MakeCurrent(cfg);
            *out = {d, v, src};
            return true;
        }
        if (!Has(cfg, d, v) || !cfg->getColorSpace(src.c_str())) return false;
        // Baking takes a moment: each view is baked once.
        static std::map<std::string, Baked> baked;
        std::string const key = std::string(cfg->getCacheID()) + '\n' + d + '\n' + v + '\n' + src;
        auto it = baked.find(key);
        if (it == baked.end()) it = baked.emplace(key, Bake(cfg, src, d, v, int(baked.size()) + 1)).first;
        MakeCurrent(it->second.config);
        *out = it->second.shown;
        why->clear();
        return true;
    } catch (OCIO::Exception const &e) {
        *why = std::string("OpenColorIO: ") + e.what();
        return false;
    }
}

std::vector<OcioDisplay> OcioDisplays(std::string const &colorspace)
{
    std::vector<OcioDisplay> out;
    if (OcioConfigName().empty()) return out;
    try {
        OCIO::ConstConfigRcPtr cfg = Started();
        for (int i = 0; i < cfg->getNumDisplays(); ++i) {
            OcioDisplay d;
            d.name = cfg->getDisplay(i);
            for (int j = 0; j < cfg->getNumViews(d.name.c_str()); ++j) {
                OcioView v;
                v.name = cfg->getView(d.name.c_str(), j);
                try { v.usable = Check(cfg, d.name, v.name, colorspace, &v.why); }
                catch (OCIO::Exception const &e) { v.why = std::string("OpenColorIO: ") + e.what(); }
                d.views.push_back(v);
            }
            out.push_back(d);
        }
    } catch (OCIO::Exception const &) {
        out.clear();
    }
    return out;
}

OcioDisplayView OcioPlainView()
{
    if (OcioConfigName().empty()) return {};  // the config is then OpenColorIO's own, without tables
    try {
        OCIO::ConstConfigRcPtr cfg = Started();
        for (int i = 0; i < cfg->getNumDisplays(); ++i) {
            std::string const display = cfg->getDisplay(i);
            for (int j = 0; j < cfg->getNumViews(display.c_str()); ++j) {
                std::string const view = cfg->getView(display.c_str(), j);
                if (OcioUsable(display, view, "", nullptr)) return {display, view};
            }
        }
    } catch (OCIO::Exception const &) {
    }
    return {"none", "none"};  // the task warns that this view does not exist and prepares nothing
}
