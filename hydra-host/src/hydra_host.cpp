#include "hydra_host.h"
#include "ocio_check.h"
#include "texture_bytes.h"

#include <pxr/base/gf/camera.h>
#include <pxr/base/gf/frustum.h>
#include <pxr/base/gf/half.h>
#include <pxr/base/tf/diagnostic.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/cameraUtil/conformWindow.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/renderBuffer.h>
#include <pxr/imaging/hd/rendererCreateArgsSchema.h>
#include <pxr/imaging/hd/rendererPlugin.h>
#include <pxr/imaging/hd/rendererPluginRegistry.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/rprimCollection.h>
#include <pxr/imaging/hd/sceneIndexPluginRegistry.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hdx/colorCorrectionTask.h>
#include <pxr/imaging/hdx/pickTask.h>
#include <pxr/imaging/hdx/renderSetupTask.h>
#include <pxr/imaging/hdx/tokens.h>
#include <pxr/imaging/hgi/shaderFunctionDesc.h>
#include <pxr/imaging/hgi/texture.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/ar/resolverContextBinder.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/usd/editContext.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usdGeom/bboxCache.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usdImaging/usdImaging/sceneIndexCreateArgsSchema.h>

#include <algorithm>
#include <cstring>
#include <set>
#include <stdexcept>

PXR_NAMESPACE_USING_DIRECTIVE

HydraHost::HydraHost(std::string const &viewportId) : _viewportId(viewportId)
{
    _gl.MakeCurrent();
    // Hydra always gets an Hgi (gpuEnabled), even when the output is read back to CPU.
    _hgi = Hgi::CreatePlatformDefaultHgi();
    if (!_hgi) throw std::runtime_error("Hgi::CreatePlatformDefaultHgi failed");
    _ccMode = HdxColorCorrectionTokens->sRGB;
}

HydraHost::~HydraHost() { Close(); }

void HydraHost::StopRender()
{
    _gl.MakeCurrent();
    if (_rc) _rc->Stop(true);
}

void HydraHost::Close()
{
    if (!_hgi) return;
    _gl.MakeCurrent();
    Teardown();
    _slots.clear();
    _retiredStage.Reset();
    _stage.Reset();
    _hgi.reset();
}

bool HydraHost::OpenStage(std::string const &url, std::string *error)
{
    _gl.MakeCurrent();
    // Same resolver context as UsdStage::Open(path); the session layer is reused, so slot sublayers stay composed.
    ArResolverContext const ctx = url.empty() ? ArResolverContext() : ArGetResolver().CreateDefaultContextForAsset(url);
    SdfLayerRefPtr root;
    {
        ArResolverContextBinder bind(ctx);
        root = url.empty() ? SdfLayer::CreateAnonymous("empty.usda") : SdfLayer::FindOrOpen(url);
    }
    if (!root) { if (error) *error = "cannot open " + url; return false; }
    UsdStageRefPtr stage = _stage ? UsdStage::Open(root, _stage->GetSessionLayer(), ctx) : UsdStage::Open(root, ctx);
    if (!stage) { if (error) *error = "cannot compose " + url; return false; }
    if (_touch) _touch->Clear();  // invalidation opinions were for the old stage's materials
    // Hydra may still read removed prims while it processes the swap: the old stage lives until the next Execute.
    _retiredStage = _stage;
    _stage = stage;
    _sceneRangeStale = true;
    _selected.clear();
    if (_usd) {
        _usd->ClearSelection();
        _usd->SetStage(_stage);
    }
    return true;
}

SdfPathVector HydraHost::PrimSpecPaths(SdfLayerHandle const &layer)
{
    SdfPathVector out;
    layer->Traverse(SdfPath::AbsoluteRootPath(), [&](SdfPath const &p) { if (p.IsPrimPath()) out.push_back(p); });
    return out;
}

// OpenUSD announces an edit below a Material (node graph input, nested node) with a locator that misses the node, so its
// material cache keeps the old value (repro/README.md). A change of a Material output is announced for the whole material
// and drops the cache. No renderer reads the custom data.
void HydraHost::TouchEditedMaterials(SdfPathVector const &specPaths)
{
    if (!_stage) return;
    std::set<SdfPath> materials;
    for (SdfPath const &sp : specPaths) {
        for (UsdPrim p = _stage->GetPrimAtPath(sp); p; p = p.GetParent())
            if (p.IsA<UsdShadeMaterial>()) {
                if (p.GetPath() != sp) materials.insert(p.GetPath());
                break;
            }
    }
    if (materials.empty()) return;
    if (!_touch) {
        _touch = SdfLayer::CreateAnonymous("material-invalidation.usda");
        _stage->GetSessionLayer()->GetSubLayerPaths().Insert(0, _touch->GetIdentifier());
    }
    UsdEditContext ctx(_stage, UsdEditTarget(_touch));
    ++_touchRev;
    for (SdfPath const &mp : materials)
        for (UsdShadeOutput const &out : UsdShadeMaterial(_stage->GetPrimAtPath(mp)).GetOutputs())
            out.GetAttr().SetCustomDataByKey(TfToken("hydraHostRevision"), VtValue(_touchRev));
}

