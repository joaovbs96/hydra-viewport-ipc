// hydra_viewport_host: renders a USD stage with a Hydra renderer for a program with a window, the main process.
// Frames: Hydra's colour texture goes to a D3D11 slot (interop bridge, or readback), to a dma-buf on Linux, to an IOSurface
// on macOS, and to CPU rows where nothing is shared.
// Control: JSON on the surface's app channel (PROTOCOL.md). Pointer and keys: the camera manipulator.
#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#endif

#include "camera_manip.h"
#include "camera_pose.h"
#include "host_thread_priority.h"
#include "hydra_host.h"
#include "hydra_viewport_producer.h"
#include "image_io.h"
#include "js_values.h"
#include "ocio_check.h"
#ifdef HOST_SHARES_PICTURES
#include "picture_source.h"
#endif
#include "settings_prim.h"
#ifdef __APPLE__
#include "surface_bridge.h"
#endif
#include "viewport_bridge.h"

#include <pxr/base/gf/camera.h>
#include <pxr/base/gf/rotation.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec2i.h>
#include <pxr/base/gf/vec3d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/js/json.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/cameraUtil/conformWindow.h>
#include <pxr/imaging/glf/simpleLight.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hdx/tokens.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdShade/material.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>

PXR_NAMESPACE_USING_DIRECTIVE
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

// Exit codes, beside those of the producer library (hvp::kExit...). PROTOCOL.md lists them all.
static constexpr int kExitError = 2;     // cannot start or go on
static constexpr int kExitNoOpenGl = 6;  // no driver gives the context HgiGL needs

static char const *const kHelp = R"(hydra_viewport_host draws a USD stage with a Hydra renderer for the program that starts it. It has no window.

  --renderer <id>           the renderer to start with (required)
  --scene <file>            the stage to open; without it, an empty one
  --camera <path>           the camera prim where the free camera starts
  --usda <slot>=<file>      a layer above the scene, before the first frame; can be repeated
  --setting <name>=<value>  a render setting; can be repeated
  --headlight               start with a light at the camera
  --no-interop              Windows, macOS: read every frame back, without a copy on the graphics card
  --sync-timing             Windows: wait for the graphics card around each copy, to measure it
  --hvp-...                 options of the viewport surface, which its adapters add
  --list-renderers          print the id and the name of each renderer, and end
  --help                    print this text, and end

hydra-host/PROTOCOL.md describes them, and the messages that control the host.
)";

static double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

struct Opts {
    std::string renderer, scene, camera;  // plugin id, stage, optional camera prim for the start pose: all chosen by the app
    std::vector<std::pair<std::string, std::string>> settings;  // authored as a settings prim, passed through
    std::vector<std::pair<std::string, std::string>> slots;     // --usda slot=file: slot content before the first frame
    bool noInterop = false, syncTiming = false, headlight = false;
};

static void Log(char const *fmt, ...)
{
    va_list a; va_start(a, fmt); std::string const line = TfVStringPrintf(fmt, a); va_end(a);
    std::fprintf(stderr, "[hvh] %s\n", line.c_str());
    std::fflush(stderr);
}

// ---- JSON helpers over pxr/base/js
static JsObject const &ObjOf(JsValue const &v) { static JsObject e; return v.IsObject() ? v.GetJsObject() : e; }
static std::string StrOf(JsObject const &o, char const *k, std::string const &d = {})
{
    auto it = o.find(k);
    return it != o.end() && it->second.IsString() ? it->second.GetString() : d;
}
static bool Has(JsObject const &o, char const *k) { return o.find(k) != o.end(); }
static bool BoolOf(JsObject const &o, char const *k, bool d)
{
    auto it = o.find(k);
    return it != o.end() && it->second.IsBool() ? it->second.GetBool() : d;
}

static JsObject JsOfDictionary(VtDictionary const &d);

// Scalar, string, small vector and dictionary VtValues as JSON; anything else (and NaN, inf) is left out (ok = false).
static JsValue JsOfValue(VtValue const &v, bool *ok)
{
    *ok = true;
    auto real = [ok](double d) { if (!std::isfinite(d)) *ok = false; return std::isfinite(d) ? JsValue(d) : JsValue(); };
    if (v.IsHolding<bool>()) return JsValue(v.UncheckedGet<bool>());
    if (v.IsHolding<int>()) return JsValue(v.UncheckedGet<int>());
    if (v.IsHolding<int64_t>()) return JsValue(v.UncheckedGet<int64_t>());
    if (v.IsHolding<unsigned int>()) return JsValue((int64_t)v.UncheckedGet<unsigned int>());
    if (v.IsHolding<uint64_t>()) return JsValue((uint64_t)v.UncheckedGet<uint64_t>());
    if (v.IsHolding<float>()) return real(v.UncheckedGet<float>());
    if (v.IsHolding<double>()) return real(v.UncheckedGet<double>());
    if (v.IsHolding<VtDictionary>()) return JsValue(JsOfDictionary(v.UncheckedGet<VtDictionary>()));
    if (v.IsHolding<std::string>()) return JsValue(v.UncheckedGet<std::string>());
    if (v.IsHolding<TfToken>()) return JsValue(v.UncheckedGet<TfToken>().GetString());
    if (v.IsHolding<SdfPath>()) return JsValue(v.UncheckedGet<SdfPath>().GetString());
    if (v.IsHolding<SdfAssetPath>()) return JsValue(v.UncheckedGet<SdfAssetPath>().GetAssetPath());
    auto vec = [real](auto const &g, size_t n) { JsArray a; for (size_t i = 0; i < n; ++i) a.push_back(real(g[i])); return JsValue(a); };
    if (v.IsHolding<GfVec2f>()) return vec(v.UncheckedGet<GfVec2f>(), 2);
    if (v.IsHolding<GfVec3f>()) return vec(v.UncheckedGet<GfVec3f>(), 3);
    if (v.IsHolding<GfVec4f>()) return vec(v.UncheckedGet<GfVec4f>(), 4);
    if (v.IsHolding<GfVec2i>()) return vec(v.UncheckedGet<GfVec2i>(), 2);
    if (v.IsHolding<GfVec3d>()) return vec(v.UncheckedGet<GfVec3d>(), 3);
    *ok = false;
    return JsValue();
}

// The JSON-representable entries of a dictionary (render stats), keys as the delegate wrote them.
static JsObject JsOfDictionary(VtDictionary const &d)
{
    JsObject o;
    for (auto const &kv : d) { bool ok = false; JsValue j = JsOfValue(kv.second, &ok); if (ok) o[kv.first] = j; }
    return o;
}

