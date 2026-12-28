#include "selection_outline.h"
#include "fullscreen_pass.h"
#include "render_control.h"

#include <pxr/base/gf/rect2i.h>
#include <pxr/base/tf/diagnostic.h>
#include <pxr/imaging/cameraUtil/framing.h>
#include <pxr/imaging/hd/instanceIndicesSchema.h>
#include <pxr/imaging/hd/instancerTopologySchema.h>
#include <pxr/imaging/hd/legacyTaskFactory.h>
#include <pxr/imaging/hd/legacyTaskSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/renderBuffer.h>
#include <pxr/imaging/hd/renderBufferSchema.h>
#include <pxr/imaging/hd/rendererCreateArgsSchema.h>
#include <pxr/imaging/hd/rendererPlugin.h>
#include <pxr/imaging/hd/rendererPluginRegistry.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/rprimCollection.h>
#include <pxr/imaging/hd/sceneIndexPluginRegistry.h>
#include <pxr/imaging/hd/sceneIndexPrimView.h>
#include <pxr/imaging/hd/selectionSchema.h>
#include <pxr/imaging/hd/selectionsSchema.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hdx/renderTask.h>
#include <pxr/imaging/hgi/shaderFunctionDesc.h>
#include <pxr/imaging/hgi/types.h>

#include <algorithm>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {
// Hydra's own rasterizer draws the mask; the main renderer is whatever the app chose.
TfToken const kMaskRenderer("HdStormRendererPlugin");
}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// OutlineMaskSceneIndex

OutlineMaskSceneIndexRefPtr OutlineMaskSceneIndex::New(HdSceneIndexBaseRefPtr const &input)
{
    return TfCreateRefPtr(new OutlineMaskSceneIndex(input));
}

OutlineMaskSceneIndex::OutlineMaskSceneIndex(HdSceneIndexBaseRefPtr const &input) : HdSingleInputFilteringSceneIndexBase(input) {}

bool OutlineMaskSceneIndex::_ReadSelection(SdfPath const &p, Sel *out) const
{
    HdSceneIndexPrim const prim = _GetInputSceneIndex()->GetPrim(p);
    HdSelectionsSchema sels = HdSelectionsSchema::GetFromParent(prim.dataSource);
    if (!sels) return false;
    bool any = false;
    for (size_t i = 0; i < sels.GetNumElements(); ++i) {
        HdSelectionSchema s = sels.GetElement(i);
        if (!s) continue;
        HdInstanceIndicesVectorSchema nested = s.GetNestedInstanceIndices();
        bool hasNested = false;
        for (size_t k = 0; nested && k < nested.GetNumElements(); ++k) {
            HdInstanceIndicesSchema ii = nested.GetElement(k);
            if (!ii || !ii.GetInstancer() || !ii.GetInstanceIndices()) continue;
            VtIntArray const idx = ii.GetInstanceIndices()->GetTypedValue(0);
            auto &set = out->instances[ii.GetInstancer()->GetTypedValue(0)];
            set.insert(idx.begin(), idx.end());
            hasNested = any = true;
        }
        if (!hasNested) {
            HdBoolDataSourceHandle f = s.GetFullySelected();
            if (!f || f->GetTypedValue(0)) out->all = any = true;
        }
    }
    return any;
}

bool OutlineMaskSceneIndex::_Under(SdfPath const &p) const
{
    for (SdfPath q = p; !q.IsEmpty(); q = q.GetParentPath()) {
        if (_roots.count(q)) return true;
        if (q.IsAbsoluteRootPath()) break;
    }
    return false;
}

bool OutlineMaskSceneIndex::_Above(SdfPath const &p) const
{
    for (SdfPath const &r : _roots) if (r != p && r.HasPrefix(p)) return true;
    for (auto const &m : _masks) if (m.first != p && m.first.HasPrefix(p)) return true;
    return false;
}