bool HydraHost::ApplyUsda(std::string const &usda, std::string const &slot)
{
    if (!_stage) return false;
    SdfLayerRefPtr &layer = _slots[slot];
    if (!layer) {
        layer = SdfLayer::CreateAnonymous(slot + ".usda");
        _stage->GetSessionLayer()->GetSubLayerPaths().Insert(0, layer->GetIdentifier());
    }
    SdfPathVector touched = _slotSpecs[slot];
    const bool ok = layer->ImportFromString(usda);
    _slotSpecs[slot] = PrimSpecPaths(layer);
    touched.insert(touched.end(), _slotSpecs[slot].begin(), _slotSpecs[slot].end());
    TouchEditedMaterials(touched);
    _sceneRangeStale = true;
    return ok;
}

void HydraHost::ClearUsda(std::string const &slot)
{
    auto it = _slots.find(slot);
    if (it == _slots.end()) return;
    SdfPathVector touched = _slotSpecs[slot];
    it->second->Clear();
    _slotSpecs[slot].clear();
    TouchEditedMaterials(touched);
    _sceneRangeStale = true;
}

void HydraHost::SetActiveRenderSettingsPrim(SdfPath const &path)
{
    _settingsPrim = path;
    if (_globals) _globals->SetActiveRenderSettingsPrimPath(path);
}

void HydraHost::SetTime(UsdTimeCode t)
{
    _time = t;
    _sceneRangeStale = true;
    if (_usd) _usd->SetTime(t);
    if (_globals) _globals->SetCurrentFrame(t.GetValue());
}

GfRange3d HydraHost::StageBounds() const
{
    UsdGeomBBoxCache cache(_time, TfTokenVector{UsdGeomTokens->default_, UsdGeomTokens->render});
    return cache.ComputeWorldBound(_stage->GetPseudoRoot()).ComputeAlignedRange();
}

bool HydraHost::SetRenderer(TfToken const &rendererId)
{
    _gl.MakeCurrent();
    if (_renderer && _rendererId == rendererId) return true;
    Build(rendererId);
    return _renderer && _rendererId == rendererId;
}

bool HydraHost::RecreateRenderer(HdRenderSettingsMap const &initial)
{
    _gl.MakeCurrent();
    TfToken const id = _rendererId;  // Build clears _rendererId first
    if (id.IsEmpty()) return false;
    Build(id, initial);
    return bool(_renderer);
}

void HydraHost::Teardown()
{
    // Reverse of construction, as in UsdImagingGLEngine::_DestroyHydraObjects.
    _published = PXR_NS::HgiTextureHandle();
    _outline.reset();
    _alphaPass.reset();
    if (_alphaTex) _hgi->DestroyTexture(&_alphaTex);
    if (_straightTex) _hgi->DestroyTexture(&_straightTex);
    _aovPass.reset();
    if (_aovTex) _hgi->DestroyTexture(&_aovTex);
    if (_rc) _rc->Stop(true);
    _rc.reset();
    _renderer = nullptr;
    _terminal = nullptr;
    _globals = nullptr;
    _merging = nullptr;
    _usd = nullptr;
    _tc = TfNullPtr;
    _sel.reset();
    _mirrored.clear();
    _declaredSettings.clear();
}