// A JSON scalar as a VtValue, cast to the type of `like` (a setting descriptor's default) when one is given.
static VtValue VtOfJson(JsValue const &j, VtValue const &like)
{
    VtValue v;
    if (j.IsBool()) v = VtValue(j.GetBool());
    else if (j.IsInt()) {
        int64_t const i = j.GetInt64();
        v = i == (int)i ? VtValue((int)i) : VtValue(i);
    }
    else if (j.IsReal()) v = VtValue(j.GetReal());
    else if (j.IsString()) v = VtValue(j.GetString());
    else return v;
    if (like.IsEmpty()) return v;
    if (like.IsHolding<TfToken>() && v.IsHolding<std::string>()) return VtValue(TfToken(v.UncheckedGet<std::string>()));
    VtValue const c = VtValue::CastToTypeOf(v, like);
    return c.IsEmpty() ? v : c;
}

static JsValue JsVec(GfVec3d const &p) { return JsValue(JsArray{JsValue(p[0]), JsValue(p[1]), JsValue(p[2])}); }

static bool NumberOf(VtValue const &v, double *out)
{
    if (v.IsHolding<double>()) *out = v.UncheckedGet<double>();
    else if (v.IsHolding<float>()) *out = v.UncheckedGet<float>();
    else if (v.IsHolding<int>()) *out = v.UncheckedGet<int>();
    else if (v.IsHolding<int64_t>()) *out = (double)v.UncheckedGet<int64_t>();
    else if (v.IsHolding<unsigned int>()) *out = v.UncheckedGet<unsigned int>();
    else return false;
    return true;
}

// Progress 0-100: the delegate's percentDone stat when it reports one (not a Hydra-wide key; usdview reads
// numCompletedSamples), else numCompletedSamples over the generic convergedSamplesPerPixel setting.
static bool Progress(VtDictionary const &stats, VtValue const &targetSamples, double *out)
{
    auto it = stats.find("percentDone");
    if (it != stats.end() && NumberOf(it->second, out)) return true;
    double done = 0, target = 0;
    it = stats.find("numCompletedSamples");
    if (it == stats.end() || !NumberOf(it->second, &done) || !NumberOf(targetSamples, &target) || target <= 0) return false;
    *out = std::min(100.0, 100.0 * done / target);
    return true;
}

struct App {
    Opts o;
    hvp::Options surface;
#ifdef __APPLE__
    HostPictures pictures;  // outlives the surface
    std::unique_ptr<SurfaceBridge> surfaceBridge;
#endif
    std::unique_ptr<HydraHost> host;
#ifdef HOST_SHARES_PICTURES
    // The surface asks for its pictures while it is made: the context is there from then on.
    PictureSource pictures{[this] {
        try {
            MakeContext();
        } catch (std::exception const &) {
            return false;  // thrown again by the host's own call
        }
        return host->HgiApi() == "OpenGL";
    }};
#endif
    std::unique_ptr<hvp::Surface> surf;
#ifdef _WIN32
    std::unique_ptr<ViewportBridge> bridge;
#endif
    CameraManip cam;
    bool zUp = false;

    bool changed = true, visible = true, converged = false, freeCam = true, running = true;
    int exitCode = hvp::kExitQuit;  // from the Shutdown event
    std::string sceneCam;  // the scene camera the view looks through while freeCam is false
    static constexpr int kAppProtocol = 1;  // the app channel's version (PROTOCOL.md)
    // Phase events: after stage-opened or renderer-ready, first-sample goes out with the first frame that shows samples.
    bool waitSample = false;
    Clock::time_point phaseT0;
    int credit = 1;
    bool copyFailed = false;  // the last frame's copy: logged once
    uint64_t frame = 0;
    uint64_t rev = 0;  // bumped on every camera or edit change, attached to frames
    uint64_t execRev = 0;
    std::string aov = "color";

    // A pending change whose first frame executed after it carries its input time (latency measurement).
    struct Stamp { bool active = false; uint64_t us = 0, rev = 0; std::string kind; } stamp;
    // Measurements, reported by the stats op.
    uint64_t nRender = 0, nBridge = 0, nCpuFrames = 0;
    double sumExec = 0, sumBridge = 0, sumBlit = 0;

    void MakeContext()
    {
        if (!host) {
            host = std::make_unique<HydraHost>("viewport0");
            host->straightAlpha = surface.alpha == hvp::Alpha::Straight;
        }
        host->MakeCurrent();
    }

    // Plugin id as reported by discovery (the app picks it from the list).
    TfToken Resolve(std::string const &name) const
    {
        for (RendererInfo const &r : host->ListRenderers())
            if (r.id.GetString() == name) return r.id;
        return TfToken();
    }

    GlfSimpleLightingContextRefPtr HeadLight(GfMatrix4d const &view, GfMatrix4d const &proj) const
    {
        GfVec3d eye = view.GetInverse().ExtractTranslation();
        GlfSimpleLight l;
        l.SetPosition(GfVec4f(eye[0], eye[1], eye[2], 1.0f));
        l.SetAmbient(GfVec4f(0.15f, 0.15f, 0.15f, 1.0f));
        l.SetDiffuse(GfVec4f(1.0f, 1.0f, 1.0f, 1.0f));
        l.SetSpecular(GfVec4f(1.0f, 1.0f, 1.0f, 1.0f));
        auto ctx = GlfSimpleLightingContext::New();
        ctx->SetLights({l});
        ctx->SetUseLighting(true);
        ctx->SetCamera(view, proj);
        return ctx;
    }

    // The headlight goes with the camera in use, the free one or the scene's.
    void PlaceHeadlight()
    {
        GfMatrix4d v, p;
        if (o.headlight && host->CurrentCamera(&v, &p)) host->SetHostLights(HeadLight(v, p));
    }

    void ApplyCamera()
    {
        host->SetFreeCamera(cam.View(), cam.Proj((double)surf->Width() / std::max(surf->Height(), 1u)));
        PlaceHeadlight();
    }

    void MarkChange(char const *kind, uint64_t us)
    {
        stamp.active = true; stamp.us = us; stamp.kind = kind; stamp.rev = ++rev;
        changed = true; converged = false;
    }

    // ---- scene and renderer
    // The stage's start time, as in usdview (0 without one): at the default time, time samples have no value.
    void UseStartTime() { host->SetTime(UsdTimeCode(host->Stage()->GetStartTimeCode())); }