void OutlineMaskSceneIndex::_Rebuild()
{
    std::set<SdfPath> roots;
    std::map<SdfPath, std::set<int>> masks;
    for (auto const &[path, sel] : _selected) {
        roots.insert(path);
        for (auto const &[inst, idx] : sel.instances) masks[inst].insert(idx.begin(), idx.end());
    }
    // Keep only outermost roots; a masked instancer inside a root is still masked.
    for (auto it = roots.begin(); it != roots.end();) {
        bool inner = false;
        for (SdfPath q = it->GetParentPath(); !q.IsEmpty() && !inner; q = q.GetParentPath()) {
            inner = roots.count(q) > 0;
            if (q.IsAbsoluteRootPath()) break;
        }
        it = inner ? roots.erase(it) : std::next(it);
    }
    if (roots == _roots && masks == _masks) return;

    HdSceneIndexObserver::RemovedPrimEntries removed;
    for (SdfPath const &r : _roots) removed.emplace_back(r);
    for (auto const &m : _masks) if (!_Under(m.first)) removed.emplace_back(m.first);
    _roots = std::move(roots);
    _masks = std::move(masks);
    ++_rev;
    if (!removed.empty()) _SendPrimsRemoved(removed);

    HdSceneIndexObserver::AddedPrimEntries added;
    std::set<SdfPath> ancestors;
    auto addAncestors = [&](SdfPath const &p) {
        for (SdfPath q = p.GetParentPath(); !q.IsEmpty() && !q.IsAbsoluteRootPath(); q = q.GetParentPath()) ancestors.insert(q);
    };
    for (SdfPath const &r : _roots) addAncestors(r);
    for (auto const &m : _masks) addAncestors(m.first);
    _thin = false;
    for (SdfPath const &r : _roots)
        for (SdfPath const &p : HdSceneIndexPrimView(_GetInputSceneIndex(), r)) {
            TfToken const type = _GetInputSceneIndex()->GetPrim(p).primType;
            _thin = _thin || type == HdPrimTypeTokens->basisCurves || type == HdPrimTypeTokens->points;
        }
    for (SdfPath const &a : ancestors) if (!_Kept(a)) added.emplace_back(a, GetPrim(a).primType);
    for (auto const &m : _masks) if (!_Under(m.first)) added.emplace_back(m.first, GetPrim(m.first).primType);
    for (SdfPath const &r : _roots)
        for (SdfPath const &p : HdSceneIndexPrimView(_GetInputSceneIndex(), r)) added.emplace_back(p, GetPrim(p).primType);
    if (!added.empty()) _SendPrimsAdded(added);
}

bool OutlineMaskSceneIndex::Sync()
{
    if (_dirty) {
        _dirty = false;
        _Rebuild();
    }
    return !_roots.empty();
}

HdSceneIndexPrim OutlineMaskSceneIndex::GetPrim(SdfPath const &path) const
{
    if (_Under(path) || _masks.count(path)) {
        HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(path);
        if (!prim.dataSource) return prim;
        // Depth only: no material (fallback programs), and selected instancers draw only the selected instances.
        std::vector<TfToken> names{HdMaterialBindingsSchema::GetSchemaToken()};
        std::vector<HdDataSourceBaseHandle> values{HdBlockDataSource::New()};
        auto m = _masks.find(path);
        if (m != _masks.end()) {
            HdInstancerTopologySchema topo = HdInstancerTopologySchema::GetFromParent(prim.dataSource);
            int n = 0;
            HdIntArrayVectorSchema ii = topo.GetInstanceIndices();
            for (size_t k = 0; ii && k < ii.GetNumElements(); ++k)
                if (auto ds = ii.GetElement(k)) for (int i : ds->GetTypedValue(0)) n = std::max(n, i + 1);
            VtBoolArray mask(n, false);
            VtBoolArray old;
            if (auto ds = topo.GetMask()) old = ds->GetTypedValue(0);
            for (int i : m->second)
                if (i >= 0 && i < n) mask[i] = old.empty() || (i < (int)old.size() && old[i]);
            names.push_back(HdInstancerTopologySchema::GetSchemaToken());
            values.push_back(HdRetainedContainerDataSource::New(HdInstancerTopologySchemaTokens->mask,
                                                                HdRetainedTypedSampledDataSource<VtBoolArray>::New(mask)));
        }
        prim.dataSource = HdOverlayContainerDataSource::New(
            HdRetainedContainerDataSource::New(names.size(), names.data(), values.data()), prim.dataSource);
        return prim;
    }
    if (path.IsAbsoluteRootPath() || _Above(path)) return {TfToken(), nullptr};
    return {};
}

SdfPathVector OutlineMaskSceneIndex::GetChildPrimPaths(SdfPath const &path) const
{
    if (_Under(path)) return _GetInputSceneIndex()->GetChildPrimPaths(path);
    SdfPathVector out;
    std::set<SdfPath> seen;
    auto add = [&](SdfPath const &kept) {
        if (kept == path || !kept.HasPrefix(path)) return;
        SdfPath c = kept;
        while (c.GetParentPath() != path) c = c.GetParentPath();
        if (seen.insert(c).second) out.push_back(c);
    };
    for (SdfPath const &r : _roots) add(r);
    for (auto const &m : _masks) add(m.first);
    return out;
}