void HydraHost::Build(TfToken const &rendererId, HdRenderSettingsMap const &initial)
{
    const HdRendererCreateArgsSchema createArgs(
        HdRendererCreateArgsSchema::Builder()
            .SetGpuEnabled(HdRetainedTypedSampledDataSource<bool>::New(true))
            .SetDrivers(HdRetainedContainerDataSource::New(
                HdRendererCreateArgsSchemaTokens->hgi,
                HdRetainedTypedSampledDataSource<Hgi *>::New(_hgi.get())))
            .Build());

    HdRendererPluginHandle plugin = HdRendererPluginRegistry::GetInstance().GetOrCreateRendererPlugin(rendererId);
    if (!plugin) { TF_RUNTIME_ERROR("Invalid renderer plugin id %s", rendererId.GetText()); return; }
    std::string why;
    if (!plugin->IsSupported(createArgs, &why)) {
        TF_RUNTIME_ERROR("Renderer %s is unsupported: %s", rendererId.GetText(), why.c_str());
        return;
    }
    // Only a plugin that can run replaces the working renderer; if it then fails, the previous one is built again.
    TfToken const previous = _rendererId;
    auto restore = [&] { Teardown(); _rendererId = TfToken(); if (!previous.IsEmpty() && previous != rendererId) Build(previous); };
    Teardown();
    _rendererId = TfToken();

    // 1. Merging scene index, then renderer-registered scene indices, terminal, renderer.
    _merging = HdMergingSceneIndex::New();
    _globals = HdsiSceneGlobalsSceneIndex::New(_merging);
    HdSceneIndexBaseRefPtr si = _globals;
    const std::string display = plugin->GetDisplayName();
    if (!display.empty()) {
        const std::string instanceId = TfStringPrintf("HydraHost_%s_%s_%p", display.c_str(), _viewportId.c_str(), (void *)this);
        si = HdSceneIndexPluginRegistry::GetInstance().AppendSceneIndicesForRenderer(display, si, instanceId);
    }
    _terminal = si;
    _renderer = plugin->CreateRenderer(_terminal, createArgs);
    if (!_renderer) { TF_RUNTIME_ERROR("CreateRenderer failed for %s", rendererId.GetText()); restore(); return; }
    _rendererId = rendererId;
    _rc = RenderControl::FromRenderer(_renderer.Get());
    if (!_rc) { TF_RUNTIME_ERROR("Renderer has no legacy render control"); restore(); return; }
    for (HdRenderSettingDescriptor const &d : _rc->GetRenderSettingDescriptors()) _declaredSettings[d.key] = d.defaultValue;
    // Hydra 2.0's CreateRenderer takes no settings map: the closest point is before the scene index has any prim.
    for (auto const &kv : initial) _rc->SetRenderSetting(kv.first, kv.second);

    // 2. USD imaging chain, fed the plugin's scene index create args.
    HdContainerDataSourceHandle const usdArgs = HdRetainedContainerDataSource::New(
        UsdImagingSceneIndexCreateArgsSchema::GetSchemaToken(),
        UsdImagingSceneIndexCreateArgsSchema::Builder()
            .SetAddDrawModeSceneIndex(HdRetainedTypedSampledDataSource<bool>::New(true))
            .SetDisplayUnloadedPrimsWithBounds(HdRetainedTypedSampledDataSource<bool>::New(false))
            .Build());
    HdContainerDataSourceHandle const args =
        HdOverlayContainerDataSource::OverlayedContainerDataSources(plugin->GetSceneIndexCreateArgs(), usdArgs);
    _usd = UsdImagingSceneIndex::New(args, [](HdSceneIndexBaseRefPtr const &in) { return in; });
    _merging->AddInputScene(_usd, SdfPath::AbsoluteRootPath());

    // 3. Task controller scene index.
    const SdfPath prefix = SdfPath::AbsoluteRootPath().AppendChild(
        TfToken(TfStringPrintf("_HydraHost_%s_%s", TfMakeValidIdentifier(display).c_str(), TfMakeValidIdentifier(_viewportId).c_str())));
    HdxTaskControllerSceneIndex::Parameters params{
        prefix,
        [rc = _rc.get()](TfToken const &name) { return rc->GetDefaultAovDescriptor(name); },
        _rc->RequiresStormTasks(),
        true};
    _tc = HdxTaskControllerSceneIndex::New(params);
    _merging->AddInputScene(_tc, prefix);

    _sel = std::make_shared<HdxSelectionTracker>();
    // The outline reads the scene before any renderer's plugins, so it is the same for every delegate.
    _outline = std::make_unique<SelectionOutline>(_hgi.get(), _globals, TfStringPrintf("%s_%p", _viewportId.c_str(), (void *)this));
    if (_stage) _usd->SetStage(_stage);
    SetTime(_time);
    ApplyViewportState();
}

void HydraHost::ApplyViewportState()
{
    if (!_tc) return;
    _tc->SetRenderOutputs({_aov.IsEmpty() ? HdAovTokens->color : _aov});
    ApplyColorClearValue();
    _tc->SetRenderBufferSize(GfVec2i(_w, _h));
    _tc->SetRenderViewport(GfVec4d(0, 0, _w, _h));
    _tc->SetRenderTags({HdRenderTagTokens->geometry, HdRenderTagTokens->render});
    _tc->SetCollection(HdRprimCollection(HdTokens->geometry, HdReprSelector(HdReprTokens->smoothHull), SdfPath::AbsoluteRootPath()));
    HdxRenderTaskParams rp;
    rp.enableLighting = true;
    rp.enableSceneLights = true;
    rp.depthBiasUseDefault = true;
    rp.depthFunc = HdCmpFuncLess;
    rp.alphaThreshold = 0.1f;
    _tc->SetRenderParams(rp);
    _tc->SetEnablePresentation(false);
    // One look for every delegate: Hydra's own highlight (Storm fill, colorize outline) is off; the host draws the outline.
    _tc->SetEnableSelection(false);
    if (_freeCam) {
        _tc->SetFreeCameraMatrices(_view, _proj);
        if (_globals) _globals->SetPrimaryCameraPrimPath(_tc->GetFreeCameraPath());
    } else if (!_camPath.IsEmpty()) {
        _tc->SetCameraPath(_camPath);
        if (_globals) _globals->SetPrimaryCameraPrimPath(_camPath);
    }
    ApplyDisplayTransform();
    if (_lights) _tc->SetLightingState(_lights);
    if (_usd) {
        _usd->ClearSelection();
        for (SdfPath const &p : _selected) _usd->AddSelection(p);
    }
    if (_globals && !_settingsPrim.IsEmpty()) _globals->SetActiveRenderSettingsPrimPath(_settingsPrim);
    if (_paused && _rc) _rc->Pause();
}

void HydraHost::SetViewportSize(int w, int h)
{
    _w = w; _h = h;
    if (!_tc) return;
    _tc->SetRenderBufferSize(GfVec2i(w, h));
    _tc->SetRenderViewport(GfVec4d(0, 0, w, h));
}

void HydraHost::SetDisplayedAov(TfToken const &aov)
{
    _aov = aov;
    if (_tc) {
        _tc->SetRenderOutputs({aov.IsEmpty() ? HdAovTokens->color : aov});
        ApplyDisplayTransform();
    }
    ApplyColorClearValue();
}