    void Setup()
    {
        const auto t0 = Clock::now();
        std::string why;
        Require(host->OpenStage(o.scene, &why), why);  // no --scene: an empty stage
        UseStartTime();
        // Renderer settings are plain attributes on a settings prim, authored from the app's command line.
        Require(host->ApplyUsda(settings::Layer(o.settings), "settings"), "a --setting has a name that USD does not take");
        host->SetActiveRenderSettingsPrim(SdfPath(settings::kPrimPath));
        for (auto const &s : o.slots) {
            std::ifstream f(s.second, std::ios::binary);
            Require(f.is_open(), "cannot read the --usda file for slot " + s.first);
            std::stringstream ss; ss << f.rdbuf();
            Require(host->ApplyUsda(ss.str(), s.first), "--usda slot " + s.first + " was rejected");
        }
        StartCamera();
        JsObject e; e["scene"] = JsValue(o.scene);
        Phase("stage-opened", e, Ms(Clock::now() - t0));
    }

    // Start pose after a stage opens: the free camera seeded from o.camera, else the stage framed from the front.
    void StartCamera()
    {
        zUp = UsdGeomGetStageUpAxis(host->Stage()) == UsdGeomTokens->z;
        freeCam = true;
        sceneCam.clear();
        GfRange3d const bounds = host->StageBounds();
        const bool seeded = SeedFreeCamera(o.camera);
        if (!seeded) {
            // No start camera: frame the stage from the front (+Z, or -Y when Z is up).
            if (!o.camera.empty()) Log("no camera at %s; framing the stage", o.camera.c_str());
            GfMatrix4d front(1.0);
            if (zUp) front.SetRotate(GfRotation(GfVec3d(1, 0, 0), 90));
            cam.Init(front, CameraPose().fov, bounds, zUp);
            cam.FrameAll(bounds);
        }
        Log("stage %s up=%s fov=%.1f bounds=%s camera=%s", o.scene.empty() ? "(empty)" : o.scene.c_str(), zUp ? "Z" : "Y", cam.Pose().fov,
            TfStringify(bounds).c_str(), seeded ? o.camera.c_str() : "framed");
    }

    // Generic USD facts about the open stage: up axis, units, bounds, camera and material prim paths.
    void StageInfo(JsObject &r) const
    {
        UsdStageRefPtr const st = host->Stage();
        r["scene"] = JsValue(o.scene);
        r["upAxis"] = JsValue(UsdGeomGetStageUpAxis(st).GetString());
        r["metersPerUnit"] = JsValue(UsdGeomGetStageMetersPerUnit(st));
        GfRange3d const b = host->StageBounds();
        if (b.IsEmpty()) r["bounds"] = JsValue();
        else { JsObject bo; bo["min"] = JsVec(b.GetMin()); bo["max"] = JsVec(b.GetMax()); r["bounds"] = JsValue(bo); }
        JsArray cams, mats;
        for (UsdPrim const &p : st->Traverse()) {
            if (p.IsA<UsdGeomCamera>()) cams.push_back(JsValue(p.GetPath().GetString()));
            else if (p.IsA<UsdShadeMaterial>()) mats.push_back(JsValue(p.GetPath().GetString()));
        }
        r["cameras"] = JsValue(cams);
        r["materials"] = JsValue(mats);
    }

    // An unsolicited message on the app channel: it carries "event" and never "re".
    void Phase(char const *name, JsObject e, double ms)
    {
        e["event"] = JsValue(std::string(name));
        e["ms"] = JsValue(ms);
        Reply(e);
        waitSample = true;
        phaseT0 = Clock::now();
        Log("event %s %.0f ms", name, ms);
    }

    UsdGeomCamera SceneCamera(std::string const &path) const
    {
        if (path.empty() || !SdfPath::IsValidPathString(path)) return UsdGeomCamera();
        return UsdGeomCamera(host->Stage()->GetPrimAtPath(SdfPath(path)));
    }

    // The free manipulator takes the scene camera's world transform and the vertical fov it shows in this viewport
    // (Hydra conforms a scene camera's window to the viewport with CameraUtilFit). Roll is dropped (stage up axis kept).
    bool SeedFreeCamera(std::string const &path)
    {
        UsdGeomCamera const uc = SceneCamera(path);
        if (!uc) return false;
        GfCamera gc = uc.GetCamera(host->Time());
        CameraUtilConformWindow(&gc, CameraUtilFit, (double)surf->Width() / std::max(surf->Height(), 1u));
        cam.Init(gc.GetTransform(), gc.GetFieldOfView(GfCamera::FOVVertical), host->StageBounds(), zUp);
        return true;
    }

    // Leaving a scene camera for the free one: the free camera starts where the scene camera was.
    void UseFreeCamera()
    {
        if (!freeCam && !SeedFreeCamera(sceneCam)) Log("scene camera %s is gone; the free camera keeps its pose", sceneCam.c_str());
        freeCam = true;
        sceneCam.clear();
    }

    // `why` by reference: the call that fills it may be evaluated after this argument.
    static void Require(bool ok, std::string const &why) { if (!ok) throw std::runtime_error(why); }

    // Switches to `id`, or with `recreate` builds the current renderer again with `initial` settings.
    double SwitchRenderer(TfToken const &id, bool recreate = false, HdRenderSettingsMap const &initial = {})
    {
        auto t0 = Clock::now();
        const bool was = host->GetRenderer() == id && !recreate;
        host->SetViewportSize((int)surf->Width(), (int)surf->Height());
        Require(recreate ? host->RecreateRenderer(initial) : host->SetRenderer(id), "cannot build the renderer " + id.GetString());
        if (freeCam) ApplyCamera();  // the core keeps a scene camera across the rebuild
        MarkChange("renderer", hvp::WallClockUs());
        stamp.active = false;  // a switch reports its own times (rebuildMs, renderer-ready)
        const double ms = Ms(Clock::now() - t0);
        if (!was) { JsObject e; e["renderer"] = JsValue(host->GetRenderer().GetString()); Phase("renderer-ready", e, ms); }
        return ms;
    }

    // ---- control messages (JSON on the app channel)
    void Reply(JsObject const &r) { std::string const s = JsWriteToString(Finite(JsValue(r))); surf->SendApp(s.data(), s.size()); }
    static void Fail(JsObject &r, std::string const &why) { r["ok"] = JsValue(false); r["error"] = JsValue(why); }