void OutlineMaskSceneIndex::_PrimsAdded(HdSceneIndexBase const &, HdSceneIndexObserver::AddedPrimEntries const &e)
{
    HdSceneIndexObserver::AddedPrimEntries fwd;
    for (auto const &a : e) if (_Kept(a.primPath)) fwd.push_back(a);
    if (!fwd.empty()) { ++_rev; _SendPrimsAdded(fwd); }
}

void OutlineMaskSceneIndex::_PrimsRemoved(HdSceneIndexBase const &, HdSceneIndexObserver::RemovedPrimEntries const &e)
{
    HdSceneIndexObserver::RemovedPrimEntries fwd;
    for (auto const &r : e) {
        for (auto it = _selected.begin(); it != _selected.end();)
            if (it->first.HasPrefix(r.primPath)) { it = _selected.erase(it); _dirty = true; } else ++it;
        if (_Kept(r.primPath) || _Above(r.primPath)) fwd.push_back(r);
    }
    if (!fwd.empty()) { ++_rev; _SendPrimsRemoved(fwd); }
}

void OutlineMaskSceneIndex::_PrimsDirtied(HdSceneIndexBase const &, HdSceneIndexObserver::DirtiedPrimEntries const &e)
{
    HdDataSourceLocator const &selLoc = HdSelectionsSchema::GetDefaultLocator();
    HdSceneIndexObserver::DirtiedPrimEntries fwd;
    for (auto const &d : e) {
        if (d.dirtyLocators.Intersects(selLoc)) {
            Sel s;
            if (_ReadSelection(d.primPath, &s)) _selected[d.primPath] = s; else _selected.erase(d.primPath);
            _dirty = true;
        }
        if (_Kept(d.primPath)) fwd.push_back(d);
    }
    if (!fwd.empty()) { ++_rev; _SendPrimsDirtied(fwd); }
}

// ---------------------------------------------------------------------------------------------------------------
// SelectionOutline

SelectionOutline::SelectionOutline(Hgi *hgi, HdSceneIndexBaseRefPtr const &input, std::string const &instanceId)
    : _hgi(hgi), _id(instanceId)
{
    _filter = OutlineMaskSceneIndex::New(input);
    _root = SdfPath("/_HydraHostOutline");
    _taskPath = _root.AppendChild(TfToken("maskTask"));
    _camPath = _root.AppendChild(TfToken("camera"));
    _depthPath = _root.AppendChild(TfToken("depth"));
}

SelectionOutline::~SelectionOutline()
{
    _ring.reset();
    _close.reset();
    if (_closed) _hgi->DestroyTexture(&_closed);
    if (_out) _hgi->DestroyTexture(&_out);
    if (_rc) _rc->Stop(true);
    _rc.reset();
    _renderer = nullptr;
    _terminal = nullptr;
    _merge = nullptr;
    _tasks = nullptr;
    _filter = nullptr;
}

bool SelectionOutline::_EnsureMask()
{
    if (_renderer) return true;
    if (_failed) return false;
    _failed = true;  // until the end: tried and reported once, not at every frame
    HdRendererCreateArgsSchema const args(
        HdRendererCreateArgsSchema::Builder()
            .SetGpuEnabled(HdRetainedTypedSampledDataSource<bool>::New(true))
            .SetDrivers(HdRetainedContainerDataSource::New(HdRendererCreateArgsSchemaTokens->hgi,
                                                           HdRetainedTypedSampledDataSource<Hgi *>::New(_hgi)))
            .Build());
    HdRendererPluginHandle plugin = HdRendererPluginRegistry::GetInstance().GetOrCreateRendererPlugin(kMaskRenderer);
    if (!plugin || !plugin->IsSupported(args)) { TF_RUNTIME_ERROR("outline: mask renderer unavailable"); return false; }
    _tasks = HdRetainedSceneIndex::New();
    _merge = HdMergingSceneIndex::New();
    _merge->AddInputScene(_filter, SdfPath::AbsoluteRootPath());
    _merge->AddInputScene(_tasks, _root);
    _terminal = HdSceneIndexPluginRegistry::GetInstance().AppendSceneIndicesForRenderer(
        plugin->GetDisplayName(), _merge, "HydraHostOutline_" + _id);
    _renderer = plugin->CreateRenderer(_terminal, args);
    if (!_renderer) { TF_RUNTIME_ERROR("outline: CreateRenderer failed"); return false; }
    _rc = RenderControl::FromRenderer(_renderer.Get());
    if (!_rc) { TF_RUNTIME_ERROR("outline: the mask renderer has no render control"); _renderer = nullptr; return false; }

    _cam = HdxFreeCameraPrimDataSource::New();
    _tasks->AddPrims({{_root, TfToken(), HdRetainedContainerDataSource::New()}, {_camPath, HdPrimTypeTokens->camera, _cam}});
    _failed = false;
    return true;
}

