// The OpenColorIO views the host shows: the plain one without 1D and 2D tables, baked ones against the config's own,
// the lists of views, and configs from files. No window, no graphics context.
#include "ocio_check.h"
#include "temp_folder.h"

#include <pxr/base/tf/setenv.h>
#include <OpenColorIO/OpenColorIO.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <stdexcept>
#include <vector>

namespace OCIO = OCIO_NAMESPACE;

static void Check(bool ok, char const *what)
{
    if (!ok) throw std::runtime_error(what);
    std::printf("ok   %s\n", what);
}

static OcioDisplayView PlainViewOf(std::string const &config)
{
    PXR_NS::TfSetenv("OCIO", config);
    OCIO::SetCurrentConfig(OCIO::Config::CreateFromEnv());
    return OcioPlainView();
}

static OCIO::ConstCPUProcessorRcPtr ViewOf(OCIO::ConstConfigRcPtr const &cfg, OcioShown const &s)
{
    auto t = OCIO::DisplayViewTransform::Create();
    t->setSrc(s.colorspace.c_str());
    t->setDisplay(s.display.c_str());
    t->setView(s.view.c_str());
    return cfg->getProcessor(t)->getDefaultCPUProcessor();
}

// Display values 0..1, as the host shows them.
static void Show(OCIO::ConstCPUProcessorRcPtr const &p, float const in[3], float out[3])
{
    for (int i = 0; i < 3; ++i) out[i] = in[i];
    p->applyRGB(out);
    for (int i = 0; i < 3; ++i) out[i] = std::min(std::max(out[i], 0.0f), 1.0f);
}

// The baked view against the config's own, in 8-bit steps, over pictures' values from deep shadow to highlights.
static void Compare(char const *colorspace)
{
    OCIO::ConstConfigRcPtr const cfg = OCIO::GetCurrentConfig();
    std::string const display = cfg->getDefaultDisplay(), view = cfg->getDefaultView(display.c_str());
    OcioShown shown;
    std::string why;
    bool const ok = OcioShow("", "", view, colorspace, &shown, &why);
    Check(ok, ok ? "the config's own view is shown" : why.c_str());

    auto const baked = ViewOf(OCIO::GetCurrentConfig(), shown);
    auto desc = OCIO::GpuShaderDesc::CreateShaderDesc();
    {
        auto t = OCIO::DisplayViewTransform::Create();
        t->setSrc(shown.colorspace.c_str());
        t->setDisplay(shown.display.c_str());
        t->setView(shown.view.c_str());
        OCIO::GetCurrentConfig()->getProcessor(t)->getDefaultGPUProcessor()->extractGpuShaderInfo(desc);
    }
    Check(desc->getNumTextures() == 0 && desc->getNum3DTextures() == 1, "one 3D table and no other");
    OcioRestore();
    Check(std::string(OCIO::GetCurrentConfig()->getCacheID()) == cfg->getCacheID(), "the started config is current again");
    auto const own = ViewOf(cfg, {display, view, colorspace});

    std::mt19937 random(1);
    std::uniform_real_distribution<float> stops(-10.0f, 8.0f), grey(-1.5f, 1.5f);
    std::vector<float> errors;
    for (int n = 0; n < 200000; ++n) {
        // Half the samples near neutral, as most of a picture is; half anywhere in the gamut.
        float const base = std::exp2(stops(random));
        float in[3], a[3], b[3];
        for (float &c : in) c = n % 2 ? base * std::exp2(grey(random)) : std::exp2(stops(random));
        Show(own, in, a);
        Show(baked, in, b);
        for (int i = 0; i < 3; ++i) errors.push_back(std::abs(a[i] - b[i]) * 255.0f);
    }
    std::sort(errors.begin(), errors.end());
    double sum = 0;
    for (float e : errors) sum += e;
    double const mean = sum / errors.size(), p99 = errors[errors.size() * 99 / 100];
    std::printf("%s: mean %.3f, p99 %.3f, p99.9 %.3f, max %.2f of 255\n", colorspace, mean, p99,
                double(errors[errors.size() * 999 / 1000]), double(errors.back()));
    Check(mean < 0.5 && p99 < 3.0, "the baked view matches the config's");

    // Outside the table and outside the gamut: clamped, no jump and nothing that is not a number.
    float const odd[][3] = {{-0.02f, 0.4f, 0.3f}, {-10, -10, -10}, {0, 0, 0}, {100, 100, 100}, {100, 2, 0.01f},
                            {1e4f, 1e4f, 1e4f}, {1e7f, 0, 0}, {-0.5f, 120, -0.5f}};
    for (auto const &in : odd) {
        float a[3], b[3];
        Show(own, in, a);
        Show(baked, in, b);
        std::printf("  %g %g %g: config %.0f %.0f %.0f, baked %.0f %.0f %.0f\n", in[0], in[1], in[2], a[0] * 255,
                    a[1] * 255, a[2] * 255, b[0] * 255, b[1] * 255, b[2] * 255);
        Check(std::isfinite(b[0] + b[1] + b[2]), "a finite colour");
    }
    float last[3] = {0, 0, 0};
    float jump = 0;
    for (float x = -0.1f; x < 2e4f; x = x < 0.05f ? x + 0.001f : x * 1.02f) {
        float const in[3] = {x, x * 0.5f, x * 0.1f};
        float b[3];
        Show(baked, in, b);
        for (int i = 0; i < 3; ++i) {
            if (x > -0.099f) jump = std::max(jump, std::abs(b[i] - last[i]) * 255.0f);
            last[i] = b[i];
        }
    }
    std::printf("  largest step along a ramp: %.2f of 255\n", jump);
    Check(jump < 6.0f, "a ramp has no jump");
}