    // A new root layer, same renderer.
    void OnOpen(JsObject const &m, JsObject &r, uint64_t recvUs)
    {
        auto it = m.find("scene");
        Require(it != m.end() && it->second.IsString(), "open needs scene: a path, or \"\" for an empty stage");
        const auto t0 = Clock::now();
        std::string why;
        if (!host->OpenStage(it->second.GetString(), &why)) Fail(r, why);
        else {
            const double ms = Ms(Clock::now() - t0);
            o.scene = it->second.GetString();
            o.camera = StrOf(m, "camera");
            UseStartTime();
            StartCamera();
            ApplyCamera();
            MarkChange("open", recvUs);
            JsObject e; e["scene"] = JsValue(o.scene);
            Phase("stage-opened", e, ms);
            r["openMs"] = JsValue(ms);
            StageInfo(r);
        }
    }

    // The viewport's image to a file.
    void OnSave(JsObject const &m, JsObject &r)
    {
        const auto t0 = Clock::now();
        std::string const path = StrOf(m, "path"), aovName = StrOf(m, "aov", "color");
        std::string fmt = StrOf(m, "format");
        if (fmt.empty()) { fmt = fs::path(path).extension().string(); if (!fmt.empty()) fmt.erase(0, 1); }
        for (char &c : fmt) c = (char)std::tolower((unsigned char)c);
        Require(!path.empty() && fs::path(path).is_absolute(), "save needs an absolute path");
        if (fmt == "jpeg") fmt = "jpg";
        Require(fmt == "exr" || fmt == "png" || fmt == "jpg", "save format is exr, png or jpg");
        HostImage img;
        std::string why;
        host->MakeCurrent();
        if (fmt == "exr") {
            // The AOV's render buffer before colour correction: linear float for colour.
            Require(host->ReadRenderBuffer(TfToken(aovName), img, &why), why);
            WriteFloatImage(path, fmt, img.rgba, img.width, img.height, img.channels);
        } else {
            // The displayed image after the display transform, without the host's selection outline.
            Require(aovName == aov, fmt + " saves the displayed AOV (" + aov + ")");
            // A PNG of the colour keeps its alpha, so its colour is drawn again with the display transform
            // on the straight colour. Every other picture is opaque, as it shows over black.
            const bool alpha = fmt == "png" && aovName == "color";
            {
                // Set back, and the window's picture drawn again, also when drawing or reading throws.
                struct Restore {
                    HydraHost *h;
                    ~Restore() { if (h) { h->straightForFile = false; try { h->Render(); } catch (...) {} } }
                } const restore{alpha ? host.get() : nullptr};
                if (alpha) { host->straightForFile = true; host->Render(); }
                Require(host->ReadTexture(host->RawColorTexture(), img), "no frame rendered yet");
            }
            if (alpha) Unpremultiply(img.rgba);
            else MakeOpaque(img.rgba);
            WriteUnorm8Image(path, fmt, img.rgba, img.width, img.height, img.channels);
        }
        r["path"] = JsValue(path);
        r["format"] = JsValue(fmt);
        r["aov"] = JsValue(aovName);
        r["width"] = JsValue(img.width);
        r["height"] = JsValue(img.height);
        r["channels"] = JsValue(img.channels);
        r["ms"] = JsValue(Ms(Clock::now() - t0));
    }

    // The current renderer built again.
    void OnRenderer(JsObject const &m, JsObject &r)
    {
        Require(!host->GetRenderer().IsEmpty(), "no renderer to re-create");
        std::map<TfToken, VtValue> defaults;
        for (auto const &d : host->RenderSettingDescriptors()) defaults[d.key] = d.defaultValue;
        HdRenderSettingsMap init;
        JsArray skipped;
        if (Has(m, "settings"))
            for (auto const &kv : ObjOf(m.at("settings"))) {
                auto d = defaults.find(TfToken(kv.first));
                VtValue const val = VtOfJson(kv.second, d != defaults.end() ? d->second : VtValue());
                if (val.IsEmpty()) skipped.push_back(JsValue(kv.first));
                else init[TfToken(kv.first)] = val;
            }
        r["rebuildMs"] = JsValue(SwitchRenderer(host->GetRenderer(), true, init));
        r["renderer"] = JsValue(host->GetRenderer().GetString());
        if (!skipped.empty()) r["skipped"] = JsValue(skipped);  // values that are not JSON scalars
    }

    // What the view shows, and from where.
    void OnViewport(JsObject const &m, JsObject &r, uint64_t recvUs)
    {
        if (Has(m, "renderer")) {
            TfToken id = Resolve(StrOf(m, "renderer"));
            if (id.IsEmpty()) Fail(r, "unknown renderer");
            else r["rebuildMs"] = JsValue(SwitchRenderer(id));
        }
        if (Has(m, "headlight")) {
            o.headlight = BoolOf(m, "headlight", false);
            if (o.headlight) PlaceHeadlight();
            else host->SetHostLights({});
            MarkChange("light", recvUs);
        }
        if (Has(m, "select")) {  // selection paths, [] clears
            SdfPathVector sel;
            if (!PathsOf(m.at("select"), &sel)) Fail(r, "select needs a list of prim paths");
            else { host->SetSelection(sel); MarkChange("select", recvUs); }
        }
        GfVec4f color;
        if (Has(m, "selectionColor") && ColorOf(m.at("selectionColor"), &color)) { host->SetSelectionColor(color); MarkChange("select", recvUs); }
        if (Has(m, "aov")) { aov = StrOf(m, "aov"); host->SetDisplayedAov(TfToken(aov)); MarkChange("aov", recvUs); }
        if (Has(m, "clear") && ColorOf(m.at("clear"), &color)) { host->SetColorClearValue(color); MarkChange("clear", recvUs); }  // of the colour AOV
        if (Has(m, "pause")) {
            bool p = BoolOf(m, "pause", false);
            r["pauseOk"] = JsValue(p ? host->Pause() : host->Resume());
            if (!p) MarkChange("resume", recvUs);
        }
        if (Has(m, "display")) {
            JsObject const &d = ObjOf(m.at("display"));
            TfToken mode(StrOf(d, "mode", "sRGB"));
            std::vector<TfToken> const &modes = HdxColorCorrectionTokens->allTokens;
            std::string why;
            // An openColorIO transform the task cannot apply falls back to sRGB instead of a black frame.
            OcioShown shown;
            bool const known = std::find(modes.begin(), modes.end(), mode) != modes.end();
            if (!known) Fail(r, "unknown display mode " + mode.GetString());
            else if (mode == HdxColorCorrectionTokens->openColorIO && !OcioShow(StrOf(d, "config"), StrOf(d, "display"), StrOf(d, "view"), StrOf(d, "colorspace"), &shown, &why)) {
                host->SetDisplayTransform(HdxColorCorrectionTokens->sRGB);
                r["displayError"] = JsValue(why);
            } else {
                host->SetDisplayTransform(mode, StrOf(d, "display"), StrOf(d, "view"), StrOf(d, "colorspace"), StrOf(d, "config"));
            }
            r["displayMode"] = JsValue(host->DisplayMode().GetString());
            if (known) MarkChange("display", recvUs);
        }
        if (Has(m, "camera")) {
            std::string c = StrOf(m, "camera");
            if (c == "free") { UseFreeCamera(); ApplyCamera(); MarkChange("cam", recvUs); }
            else if (!SceneCamera(c)) Fail(r, "no camera at " + c);
            else { freeCam = false; sceneCam = c; host->SetSceneCamera(SdfPath(c)); PlaceHeadlight(); MarkChange("cam", recvUs); }
        }
        if (BoolOf(m, "frameAll", false)) { UseFreeCamera(); cam.FrameAll(host->StageBounds()); ApplyCamera(); MarkChange("cam", recvUs); }
        if (BoolOf(m, "home", false)) { StartCamera(); ApplyCamera(); MarkChange("cam", recvUs); }
        if (Has(m, "freeCamera")) {  // an object sets the pose; any value asks for it
            if (m.at("freeCamera").IsObject()) {
                CameraPose pose;
                if (!PoseOfJson(m.at("freeCamera"), &pose)) Fail(r, "bad freeCamera");
                else { UseFreeCamera(); cam.SetPose(pose); ApplyCamera(); MarkChange("cam", recvUs); }
            }
            if (freeCam) r["freeCamera"] = JsOfPose(cam.Pose());
        }
        r["camera"] = JsValue(freeCam ? std::string("free") : sceneCam);
        r["renderer"] = JsValue(host->GetRenderer().GetString());
    }