void SelectionOutline::_DrawMask(GfMatrix4d const &view, GfMatrix4d const &proj, int w, int h)
{
    if (w != _bufW || h != _bufH) {
        _bufW = w; _bufH = h;
        HdAovDescriptor const dd = _rc->GetDefaultAovDescriptor(HdAovTokens->depth);
        HdContainerDataSourceHandle const rb = HdRetainedContainerDataSource::New(
            HdRenderBufferSchema::GetSchemaToken(),
            HdRenderBufferSchema::Builder()
                .SetDimensions(HdRetainedTypedSampledDataSource<GfVec3i>::New(GfVec3i(w, h, 1)))
                .SetFormat(HdRetainedTypedSampledDataSource<HdFormat>::New(dd.format))
                .SetMultiSampled(HdRetainedTypedSampledDataSource<bool>::New(false))
                .Build());
        HdRenderPassAovBinding b;
        b.aovName = HdAovTokens->depth;
        b.renderBufferId = _depthPath;
        b.clearValue = dd.clearValue;
        b.aovSettings = dd.aovSettings;
        HdxRenderTaskParams p;
        p.camera = _camPath;
        p.viewport = GfVec4d(0, 0, w, h);
        p.framing = CameraUtilFraming(GfRect2i(GfVec2i(0, 0), w, h));
        p.aovBindings = {b};
        p.enableLighting = false;
        p.depthFunc = HdCmpFuncLess;
        p.depthMaskEnable = true;
        p.blendEnable = false;
        p.enableAlphaToCoverage = false;
        p.useAovMultiSample = false;
        p.resolveAovMultiSample = false;
        // Every material tag in one pass (empty tag), under the filtered scene's root.
        HdRprimCollection coll(HdTokens->geometry, HdReprSelector(HdReprTokens->smoothHull), false, TfToken());
        coll.SetRootPath(SdfPath::AbsoluteRootPath());
        HdContainerDataSourceHandle const task = HdRetainedContainerDataSource::New(
            HdLegacyTaskSchema::GetSchemaToken(),
            HdLegacyTaskSchema::Builder()
                .SetFactory(HdRetainedTypedSampledDataSource<HdLegacyTaskFactorySharedPtr>::New(HdMakeLegacyTaskFactory<HdxRenderTask>()))
                .SetParameters(HdRetainedTypedSampledDataSource<HdxRenderTaskParams>::New(p))
                .SetCollection(HdRetainedTypedSampledDataSource<HdRprimCollection>::New(coll))
                .SetRenderTags(HdRetainedTypedSampledDataSource<TfTokenVector>::New(
                    TfTokenVector{HdRenderTagTokens->geometry, HdRenderTagTokens->render}))
                .Build());
        _tasks->AddPrims({{_depthPath, HdPrimTypeTokens->renderBuffer, rb}, {_taskPath, HdPrimTypeTokens->task, task}});
    }
    HdDataSourceLocatorSet dirty;
    _cam->SetViewAndProjectionMatrix(view, proj, &dirty);
    if (!dirty.IsEmpty()) _tasks->DirtyPrims({{_camPath, dirty}});
    _rc->Execute({_taskPath});
}

HgiTextureHandle SelectionOutline::MaskDepth() const
{
    if (!_rc) return {};
    HdRenderBuffer *rb = _rc->GetRenderBuffer(_depthPath);
    if (!rb) return {};
    VtValue v = rb->GetResource(false);
    return v.IsHolding<HgiTextureHandle>() ? v.UncheckedGet<HgiTextureHandle>() : HgiTextureHandle();
}