void HydraHost::SetColorClearValue(GfVec4f const &rgba)
{
    _hasClear = true; _clear = rgba;
    ApplyColorClearValue();
}

void HydraHost::ApplyColorClearValue()
{
    if (!_tc || !_hasClear || (!_aov.IsEmpty() && _aov != HdAovTokens->color)) return;
    HdAovDescriptor d = _tc->GetRenderOutputSettings(HdAovTokens->color);
    d.clearValue = VtValue(_clear);
    _tc->SetRenderOutputSettings(HdAovTokens->color, d);
}

bool HydraHost::AlphaAware() const
{
    return (straightForFile || (_hasClear && _clear[3] < 1.0f)) && (_aov.IsEmpty() || _aov == HdAovTokens->color) &&
           _ccMode != HdxColorCorrectionTokens->disabled;
}

namespace {
// Exact for a = 1 (x / 1 and x * 1), so opaque pixels keep their value; a <= 0 carries no colour. The limit, just below
// the largest half float, keeps the quotient finite where a is tiny.
char const *const kAlphaShader = R"(
void main(void) {
    vec4 c = HgiTexelFetch_colorIn(ivec2(uvOut * screenSize));
    vec3 rgb = c.a <= 0.0 ? vec3(0.0) : premultiply != 0 ? c.rgb * c.a : min(c.rgb / c.a, vec3(65000.0));
    hd_FragColor = vec4(rgb, c.a);
}
)";
struct AlphaConstants {
    float screenSize[2];
    int premultiply;
};
}  // namespace

void HydraHost::DrawAlpha(HgiTextureHandle const &src, HgiTextureHandle &target, bool premultiply)
{
    HgiTextureDesc const &sd = src->GetDescriptor();
    if (!target || target->GetDescriptor().dimensions != sd.dimensions || target->GetDescriptor().format != sd.format) {
        if (target) _hgi->DestroyTexture(&target);
        HgiTextureDesc d;
        d.debugName = "HydraHost alpha-aware display";
        d.format = sd.format;
        d.dimensions = sd.dimensions;
        d.usage = HgiTextureUsageBitsColorTarget | HgiTextureUsageBitsShaderRead;
        target = _hgi->CreateTexture(d);
    }
    if (!_alphaPass) {
        HgiShaderFunctionDesc fd;
        fd.debugName = "HydraHost alpha-aware display";
        HgiShaderFunctionAddTexture(&fd, "colorIn", 0);
        HgiShaderFunctionAddConstantParam(&fd, "screenSize", "vec2");
        HgiShaderFunctionAddConstantParam(&fd, "premultiply", "int");
        fd.shaderCode = kAlphaShader;
        _alphaPass = std::make_unique<FullscreenPass>(_hgi.get(), fd, uint32_t(sizeof(AlphaConstants)));
    }
    AlphaConstants c{{float(sd.dimensions[0]), float(sd.dimensions[1])}, premultiply ? 1 : 0};
    _alphaPass->Draw({src}, target, &c);
}

// Ping-pong like an Hdx task: reads the context `color`, writes the host's texture and hands it on as `color`.
void HydraHost::AlphaPass(bool premultiply)
{
    HgiTextureHandle const src = RawColorTexture();
    if (!src) return;
    DrawAlpha(src, _alphaTex, premultiply);
    _rc->SetTaskContextData(HdAovTokens->color, VtValue(_alphaTex));
    if (premultiply) _rc->SetTaskContextData(HdxAovTokens->colorIntermediate, VtValue(src));
}

namespace {
// AovDisplayPixel (aov_display.h) as a shader. No bool uniforms or vector comparisons, for Metal's compiler.
char const *const kAovShader = R"(
void main(void) {
    vec4 c = HgiTexelFetch_aovIn(ivec2(uvOut * screenSize));
    vec3 rgb = c.rgb;
    float a = 1.0;
    if (mode == 1) {
        vec3 v = clamp(c.rgb, vec3(0.0), vec3(1.0));
        rgb = mix(v * 12.92, 1.055 * pow(v, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), v));
        a = c.a;
    } else if (mode == 2) {
        rgb = vec3(c.x <= hi.x ? clamp((c.x - lo.x) * scale.x, 0.0, 1.0) : 1.0);
    } else if (mode == 3) {
        rgb = 0.5 * c.rgb + 0.5;
    } else {
        float hit = dot(abs(c.rgb), vec3(1.0)) > 0.0 ? 1.0 : 0.0;
        rgb = hit * clamp((c.rgb - lo.xyz) * scale.xyz, vec3(0.0), vec3(1.0));
    }
    hd_FragColor = vec4(rgb, a);
}
)";
struct AovConstants {
    float lo[4], hi[4], scale[4];
    float screenSize[2];
    int mode, pad;
};
}  // namespace

// The stage's bounds as the range of world positions.
AovRange HydraHost::SceneRange()
{
    if (_sceneRangeStale && _stage) {
        GfRange3d const b = StageBounds();
        for (int i = 0; i < 3; ++i) {
            _sceneRange.lo[i] = b.IsEmpty() ? 0.0f : float(b.GetMin()[i]);
            _sceneRange.hi[i] = b.IsEmpty() ? 0.0f : float(b.GetMax()[i]);
        }
        _sceneRangeStale = false;
    }
    return _sceneRange;
}