    // What is at a pixel.
    void OnPick(JsObject const &m, JsObject &r)
    {
        auto pixel = [&](char const *k) {
            double v = 0;
            if (Has(m, k)) NumberOf(m.at(k), &v);
            return (int)std::clamp(v, -1.0, 1e6);
        };
        HydraHost::PickResult pr = host->Pick(pixel("x"), pixel("y"));
        changed = true;  // the pick pass used the renderer's tasks; draw the next frame fresh
        r["hit"] = JsValue(pr.hit);
        if (pr.hit) {
            r["path"] = JsValue(pr.prim.GetString());
            r["point"] = JsVec(pr.point);
        }
    }

    // A colour config's displays and views.
    void OnViews(JsObject const &m, JsObject &r)
    {
        OcioViewList list;
        std::string why;
        if (!OcioViews(StrOf(m, "config"), &list, &why)) Fail(r, why);
        JsArray ds;
        for (OcioViewNames const &od : list.displays) {
            JsArray vs;
            for (std::string const &name : od.views) vs.push_back(JsValue(name));
            JsObject e; e["name"] = JsValue(od.name); e["defaultView"] = JsValue(od.defaultView); e["views"] = JsValue(vs); ds.push_back(JsValue(e));
        }
        r["defaultDisplay"] = JsValue(list.defaultDisplay);
        r["displays"] = JsValue(ds);
    }

    // What the host and its renderer offer.
    void OnDiscover(JsObject const &m, JsObject &r)
    {
        JsArray rs;
        for (RendererInfo const &ri : host->ListRenderers()) {
            JsObject e; e["id"] = JsValue(ri.id.GetString()); e["name"] = JsValue(ri.displayName); rs.push_back(JsValue(e));
        }
        r["renderers"] = JsValue(rs);
        r["current"] = JsValue(host->GetRenderer().GetString());
        r["protocol"] = JsValue(kAppProtocol);
        r["usdVersion"] = JsValue(PXR_VERSION);  // the OpenUSD this host was built with, 2611 for 26.11
        r["ocioConfig"] = JsValue(OcioConfigName());  // openColorIO display transforms need it (HdxColorCorrectionTask)
        JsArray ods;
        for (OcioDisplay const &od : OcioDisplays(StrOf(m, "colorspace"))) {
            JsArray vs;
            for (OcioView const &ov : od.views) {
                JsObject e; e["name"] = JsValue(ov.name); e["usable"] = JsValue(ov.usable);
                if (!ov.why.empty()) e["why"] = JsValue(ov.why);
                vs.push_back(JsValue(e));
            }
            JsObject e; e["name"] = JsValue(od.name); e["views"] = JsValue(vs); ods.push_back(JsValue(e));
        }
        r["ocioDisplays"] = JsValue(ods);
        JsArray ss;
        for (auto const &d : host->RenderSettingDescriptors()) {
            JsObject e; e["key"] = JsValue(d.key.GetString()); e["name"] = JsValue(d.name);
            e["default"] = JsValue(TfStringify(d.defaultValue));
            e["type"] = JsValue(d.defaultValue.GetTypeName());
            bool ok = false; JsValue jv = JsOfValue(d.defaultValue, &ok);
            if (ok) e["value"] = jv;  // typed default, when it maps to JSON
            ss.push_back(JsValue(e));
        }
        r["settings"] = JsValue(ss);
        // settingValues: current values of keys the app names (declared or not), read-only pass-through.
        if (m.count("settingValues") && m.at("settingValues").IsArray()) {
            JsObject sv;
            for (JsValue const &k : m.at("settingValues").GetJsArray()) {
                if (!k.IsString()) continue;
                bool ok = false; JsValue jv = JsOfValue(host->GetRenderSetting(TfToken(k.GetString())), &ok);
                if (ok) sv[k.GetString()] = jv;
            }
            r["settingValues"] = JsValue(sv);
        }
        std::vector<TfToken> extra;
        if (m.count("aovCandidates") && m.at("aovCandidates").IsArray())
            for (JsValue const &c : m.at("aovCandidates").GetJsArray()) if (c.IsString()) extra.push_back(TfToken(c.GetString()));
        JsArray as;
        for (TfToken const &t : host->AovNames(extra)) as.push_back(JsValue(t.GetString()));
        r["aovs"] = JsValue(as);
        JsArray cs;
        for (auto const &c : host->CommandDescriptors()) {
            JsObject e; e["name"] = JsValue(c.commandName.GetString()); e["description"] = JsValue(c.commandDescription); cs.push_back(JsValue(e));
        }
        r["commands"] = JsValue(cs);
    }

    // A command of the renderer.
    void OnInvoke(JsObject const &m, JsObject &r)
    {
        HdCommandArgs args;
        if (m.count("args"))
            for (auto const &kv : ObjOf(m.at("args"))) {
                VtValue const a = VtOfJson(kv.second, {});
                if (!a.IsEmpty()) args[TfToken(kv.first)] = a;
            }
        if (!host->Invoke(TfToken(StrOf(m, "command")), args)) Fail(r, "the renderer did not run the command");
    }