namespace {
// One pass: the mask's depth gives the full silhouette, the scene's depth which parts of it are seen. Pixels outside
// the silhouette within `width` of it take the line: solid near seen coverage, dotted near hidden coverage.
char const *const kRingShader = R"(
float linearDepth(float d) {
    return projC / ((2.0 * d - 1.0) + projA);
}
vec2 coverageAt(ivec2 p) {
    p = clamp(p, ivec2(0), ivec2(screenSize) - ivec2(1));
    float m = HgiTexelFetch_maskDepth(p).x;
    if (m >= 1.0) return vec2(0.0);
    if (hasScene == 0) return vec2(1.0, 1.0);
    float s = HgiTexelFetch_sceneDepth(p).x;
    float lm = linearDepth(m), ls = linearDepth(s);
    bool seen = s >= 1.0 || lm <= ls * (1.0 + relSlack);
    return vec2(1.0, seen ? 1.0 : 0.0);
}
void main(void) {
    vec2 fc = uvOut * screenSize;
    ivec2 p = ivec2(fc);
    vec4 col = HgiTexelFetch_colorIn(p);
    vec2 here = coverageAt(p);
    if (here.x >= 1.0) { hd_FragColor = col; return; }
    int reach = int(ceil(lineWidth)) + 1;
    float solid = 0.0, any = 0.0;
    vec2 toward = vec2(0.0);
    for (int dy = -reach; dy <= reach; ++dy) {
        for (int dx = -reach; dx <= reach; ++dx) {
            vec2 c = coverageAt(p + ivec2(dx, dy));
            if (c.x <= 0.0) continue;
            float d = length(vec2(dx, dy));
            any = max(any, clamp(lineWidth + c.x - d, 0.0, 1.0));
            if (c.y > 0.0) solid = max(solid, clamp(lineWidth + c.y - d, 0.0, 1.0));
            toward += c.x * vec2(dx, dy);
        }
    }
    float along = abs(toward.y) >= abs(toward.x) ? fc.x : fc.y;
    float m = mod(along, 2.0 * dashLength);
    float dotOn = clamp(0.5 * dashLength - abs(m - 0.5 * dashLength) + 0.5, 0.0, 1.0);
    float a = max(solid, any * dotOn) * (1.0 - here.x);
    hd_FragColor = vec4(mix(col.rgb, ringColor.rgb, a * ringColor.a), col.a);
}
)";

// Curves and points leave many small holes, each of which would get a ring of its own. A hole with coverage on both
// sides of it, in any of four directions and within `gap` pixels, takes the nearer of the two depths.
char const *const kCloseShader = R"(
float depthAt(ivec2 p) {
    return HgiTexelFetch_maskDepth(clamp(p, ivec2(0), ivec2(screenSize) - ivec2(1))).x;
}
void main(void) {
    ivec2 p = ivec2(uvOut * screenSize);
    float m = depthAt(p);
    if (m >= 1.0) {
        for (int k = 0; k < 4; ++k) {
            ivec2 dir = ivec2(k == 1 ? 0 : 1, k == 0 ? 0 : (k == 3 ? -1 : 1));
            float a = 1.0, b = 1.0;
            for (int i = 1; i <= int(gap); ++i) {
                if (a >= 1.0) a = depthAt(p + i * dir);
                if (b >= 1.0) b = depthAt(p - i * dir);
            }
            if (a < 1.0 && b < 1.0) m = min(m, min(a, b));
        }
    }
    hd_FragColor = vec4(m);
}
)";

// Storm draws nothing with a practically endless far plane (1e30, say). Depths keep their float values: at this
// ratio the far plane no longer shows in them.
GfMatrix4d LimitFar(GfMatrix4d proj)
{
    constexpr double maxRatio = 1e12;
    if (proj[2][3] != -1.0) return proj;  // orthographic
    const double nearPlane = proj[3][2] / (proj[2][2] - 1.0);
    if (!(nearPlane > 0.0) || proj[2][2] + 1.0 < -2.0 / maxRatio) return proj;
    proj[2][2] = -(maxRatio + 1.0) / (maxRatio - 1.0);
    proj[3][2] = -2.0 * nearPlane * maxRatio / (maxRatio - 1.0);
    return proj;
}

struct RingConstants {
    float screenSize[2];
    float lineWidth, dashLength;
    float ringColor[4];
    float projA, projC, relSlack;
    int hasScene;
};
}  // namespace