bool HydraHost::AovPass()
{
    AovDisplay const mode = AovDisplayOf(_aov.GetString(), _ccMode != HdxColorCorrectionTokens->disabled);
    HgiTextureHandle const src = RawColorTexture();
    if (mode == AovDisplay::Unchanged || !src) return false;
    HgiTextureDesc const &sd = src->GetDescriptor();
    if (!HgiIsFloatFormat(sd.format) || (mode != AovDisplay::Distance && HgiGetComponentCount(sd.format) < 3)) return false;

    AovRange range;
    if (mode == AovDisplay::Position && _aov != HdAovTokens->Peye) {
        range = SceneRange();
    } else if (mode == AovDisplay::Distance || mode == AovDisplay::Position) {
        // As Hydra finds the range of its depth picture: read back.
        HostImage img;
        if (!ReadTexture(src, img)) return false;
        bool const position = mode == AovDisplay::Position;
        range = AovValueRange(img.rgba.data(), img.rgba.size() / 4, 4, position ? 3 : 1, position);
    }

    if (!_aovTex || _aovTex->GetDescriptor().dimensions != sd.dimensions) {
        if (_aovTex) _hgi->DestroyTexture(&_aovTex);
        HgiTextureDesc d;
        d.debugName = "HydraHost AOV display";
        d.format = HgiFormatFloat32Vec4;
        d.dimensions = sd.dimensions;
        d.usage = HgiTextureUsageBitsColorTarget | HgiTextureUsageBitsShaderRead;
        _aovTex = _hgi->CreateTexture(d);
    }
    if (!_aovPass) {
        HgiShaderFunctionDesc fd;
        fd.debugName = "HydraHost AOV display";
        HgiShaderFunctionAddTexture(&fd, "aovIn", 0);
        HgiShaderFunctionAddConstantParam(&fd, "lo", "vec4");
        HgiShaderFunctionAddConstantParam(&fd, "hi", "vec4");
        HgiShaderFunctionAddConstantParam(&fd, "scale", "vec4");
        HgiShaderFunctionAddConstantParam(&fd, "screenSize", "vec2");
        HgiShaderFunctionAddConstantParam(&fd, "mode", "int");
        HgiShaderFunctionAddConstantParam(&fd, "pad", "int");
        fd.shaderCode = kAovShader;
        _aovPass = std::make_unique<FullscreenPass>(_hgi.get(), fd, uint32_t(sizeof(AovConstants)));
    }
    AovConstants c{};
    for (int i = 0; i < 3; ++i) {
        c.lo[i] = range.lo[i];
        c.hi[i] = range.hi[i];
        c.scale[i] = AovScale(range.lo[i], range.hi[i]);
    }
    c.screenSize[0] = float(sd.dimensions[0]);
    c.screenSize[1] = float(sd.dimensions[1]);
    c.mode = int(mode);
    _aovPass->Draw({src}, _aovTex, &c);
    _rc->SetTaskContextData(HdAovTokens->color, VtValue(_aovTex));
    return true;
}

void HydraHost::SetFreeCamera(GfMatrix4d const &view, GfMatrix4d const &proj)
{
    _freeCam = true; _view = view; _proj = proj;
    if (!_tc) return;
    _tc->SetFreeCameraMatrices(view, proj);
    if (_globals) _globals->SetPrimaryCameraPrimPath(_tc->GetFreeCameraPath());
}

void HydraHost::SetSceneCamera(SdfPath const &path)
{
    _freeCam = false; _camPath = path;
    if (!_tc) return;
    _tc->SetCameraPath(path);
    if (_globals) _globals->SetPrimaryCameraPrimPath(path);
}

void HydraHost::SetSelection(SdfPathVector const &paths)
{
    _selected.clear();
    for (SdfPath const &p : paths)
        if (!p.IsEmpty()) _selected.push_back(p);  // an empty path would select the whole stage
    if (!_usd) return;
    _usd->ClearSelection();
    for (SdfPath const &p : _selected) _usd->AddSelection(p);
}

// The matrices the render tasks use: the free camera as given, or the scene camera conformed to the viewport aspect
// with CameraUtilFit, the window policy Hydra applies to a scene camera when it renders.
bool HydraHost::CurrentCamera(GfMatrix4d *view, GfMatrix4d *proj) const
{
    if (_freeCam) { *view = _view; *proj = _proj; return true; }
    if (!_stage || _camPath.IsEmpty()) return false;
    UsdGeomCamera cam(_stage->GetPrimAtPath(_camPath));
    if (!cam) return false;
    GfCamera gc = cam.GetCamera(_time);
    CameraUtilConformWindow(&gc, CameraUtilFit, double(_w) / double(std::max(_h, 1)));
    GfFrustum fr = gc.GetFrustum();
    *view = fr.ComputeViewMatrix();
    *proj = fr.ComputeProjectionMatrix();
    return true;
}