    // Measurements since the start.
    void OnStats(JsObject &r)
    {
        hvp::Stats s = surf->GetStats();
        r["processCpuMs"] = JsValue(s.processCpuMs);
        r["presented"] = JsValue((int64_t)s.presented);
        r["acquireMisses"] = JsValue((int64_t)s.acquireMisses);
        r["renders"] = JsValue((int64_t)nRender);
        r["cpuMode"] = JsValue(s.cpuMode);
        r["bridgeFrames"] = JsValue((int64_t)nBridge);
        r["cpuPathFrames"] = JsValue((int64_t)nCpuFrames);
        r["bridgeMsMean"] = JsValue(nBridge ? sumBridge / nBridge : 0.0);
        r["blitMsMean"] = JsValue(nBridge ? sumBlit / nBridge : 0.0);
        r["executeMsMean"] = JsValue(nRender ? sumExec / nRender : 0.0);
        r["gpuWaitMsMean"] = JsValue(s.gpuWaitMsMean);
#ifdef _WIN32
        r["interop"] = JsValue(bridge && bridge->InteropOk());
#elif defined(__APPLE__)
        r["interop"] = JsValue(surfaceBridge && surfaceBridge->Error().empty() && !s.cpuMode);
#else
        r["interop"] = JsValue(!s.cpuMode);
#endif
        r["gpuGl"] = JsValue(host->GlInfo());
        VtDictionary const rs = host->RenderStats();
        r["renderStats"] = JsValue(TfStringify(rs));  // opaque, forwarded whole
        r["renderStatsJson"] = JsValue(JsOfDictionary(rs));  // the same dictionary, JSON-representable entries only
    }

    void HandleApp(std::vector<uint8_t> const &bytes, uint64_t recvUs)
    {
        JsParseError err;
        JsValue v = JsParseString(std::string(bytes.begin(), bytes.end()), &err);
        if (!v.IsObject()) { Log("bad app message"); return; }
        JsObject const &m = ObjOf(v);
        JsObject r;
        r["re"] = JsValue(m.count("id") ? m.at("id") : JsValue());
        std::string op = StrOf(m, "op");
        r["op"] = JsValue(op);
        r["ok"] = JsValue(true);
        try {
            if (op == "usda") {
                if (!host->ApplyUsda(StrOf(m, "text"), StrOf(m, "slot", "user"))) Fail(r, "the text cannot be read as a USD layer");
                MarkChange("edit", recvUs);
            } else if (op == "usda-clear") {
                host->ClearUsda(StrOf(m, "slot", "user"));
                MarkChange("edit", recvUs);
            }
            else if (op == "open") OnOpen(m, r, recvUs);
            else if (op == "query") StageInfo(r);
            else if (op == "save") OnSave(m, r);
            else if (op == "renderer") OnRenderer(m, r);
            else if (op == "viewport") OnViewport(m, r, recvUs);
            else if (op == "pick") OnPick(m, r);
            else if (op == "views") OnViews(m, r);
            else if (op == "discover") OnDiscover(m, r);
            else if (op == "invoke") OnInvoke(m, r);
            else if (op == "stats") OnStats(r);
            else if (op != "ping") Fail(r, "unknown op");  // the reply to a ping shows that this loop runs
        } catch (std::exception const &e) { Fail(r, e.what()); }
        r["rev"] = JsValue((uint64_t)rev);  // frames with rv >= rev were executed after this message
        Reply(r);
    }

    // ---- input
    void HandleInput(hvp::Event const &ev)
    {
        if (ev.inputKind == hvp::InputKind::KeyDown && (ev.key[0] == 'f' || ev.key[0] == 'F') && ev.key[1] == 0) {
            UseFreeCamera();
            cam.FrameAll(host->StageBounds());
            ApplyCamera();
            MarkChange("cam", hvp::WallClockUs());
            return;
        }
        if (cam.Handle(ev, (int)surf->Height(), surf->Dpr()) && freeCam) {
            ApplyCamera();
            MarkChange("cam", hvp::WallClockUs());
        }
    }