HgiTextureHandle SelectionOutline::_CloseGaps(HgiTextureHandle const &mask)
{
    GfVec3i const dims = mask->GetDescriptor().dimensions;
    if (!_closed || _closed->GetDescriptor().dimensions != dims) {
        if (_closed) _hgi->DestroyTexture(&_closed);
        HgiTextureDesc d;
        d.debugName = "HydraHost outline closed mask";
        d.format = HgiFormatFloat32;
        d.dimensions = dims;
        d.usage = HgiTextureUsageBitsColorTarget | HgiTextureUsageBitsShaderRead;
        _closed = _hgi->CreateTexture(d);
    }
    if (!_close) {
        HgiShaderFunctionDesc fd;
        fd.debugName = "HydraHost outline gaps";
        HgiShaderFunctionAddTexture(&fd, "maskDepth", 0);
        HgiShaderFunctionAddConstantParam(&fd, "screenSize", "vec2");
        HgiShaderFunctionAddConstantParam(&fd, "gap", "float");
        fd.shaderCode = kCloseShader;
        _close = std::make_unique<FullscreenPass>(_hgi, fd, uint32_t(sizeof(float[4])));
    }
    float const constants[4] = {float(dims[0]), float(dims[1]), kGap, 0.0f};
    _close->Draw({mask}, _closed, constants);
    return _closed;
}

HgiTextureHandle SelectionOutline::Composite(HgiTextureHandle const &color, HgiTextureHandle const &sceneDepth,
                                             GfMatrix4d const &view, GfMatrix4d const &cameraProj, int w, int h, GfVec4f const &rgba)
{
    if (!color || !_filter->Sync()) return color;
    if (!_EnsureMask()) return color;
    GfMatrix4d const proj = LimitFar(cameraProj);
    Key const k{view, proj, w, h, _filter->Revision()};
    if (!_drawn || !(k == _key)) {
        _DrawMask(view, proj, w, h);
        _key = k;
        _drawn = true;
    }
    HgiTextureHandle mask = MaskDepth();
    if (!mask) return color;

    HgiTextureDesc const &cd = color->GetDescriptor();
    if (!_out || _out->GetDescriptor().dimensions != cd.dimensions || _out->GetDescriptor().format != cd.format) {
        if (_out) _hgi->DestroyTexture(&_out);
        HgiTextureDesc d;
        d.debugName = "HydraHost outline composite";
        d.format = cd.format;
        d.dimensions = cd.dimensions;
        d.usage = HgiTextureUsageBitsColorTarget | HgiTextureUsageBitsShaderRead;
        _out = _hgi->CreateTexture(d);
    }
    if (!_ring) {
        HgiShaderFunctionDesc fd;
        fd.debugName = "HydraHost outline ring";
        HgiShaderFunctionAddTexture(&fd, "colorIn", 0);
        HgiShaderFunctionAddTexture(&fd, "maskDepth", 1);
        HgiShaderFunctionAddTexture(&fd, "sceneDepth", 2);
        HgiShaderFunctionAddConstantParam(&fd, "screenSize", "vec2");
        HgiShaderFunctionAddConstantParam(&fd, "lineWidth", "float");
        HgiShaderFunctionAddConstantParam(&fd, "dashLength", "float");
        HgiShaderFunctionAddConstantParam(&fd, "ringColor", "vec4");
        HgiShaderFunctionAddConstantParam(&fd, "projA", "float");
        HgiShaderFunctionAddConstantParam(&fd, "projC", "float");
        HgiShaderFunctionAddConstantParam(&fd, "relSlack", "float");
        HgiShaderFunctionAddConstantParam(&fd, "hasScene", "int");
        fd.shaderCode = kRingShader;
        _ring = std::make_unique<FullscreenPass>(_hgi, fd, uint32_t(sizeof(RingConstants)));
    }
    // Linear eye depth from a [0,1] window depth: z_ndc = 2d - 1, eye distance = P[3][2] / (z_ndc + P[2][2]) (row vectors).
    RingConstants c{};
    c.screenSize[0] = float(cd.dimensions[0]); c.screenSize[1] = float(cd.dimensions[1]);
    c.lineWidth = kWidth; c.dashLength = kDash;
    for (int i = 0; i < 4; ++i) c.ringColor[i] = rgba[i];
    c.projA = float(proj[2][2]); c.projC = float(proj[3][2]);
    c.relSlack = kRelSlack;
    c.hasScene = sceneDepth ? 1 : 0;
    if (_filter->Thin()) mask = _CloseGaps(mask);
    _ring->Draw({color, mask, sceneDepth ? sceneDepth : mask}, _out, &c);
    return _out;
}