HydraHost::PickResult HydraHost::Pick(int x, int y)
{
    PickResult out;
    GfMatrix4d view, proj;
    if (x < 0 || y < 0 || x >= _w || y >= _h || !_tc || !_rc || !CurrentCamera(&view, &proj)) return out;
    _gl.MakeCurrent();
    ApplyPendingUpdates();
    // Narrow the projection to a few pixels around (x, y): clip space centred on the pixel, scaled to its extent.
    const double cx = 2.0 * (x + 0.5) / _w - 1.0, cy = 1.0 - 2.0 * (y + 0.5) / _h;
    const double hx = 2.0 * 1.5 / _w, hy = 2.0 * 1.5 / _h;
    GfMatrix4d t(1.0), sc(1.0);
    t.SetTranslate(GfVec3d(-cx, -cy, 0));
    sc.SetScale(GfVec3d(1.0 / hx, 1.0 / hy, 1.0));
    HdxPickHitVector hits;
    HdxPickTaskContextParams pp;
    pp.resolveMode = HdxPickTokens->resolveNearestToCamera;
    pp.viewMatrix = view;
    pp.projectionMatrix = proj * t * sc;
    pp.collection = HdRprimCollection(HdTokens->geometry, HdReprSelector(HdReprTokens->smoothHull), SdfPath::AbsoluteRootPath());
    pp.outHits = &hits;
    _rc->SetTaskContextData(HdxPickTokens->pickParams, VtValue(pp));
    _rc->Execute(_tc->GetPickingTaskPaths());
    if (hits.empty()) return out;
    HdxPrimOriginInfo const info = HdxPrimOriginInfo::FromPickHit(_terminal, hits.front());
    out.hit = true;
    out.prim = info.GetFullPath();
    // A click on one fibre of a point instancer selects the instancer: its prototype would light up every copy.
    TfToken const type = _terminal->GetPrim(hits.front().objectId).primType;
    if ((type == HdPrimTypeTokens->basisCurves || type == HdPrimTypeTokens->points) && !info.instancerContexts.empty() &&
        info.instancerContexts.front().instanceSceneIndexPath.IsEmpty())
        out.prim = info.instancerContexts.front().instancerSceneIndexPath;
    out.point = hits.front().worldSpaceHitPoint;
    return out;
}

bool HydraHost::Pause()
{
    _paused = true;
    return _rc && _rc->IsPauseSupported() && _rc->Pause();
}

bool HydraHost::Resume()
{
    _paused = false;
    return _rc && _rc->IsPauseSupported() && _rc->Resume();
}

void HydraHost::SetDisplayTransform(TfToken const &mode, std::string const &display, std::string const &view,
                                    std::string const &colorspace, std::string const &config)
{
    _ccMode = mode; _ccDisplay = display; _ccView = view; _ccColorspace = colorspace; _ccConfig = config;
    if (_tc) ApplyDisplayTransform();
}

void HydraHost::ApplyDisplayTransform()
{
    HdxColorCorrectionTaskParams cc;
    cc.colorCorrectionMode = _ccMode;
    OcioShown shown;
    // An OpenColorIO view is for the colour picture: Hydra's task corrects no other AOV.
    bool const colour = _aov.IsEmpty() || _aov == HdAovTokens->color;
    if (_ccMode == HdxColorCorrectionTokens->openColorIO && colour &&
        OcioShow(_ccConfig, _ccDisplay, _ccView, _ccColorspace, &shown, nullptr)) {
        cc.displayOCIO = shown.display;
        cc.viewOCIO = shown.view;
        cc.colorspaceOCIO = shown.colorspace;
    } else {
        if (_ccMode == HdxColorCorrectionTokens->openColorIO) cc.colorCorrectionMode = HdxColorCorrectionTokens->sRGB;
        OcioRestore();
        static OcioDisplayView const plain = OcioPlainView();
        cc.displayOCIO = plain.display;
        cc.viewOCIO = plain.view;
    }
    _tc->SetColorCorrectionParams(cc);
}

void HydraHost::SetHostLights(GlfSimpleLightingContextRefPtr const &lighting)
{
    _lights = lighting;
    // The task controller takes no null: an empty context removes the lights.
    if (_tc) _tc->SetLightingState(lighting ? lighting : GlfSimpleLightingContext::New());
}

std::vector<RendererInfo> HydraHost::ListRenderers()
{
    HfPluginDescVector descs;
    HdRendererPluginRegistry::GetInstance().GetPluginDescs(&descs);
    std::vector<RendererInfo> out;
    for (HfPluginDesc const &d : descs) out.push_back({d.id, d.displayName});
    return out;
}

std::vector<HdRenderSettingDescriptor> HydraHost::RenderSettingDescriptors() const
{
    return _rc ? _rc->GetRenderSettingDescriptors() : std::vector<HdRenderSettingDescriptor>{};
}

std::vector<TfToken> HydraHost::AovNames(std::vector<TfToken> const &extra) const
{
    std::vector<TfToken> out;
    if (!_rc) return out;
    std::vector<TfToken> cands{HdAovTokens->color, HdAovTokens->depth, HdAovTokens->primId, HdAovTokens->instanceId,
                               HdAovTokens->elementId, HdAovTokens->normal, HdAovTokens->Neye};
    cands.insert(cands.end(), extra.begin(), extra.end());
    for (TfToken const &n : cands)
        if (_rc->GetDefaultAovDescriptor(n).format != HdFormatInvalid) out.push_back(n);
    return out;
}