    // ---- frame
    bool PresentFrame(double execMs)
    {
        HgiTextureHandle tex = host->ColorTexture();
        int tw = 0, th = 0;
        if (!ViewportBridge::Size(tex, &tw, &th)) return false;
        // CPU mode: the readback rows go straight to the main process, with no copy into a slot.
        const bool direct = surf->CpuMode();
        hvp::Slot slot;
        if (!direct && !surf->AcquireSlot(&slot)) return false;
        const uint32_t sw = direct ? surf->Width() : slot.width, sh = direct ? surf->Height() : slot.height;
        if ((uint32_t)tw != sw || (uint32_t)th != sh) {  // resize in flight
            if (!direct) surf->Cancel(slot);
            return false;
        }
        const auto tb = Clock::now();
        BridgeTiming bt;
        hvp::PresentInfo info;
        bool ok = false, viaBridge = false;
#ifdef _WIN32
        if (!direct && bridge && bridge->InteropOk()) {
            host->MakeCurrent();
            ok = viaBridge = bridge->CopyToSlot(tex, slot.texture, o.syncTiming, &bt);
        }
#elif defined(__APPLE__)
        IOSurfaceRef const picture = direct ? nullptr : pictures.Picture(slot);
        if (picture && surfaceBridge) ok = viaBridge = surfaceBridge->Copy(tex, picture, &bt);
#elif defined(HOST_SHARES_PICTURES)
        if (!direct && !slot.pixels) {
            UniqueFd fence;
            std::string why;
            if (!pictures.Copy(unsigned(tex->GetRawResource()), slot, &fence, &why)) {
                surf->Cancel(slot);
                surf->StopSharing(why);
                return false;
            }
            info.fence = fence.Release();
            bt.blitMs = Ms(Clock::now() - tb);
            ok = viaBridge = true;
        }
#endif
        auto upload = [&](std::vector<uint8_t> const &rows, int w, int h) {
#ifdef __APPLE__
            if (picture) return SurfaceBridge::Upload(rows.data(), (uint32_t)w, (uint32_t)h, picture);
#endif
            (void)h;
            return surf->UploadCpu(slot, rows.data(), (size_t)w * 4, hvp::PixelFormat::Rgba8);
        };
        std::vector<uint8_t> px;
        if (!ok) {
            int w = 0, h = 0;
            ok = ViewportBridge::ReadBack(host->GetHgi(), tex, &px, &w, &h) &&
                 (direct ? w == tw && h == th : upload(px, w, h));
            if (ok) ++nCpuFrames;
        }
        const double brMs = Ms(Clock::now() - tb);
        if (!ok) {
            if (!direct) surf->Cancel(slot);
            if (!copyFailed) Log("frame copy failed");
            copyFailed = true;
            return false;
        }
        copyFailed = false;
        if (viaBridge) { ++nBridge; sumBridge += brMs; sumBlit += bt.blitMs; }

        bool carry = stamp.active && execRev >= stamp.rev;
        double pd = 0;
        VtDictionary const stats = host->RenderStats();
        const bool hasPd = Progress(stats, host->GetRenderSetting(HdRenderSettingsTokens->convergedSamplesPerPixel), &pd);
        JsObject meta;
        meta["r"] = JsValue(host->GetRenderer().GetString());
        meta["aov"] = JsValue(aov);
        meta["conv"] = JsValue(converged ? 1 : 0);
        meta["fr"] = JsValue((uint64_t)frame);
        meta["in"] = JsValue((uint64_t)(carry ? stamp.us : 0));
        meta["k"] = JsValue(carry ? stamp.kind : std::string());
        meta["ex"] = JsValue(execMs);
        meta["br"] = JsValue(brMs);
        meta["bl"] = JsValue(bt.blitMs);
        meta["via"] = JsValue(std::string(viaBridge ? "interop" : "cpu"));
        meta["rv"] = JsValue((uint64_t)execRev);
        if (hasPd) meta["pd"] = JsValue(pd);
        // buf: the render buffer size; stats: the delegate's GetRenderStats(), JSON-representable entries, keys as is.
        meta["buf"] = JsValue(JsArray{JsValue(host->Width()), JsValue(host->Height())});
        meta["stats"] = JsValue(JsOfDictionary(stats));
        info.frame = frame++;
        info.bottomUp = true;  // on every Hgi backend: Metal and Vulkan set their viewport so that rows follow GL
        info.metadata = JsWriteToString(Finite(JsValue(meta)));
        if (direct) surf->PresentPixels(px.data(), (size_t)tw * 4, hvp::PixelFormat::Rgba8, info);
        else surf->Present(slot, info);
        // A frame that shows samples: progress above 0, converged, or a delegate that reports no progress.
        if (waitSample && (converged || !hasPd || pd > 0)) {
            waitSample = false;
            JsObject e;
            e["event"] = JsValue(std::string("first-sample"));
            e["renderer"] = JsValue(host->GetRenderer().GetString());
            e["fr"] = JsValue((uint64_t)info.frame);
            e["rv"] = JsValue((uint64_t)execRev);
            e["ms"] = JsValue(Ms(Clock::now() - phaseT0));
            Reply(e);
        }
        if (carry) stamp.active = false;
        return true;
    }

    void Run()
    {
        TfToken id = Resolve(o.renderer);
        if (id.IsEmpty()) throw std::runtime_error("no renderer matching " + o.renderer);
        double ms = SwitchRenderer(id);
        Log("renderer %s ready in %.0f ms (hgi %s)", id.GetText(), ms, host->HgiApi().c_str());
        HostThreadPriority priority;
        // Waits in milliseconds. An event ends them; the idle one has a limit because the hidden window's messages wait
        // for this loop too.
        constexpr uint32_t kIdleMs = 250, kRetryMs = 5;
        constexpr int kMaxCredit = 2;  // the main process shows one frame while the next one is drawn
        // A frame that is due but held (window hidden or no ready credit): logged once it lasts 1 s, and on release.
        Clock::time_point heldSince{};
        bool heldLogged = false;
        uint32_t rest = 0;  // before the next frame
        while (running) {
#ifdef _WIN32
            // The hidden GL window gets the messages that programs send to every window; their sender waits for the answer.
            for (MSG msg; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&msg);
#endif
            const bool needs = changed || !converged;
            priority.Set(visible && needs);
            // Without a ready credit nothing can be shown until an event arrives, so block on the event queue.
            uint32_t wait = (!visible || !needs || credit <= 0) ? kIdleMs : rest;
            hvp::Event ev;
            while (surf->PollEvent(&ev, wait)) {
                wait = 0;
                const uint64_t us = hvp::WallClockUs();
                switch (ev.type) {
                case hvp::EventType::Shutdown: Log("shutdown: %s", ev.reason.c_str()); running = false; exitCode = ev.exitCode; break;
                case hvp::EventType::Visibility:
                    if (visible != ev.visible) Log("visible %d credit %d", ev.visible ? 1 : 0, credit);
                    visible = ev.visible;
                    if (visible) { credit = std::max(credit, 1); changed = true; }
                    break;
                case hvp::EventType::Ready: credit = std::min(credit + 1, kMaxCredit); break;
                case hvp::EventType::Resize:
                    // The pool keeps its old size when the new one cannot be allocated: the app is told.
                    if (surf->Width() != ev.width || surf->Height() != ev.height) {
                        JsObject e;
                        e["event"] = JsValue("resize-failed"); e["width"] = JsValue((int)ev.width); e["height"] = JsValue((int)ev.height);
                        Reply(e);
                        Log("cannot allocate %u x %u", (unsigned)ev.width, (unsigned)ev.height);
                    }
                    host->SetViewportSize((int)surf->Width(), (int)surf->Height());
                    if (freeCam) ApplyCamera();
                    MarkChange("resize", us); stamp.active = false;
                    credit = std::max(credit, 1);
                    break;
                case hvp::EventType::ModeChanged:
                    Log("frames %s%s%s", ev.cpuMode ? "through memory" : "on the graphics card", ev.reason.empty() ? "" : ": ", ev.reason.c_str());
                    credit = std::max(credit, 1);
                    changed = true;
                    break;
                case hvp::EventType::App: HandleApp(ev.app, us); break;
                case hvp::EventType::Input: HandleInput(ev); break;
                default: break;
                }
            }
            if (!running) break;
            const bool held = (changed || !converged) && (!visible || credit <= 0);
            if (held && heldSince == Clock::time_point{}) heldSince = Clock::now();
            if (held && !heldLogged && Clock::now() - heldSince >= std::chrono::seconds(1)) {
                heldLogged = true;
                Log("frame held: visible %d credit %d", visible ? 1 : 0, credit);
            }
            if (!held && heldSince != Clock::time_point{}) {
                if (heldLogged) Log("frame released after %.0f ms: visible %d credit %d", Ms(Clock::now() - heldSince), visible ? 1 : 0, credit);
                heldSince = {};
                heldLogged = false;
            }
            if (!visible || credit <= 0 || !(changed || !converged)) continue;

            changed = false;
            execRev = rev;
            // The first frame after a rest too: its event came after the check above.
            priority.Set(true);
            const auto t0 = Clock::now();
            host->Render();
            const double exMs = Ms(Clock::now() - t0);
            ++nRender; sumExec += exMs;
            // Every executed frame is shown while the picture refines (the ready messages pace it), and the converged one.
            converged = host->Converged();
            if (PresentFrame(exMs)) { --credit; rest = 0; }
            else {
                // Tried again after a rest. A slot comes back soon, a missing renderer does not: each rest is twice as long.
                changed = true;
                rest = std::clamp(2 * rest, kRetryMs, kIdleMs);
            }
        }
    }