static void Run(std::filesystem::path const &folder)
{
    auto write = [&](char const *name, char const *text) {
        std::string const file = (folder / name).string();
        std::ofstream(file) << text;
        return file;
    };
    OcioDisplayView v = PlainViewOf("ocio://studio-config-latest");
    OCIO::ConstConfigRcPtr cfg = OCIO::GetCurrentConfig();
    std::string const display = cfg->getDefaultDisplay(), own = cfg->getDefaultView(display.c_str());
    std::printf("own view '%s', plain view '%s' on '%s'\n", own.c_str(), v.view.c_str(), v.display.c_str());
    Check(!OcioUsable(display, own, "", nullptr), "the studio config's own view needs tables");
    Check(OcioUsable(v.display, v.view, "", nullptr), "the plain view needs none");

    Compare("lin_rec709");
    Compare("ACEScg");

    OcioShown shown;
    std::string why;
    Check(OcioShow("", "", "un-tone-mapped", "lin_rec709", &shown, &why) && shown.view == "Un-tone-mapped" &&
              std::string(OCIO::GetCurrentConfig()->getCacheID()) == cfg->getCacheID(), "a view without tables is the config's own, whatever the case");
    for (char const *name : {"Video (colorimetric)", "Raw"})
        Check(OcioShow("", "", name, "lin_rec709", &shown, &why) && shown.view == name, name);
    Check(!OcioShow("", "", "No such view", "lin_rec709", &shown, &why) && why.find("No such view") != std::string::npos,
          "an unknown view says so");
    OcioViewList list;
    Check(OcioViews("", &list, &why) && list.defaultDisplay == OCIO::GetCurrentConfig()->getDefaultDisplay(), "the views are listed");
    for (OcioViewNames const &d : list.displays) {
        std::printf("     %s (default %s):", d.name.c_str(), d.defaultView.c_str());
        for (std::string const &name : d.views) std::printf(" [%s]", name.c_str());
        std::printf("\n");
    }
    Check(OcioShow("", list.defaultDisplay, "", "lin_rec709", &shown, &why) && shown.view == "Un-tone-mapped",
          "a display without a view shows the studio config's Un-tone-mapped");
    for (OcioViewNames const &d : list.displays)
        if (d.name == list.defaultDisplay) Check(d.defaultView == "Un-tone-mapped", "and the list marks it");
    std::string const own_config = write("own.ocio", R"(ocio_profile_version: 2.4
roles: {default: lin, scene_linear: lin}
file_rules: [!<Rule> {name: Default, colorspace: lin}]
displays:
  Screen: [!<View> {name: First, colorspace: lin}, !<View> {name: Un-tone-mapped, colorspace: lin}]
colorspaces:
  - !<ColorSpace> {name: lin}
)");
    OcioViewList own_list;
    Check(OcioViews(own_config, &own_list, &why) && own_list.displays.at(0).defaultView == "First" &&
              OcioShow(own_config, "Screen", "", "lin", &shown, &why) && shown.view == "First",
          "a config of one's own keeps its default view");
    OcioRestore();
    Check(!OcioViews("no-such.ocio", &list, &why) && !why.empty() && list.displays.empty(), "an unknown config has none");
    Check(!OcioShow("no-such.ocio", "", "Raw", "lin_rec709", &shown, &why) && !why.empty(), "so does an unknown config");
    OcioRestore();

    v = PlainViewOf(write("tables.ocio", R"(ocio_profile_version: 2.4
roles: {default: lin, scene_linear: lin}
file_rules: [!<Rule> {name: Default, colorspace: lin}]
displays:
  Screen: [!<View> {name: Film, colorspace: film}]
colorspaces:
  - !<ColorSpace> {name: lin}
  - !<ColorSpace> {name: film, from_scene_reference: !<BuiltinTransform> {style: "ACES-OUTPUT - ACES2065-1_to_CIE-XYZ-D65 - SDR-100nit-REC709_2.0"}}
)"));
    Check(OCIO::GetCurrentConfig()->getNumViews("Screen") == 1 && v.view == "none", "a config with tables in every view names none of them");

    v = PlainViewOf("");
    Check(v.display.empty() && v.view.empty(), "without $OCIO nothing is named");
}

int main()
{
    TempFolder const folder("hydra_viewport_host_ocio_check_test");
    try {
        Run(folder.path);
    } catch (std::exception const &e) {
        std::printf("FAIL %s\n", e.what());
        return 1;
    }
    return 0;
}