std::vector<HdCommandDescriptor> HydraHost::CommandDescriptors() const
{
    return _rc ? _rc->GetCommandDescriptors() : std::vector<HdCommandDescriptor>{};
}

bool HydraHost::Invoke(TfToken const &command, HdCommandArgs const &args)
{
    return _rc && _rc->InvokeCommand(command, args);
}

VtDictionary HydraHost::RenderStats() const { return _rc ? _rc->GetRenderStats() : VtDictionary(); }
VtValue HydraHost::GetRenderSetting(TfToken const &key) const { return _rc ? _rc->GetRenderSetting(key) : VtValue(); }

// Fixed mapping: attributes of the active settings prim become SetRenderSetting when their name is in a namespace
// the renderer declares, or is one of the keys its setting descriptors declare (Hydra tokens with no namespace).
// A declared key that is no longer authored goes back to its descriptor default.
void HydraHost::MirrorRenderSettings()
{
    if (!_stage || !_rc || _settingsPrim.IsEmpty()) return;
    UsdPrim prim = _stage->GetPrimAtPath(_settingsPrim);
    std::set<TfToken> authored;
    TfTokenVector const nss = _rc->GetRenderSettingsNamespaces();
    for (UsdAttribute const &a : prim ? prim.GetAuthoredAttributes() : std::vector<UsdAttribute>()) {
        std::string const name = a.GetName().GetString();
        bool match = _declaredSettings.count(a.GetName()) > 0;
        for (TfToken const &ns : nss) match = match || TfStringStartsWith(name, ns.GetString() + ":");
        if (!match) continue;
        VtValue v;
        if (!a.Get(&v, _time) || v.IsEmpty()) continue;
        authored.insert(a.GetName());
        auto it = _mirrored.find(a.GetName());
        if (it != _mirrored.end() && it->second == v) continue;
        _mirrored[a.GetName()] = v;
        _rc->SetRenderSetting(a.GetName(), v);
    }
    for (auto it = _mirrored.begin(); it != _mirrored.end();) {
        if (authored.count(it->first)) { ++it; continue; }
        auto d = _declaredSettings.find(it->first);
        if (d != _declaredSettings.end()) _rc->SetRenderSetting(it->first, d->second);
        it = _mirrored.erase(it);
    }
}

void HydraHost::ApplyPendingUpdates()
{
    HdNoticeBatchingSceneIndexRefPtr const &batch = _usd->GetPostInstancingNoticeBatchingSceneIndex();
    if (batch) batch->SetBatchingEnabled(true);
    _usd->ApplyPendingUpdates();
    if (batch) batch->SetBatchingEnabled(false);
}

void HydraHost::Render()
{
    if (!_tc || !_rc) return;
    _gl.MakeCurrent();
    MirrorRenderSettings();
    ApplyPendingUpdates();
    _rc->SetTaskContextData(HdxTokens->selectionState, VtValue(_sel));
    SdfPathVector const tasks = _tc->GetRenderingTaskPaths();
    auto const cc = !AlphaAware() ? tasks.end() : std::find_if(tasks.begin(), tasks.end(), [](SdfPath const &p) {
        return p.GetName().find("colorCorrection") != std::string::npos;
    });
    // Only a mapped AOV takes Hydra's visualisation task apart from the others.
    auto const viz = AovDisplayOf(_aov.GetString(), true) == AovDisplay::Unchanged ? tasks.end() : std::find_if(tasks.begin(), tasks.end(), [](SdfPath const &p) {
        return p.GetName().find("visualizeAov") != std::string::npos;
    });
    if (viz != tasks.end()) {
        _rc->Execute(SdfPathVector(tasks.begin(), viz));
        if (!AovPass()) _rc->Execute({*viz});
        if (viz + 1 != tasks.end()) _rc->Execute(SdfPathVector(viz + 1, tasks.end()));
    } else if (cc == tasks.end()) {
        _rc->Execute(tasks);
    } else {
        // The colour correction task alone, on straight colour; the context keeps every other task as Hydra runs it.
        _rc->Execute(SdfPathVector(tasks.begin(), cc));
        AlphaPass(false);
        _rc->Execute({*cc});
        AlphaPass(true);
        if (cc + 1 != tasks.end()) _rc->Execute(SdfPathVector(cc + 1, tasks.end()));
    }
    _retiredStage.Reset();
    _published = PXR_NS::HgiTextureHandle();
    GfMatrix4d view, proj;
    if (_outline && CurrentCamera(&view, &proj))
        _published = _outline->Composite(RawColorTexture(), SceneDepthTexture(), view, proj, _w, _h, _selColor);
    // Whatever `clear` says: a renderer can leave transparent parts without it. Opaque pixels keep their value.
    HgiTextureHandle const shown = ColorTexture();
    if (straightAlpha && shown) {
        DrawAlpha(shown, _straightTex, false);
        _published = _straightTex;
    }
}