    // The end, also after an error. No GPU work may be left when the process goes, and what the main process
    // shares goes before the context it was drawn in.
    void Close()
    {
        if (!surf) return;
        hvp::BeginShutdown(surface.shutdownLimits);
        if (host) {
            hvp::ShutdownStep("stop the render", [&] { host->StopRender(); });
            hvp::ShutdownStep("finish the drawing", [&] { host->FinishDrawing(); });
        }
        hvp::ShutdownStep("finish the copies", [&] { Require(surf->WaitGpuIdle(), "the graphics device is lost"); });
        hvp::ShutdownStep("let go of the shared picture", [&] {
#ifdef _WIN32
            bridge.reset();  // deletes GL objects and the interop device: the context is current
#elif defined(__APPLE__)
            surfaceBridge.reset();
#endif
            surf->ReleaseFrames();
#ifdef HOST_SHARES_PICTURES
            pictures.Close();
#endif
        });
        if (host) {
            hvp::ShutdownStep("release the renderer", [&] { host->Close(); }, &hvp::ShutdownLimits::rendererMs);
            hvp::ShutdownStep("release the graphics context", [&] { host.reset(); });
        }
        hvp::ShutdownStep("close the connection", [&] { surf.reset(); });
    }
};

int main(int argc, char **argv)
{
    std::vector<std::string> const args(argv + 1, argv + argc);
    auto given = [&](char const *option) { return std::find(args.begin(), args.end(), option) != args.end(); };
    if (args.empty() || given("--help")) {
        std::fputs(kHelp, args.empty() ? stderr : stdout);
        return args.empty() ? kExitError : 0;
    }
    // A renderer such as PrismRT destroys its GPU device on a thread of its own, which the end of the process would cut
    // off. With this, PrismRT's release waits for it.
#ifdef _WIN32
    if (!std::getenv("PRISM_GPU_BACKGROUND_TEARDOWN")) _putenv_s("PRISM_GPU_BACKGROUND_TEARDOWN", "0");
#else
    setenv("PRISM_GPU_BACKGROUND_TEARDOWN", "0", 0);
#endif
    App app;
    int code = hvp::kExitQuit;
    try {
        Opts &o = app.o;
        if (given("--list-renderers")) {
            for (RendererInfo const &r : HydraHost::ListRenderers()) std::printf("%s\t%s\n", r.id.GetText(), r.displayName.c_str());
            return 0;
        }
        std::string err;
        if (!hvp::ParseCommandLine(argc, argv, &app.surface, &err)) throw std::runtime_error(err);
        app.surface.alpha = app.surface.alphaAsked;  // see HydraHost::straightAlpha
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            auto next = [&]() { if (i + 1 >= argc) throw std::runtime_error("missing value for " + a); return std::string(argv[++i]); };
            auto pair = [&](char const *form) {
                std::string const s = next();
                size_t const eq = s.find('=');
                if (eq == std::string::npos || eq == 0) throw std::runtime_error(a + " needs " + form);
                return std::make_pair(s.substr(0, eq), s.substr(eq + 1));
            };
            if (a == "--renderer") o.renderer = next();
            else if (a == "--scene") o.scene = next();
            else if (a == "--camera") o.camera = next();
            else if (a == "--usda") o.slots.push_back(pair("<slot>=<file>"));
            else if (a == "--setting") o.settings.push_back(pair("<name>=<value>"));
            else if (a == "--headlight") o.headlight = true;
            else if (a == "--no-interop") o.noInterop = true;
            else if (a == "--sync-timing") o.syncTiming = true;
            else if (a.rfind("--hvp-", 0) == 0) ++i;  // consumed by ParseCommandLine
        }
        if (o.renderer.empty()) throw std::runtime_error("--renderer <plugin id> is required (see --list-renderers)");

#ifdef __APPLE__
        app.surface.buffers = &app.pictures;
#elif defined(HOST_SHARES_PICTURES)
        if (!o.noInterop) app.surface.buffers = &app.pictures;
#endif
        app.surf = hvp::Surface::Create(app.surface, &err);  // first: the main process waits for the hello
        if (!app.surf) { std::fprintf(stderr, "surface: %s\n", err.c_str()); hvp::EndProcess(hvp::kExitNoSurface); }
        Log("surface on %s, %ux%u", app.surf->AdapterName().c_str(), app.surf->Width(), app.surf->Height());
        app.MakeContext();
#ifdef _WIN32
        if (!o.noInterop) app.bridge = std::make_unique<ViewportBridge>(app.surf->Device(), app.surf->Context());
        Log("gl %s | interop %s", app.host->GlInfo().c_str(), app.bridge && app.bridge->InteropOk() ? "yes" : "no (readback path)");
#elif defined(__APPLE__)
        if (!o.noInterop) app.surfaceBridge = std::make_unique<SurfaceBridge>(app.host->GetHgi());
        Log("gl %s | frames %s | copy %s", app.host->GlInfo().c_str(), app.surf->CpuMode() ? "through memory" : "on the graphics card",
            !app.surfaceBridge ? "with the processor" : app.surfaceBridge->Error().empty() ? "with Metal" : app.surfaceBridge->Error().c_str());
#else
        Log("gl %s | %s", app.host->GlInfo().c_str(), app.surf->CpuMode() ? "readback path" : "shared pictures");
#endif
        app.Setup();
        app.Run();
        code = app.exitCode;
    } catch (GlContextError const &e) {
        std::fprintf(stderr, "OpenGL: %s\n", e.what());
        code = kExitNoOpenGl;
    } catch (std::exception const &e) {
        std::fprintf(stderr, "ERROR: %s\n", e.what());
        code = kExitError;
    }
    app.Close();
    hvp::EndProcess(code);
}