HgiTextureHandle HydraHost::SceneDepthTexture() const
{
    VtValue v;
    if (!_rc || !_rc->GetTaskContextData(HdAovTokens->depth, &v) || !v.IsHolding<HgiTextureHandle>()) return HgiTextureHandle();
    return v.UncheckedGet<HgiTextureHandle>();
}

bool HydraHost::Converged() const
{
    return _tc && _rc && _rc->AreTasksConverged(_tc->GetRenderingTaskPaths());
}

HgiTextureHandle HydraHost::ColorTexture() const
{
    return _published ? _published : RawColorTexture();
}

HgiTextureHandle HydraHost::RawColorTexture() const
{
    VtValue v;
    if (!_rc || !_rc->GetTaskContextData(HdAovTokens->color, &v) || !v.IsHolding<HgiTextureHandle>()) return HgiTextureHandle();
    return v.UncheckedGet<HgiTextureHandle>();
}

bool HydraHost::ReadRenderBuffer(TfToken const &aov, HostImage &out, std::string *why)
{
    auto fail = [why](std::string const &s) { if (why) *why = s; return false; };
    if (!_tc || !_rc) return fail("no renderer");
    _gl.MakeCurrent();
    HdRenderBuffer *rb = _rc->GetRenderBuffer(_tc->GetRenderBufferPath(aov));
    if (!rb) return fail("AOV " + aov.GetString() + " is not rendered now (display it with viewport aov)");
    rb->Resolve();
    const int w = (int)rb->GetWidth(), h = (int)rb->GetHeight();
    const HdFormat f = rb->GetFormat();
    const HdFormat c = f == HdFormatFloat32UInt8 ? HdFormatFloat32 : HdGetComponentFormat(f);  // depth-stencil: depth only
    const int n = f == HdFormatFloat32UInt8 ? 1 : (int)HdGetComponentCount(f);
    const size_t stride = HdDataSizeOfFormat(f), cs = HdDataSizeOfFormat(c);
    const bool known = c == HdFormatFloat32 || c == HdFormatFloat16 || c == HdFormatUNorm8 || c == HdFormatSNorm8 || c == HdFormatInt32;
    if (w <= 0 || h <= 0 || n < 1 || n > 4 || !stride || !known) return fail("unsupported render buffer format " + std::to_string((int)f));
    out.width = w; out.height = h; out.channels = n;
    out.rgba.assign((size_t)w * h * n, 0.0f);  // can throw, so before the buffer is mapped
    auto const *src = static_cast<uint8_t const *>(rb->Map());
    if (!src) return fail("the render buffer of " + aov.GetString() + " cannot be mapped");
    // Hydra rows are bottom-up; hand out top-down.
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < n; ++k) {
                uint8_t const *p = src + ((size_t)(h - 1 - y) * w + x) * stride + k * cs;
                float v = 0;
                if (c == HdFormatFloat32) std::memcpy(&v, p, 4);
                else if (c == HdFormatFloat16) { GfHalf hv; std::memcpy(&hv, p, 2); v = float(hv); }
                else if (c == HdFormatUNorm8) v = p[0] / 255.0f;
                else if (c == HdFormatSNorm8) v = std::max(-1.0f, (int8_t)p[0] / 127.0f);
                else { int32_t i; std::memcpy(&i, p, 4); v = (float)i; }
                out.rgba[((size_t)y * w + x) * n + k] = v;
            }
    rb->Unmap();
    return true;
}

bool HydraHost::ReadTexture(HgiTextureHandle const &tex, HostImage &out)
{
    if (!tex) return false;
    _gl.MakeCurrent();
    HgiTextureDesc const &d = tex->GetDescriptor();
    std::vector<uint8_t> const raw = TextureBytes(_hgi.get(), tex);
    const int w = d.dimensions[0], h = d.dimensions[1];
    const size_t n = (size_t)w * h;
    std::vector<float> px(n * 4, 1.0f);
    switch (d.format) {
    case HgiFormatFloat32Vec4: std::memcpy(px.data(), raw.data(), n * 16); break;
    case HgiFormatFloat32:
    case HgiFormatFloat32UInt8: {
        const size_t stride = d.format == HgiFormatFloat32 ? 4 : 8;
        for (size_t i = 0; i < n; ++i) { float f; std::memcpy(&f, raw.data() + i * stride, 4); px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = f; }
        break;
    }
    case HgiFormatFloat16Vec4: {
        auto const *s = reinterpret_cast<GfHalf const *>(raw.data());
        for (size_t i = 0; i < n * 4; ++i) px[i] = float(s[i]);
        break;
    }
    case HgiFormatUNorm8Vec4:
    case HgiFormatUNorm8Vec4srgb:
        for (size_t i = 0; i < n * 4; ++i) px[i] = raw[i] / 255.0f;
        break;
    default:
        TF_RUNTIME_ERROR("Unsupported color texture format %d", (int)d.format);
        return false;
    }
    // Hydra rows are bottom-up; hand out top-down.
    out.width = w; out.height = h; out.channels = 4;
    out.rgba.resize(n * 4);
    for (int y = 0; y < h; ++y)
        std::memcpy(&out.rgba[(size_t)y * w * 4], &px[(size_t)(h - 1 - y) * w * 4], (size_t)w * 16);
    return true;
}
