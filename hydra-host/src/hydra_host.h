// A USD stage, a Hydra 2.0 renderer and the scene index chain between them, built in the order of OpenUSD's
// UsdImagingGLEngine. The app edits USD, sets the viewport and asks what the renderer offers.
#pragma once
#include "aov_display.h"
#include "fullscreen_pass.h"
#include "gl_context.h"
#include "render_control.h"
#include "selection_outline.h"

#include <pxr/pxr.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/range3d.h>
#include <pxr/base/vt/dictionary.h>
#include <pxr/imaging/hd/command.h>
#include <pxr/imaging/hd/mergingSceneIndex.h>
#include <pxr/imaging/hd/rendererPluginHandle.h>
#include <pxr/imaging/hd/pluginRendererUniqueHandle.h>
#include <pxr/imaging/hd/noticeBatchingSceneIndex.h>
#include <pxr/imaging/hdsi/sceneGlobalsSceneIndex.h>
#include <pxr/imaging/glf/simpleLightingContext.h>
#include <pxr/imaging/hdx/selectionTracker.h>
#include <pxr/imaging/hdx/taskControllerSceneIndex.h>
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usdImaging/usdImaging/sceneIndex.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

struct HostImage {
    int width = 0, height = 0, channels = 4;
    std::vector<float> rgba;  // top-down rows of `channels` floats, linear or display-encoded as the display transform dictates
};

struct RendererInfo {
    PXR_NS::TfToken id;
    std::string displayName;
};

class HydraHost {
public:
    explicit HydraHost(std::string const &viewportId = "viewport0");
    ~HydraHost();

    // Stage and renderer lifetime.
    // Replaces the root layer through the stage scene index (UsdImagingSceneIndex::SetStage); renderer kept.
    // Empty url: an empty in-memory stage. The session layer (slots) carries over; on failure the old stage stays.
    bool OpenStage(std::string const &url, std::string *error = nullptr);
    bool SetRenderer(PXR_NS::TfToken const &rendererId);  // tears down and rebuilds every Hydra object
    // Builds the current renderer again; `initial` goes to SetRenderSetting before any prim reaches it.
    bool RecreateRenderer(PXR_NS::HdRenderSettingsMap const &initial);
    PXR_NS::TfToken GetRenderer() const { return _rendererId; }

    // USD edits. A named slot is one session sublayer; re-applying the slot replaces it.
    bool ApplyUsda(std::string const &usda, std::string const &slot);
    void ClearUsda(std::string const &slot);
    void SetActiveRenderSettingsPrim(PXR_NS::SdfPath const &path);
    void SetTime(PXR_NS::UsdTimeCode t);
    PXR_NS::UsdTimeCode Time() const { return _time; }
    PXR_NS::GfRange3d StageBounds() const;  // now, slots included; empty for an empty stage

    // The viewport.
    void SetViewportSize(int w, int h);
    void SetDisplayedAov(PXR_NS::TfToken const &aov);
    void SetFreeCamera(PXR_NS::GfMatrix4d const &view, PXR_NS::GfMatrix4d const &proj);
    void SetSceneCamera(PXR_NS::SdfPath const &path);
    // The matrices the render tasks use. False without a camera.
    bool CurrentCamera(PXR_NS::GfMatrix4d *view, PXR_NS::GfMatrix4d *proj) const;
    void SetSelection(PXR_NS::SdfPathVector const &paths);
    // Picks at a viewport pixel (origin top left) with Hydra's pick task; prim is the USD path from the prim origin info.
    struct PickResult { bool hit = false; PXR_NS::SdfPath prim; PXR_NS::GfVec3d point; };
    PickResult Pick(int x, int y);
    void SetSelectionColor(PXR_NS::GfVec4f const &color) { _selColor = color; }  // of the outline
    bool Pause();
    bool Resume();
    // colorspace: the OCIO name of the renderer's output (empty: the config's default role, else scene_linear).
    void SetDisplayTransform(PXR_NS::TfToken const &mode, std::string const &display = {}, std::string const &view = {},
                             std::string const &colorspace = {},
                             std::string const &config = {});
    PXR_NS::TfToken const &DisplayMode() const { return _ccMode; }
    // Clear value of the colour AOV (UsdImagingGLEngine's clearColor); unset keeps the delegate's default.
    // A clear alpha below 1 opts into alpha: the display transform then runs on straight colour (see AlphaAware).
    void SetColorClearValue(PXR_NS::GfVec4f const &rgba);
    // Premultiplied colour AOVs: unpremultiply, colour-correct, premultiply again (rgb = 0 where a = 0).
    // Active with opt-in alpha, a displayed colour AOV and a display transform other than disabled.
    bool AlphaAware() const;
    bool straightAlpha = false;     // ColorTexture has straight colours, for an app that multiplies them itself
    bool straightForFile = false;   // set while a file is drawn: AlphaAware whatever the clear value
    // Lights that are not in the scene, for renderers that take them. None by default.
    void SetHostLights(PXR_NS::GlfSimpleLightingContextRefPtr const &lighting);

    // What the renderer offers, and pass-through.
    static std::vector<RendererInfo> ListRenderers();  // from the plugin registry, without a GL context
    std::vector<PXR_NS::HdRenderSettingDescriptor> RenderSettingDescriptors() const;
    std::vector<PXR_NS::TfToken> AovNames(std::vector<PXR_NS::TfToken> const &extraCandidates = {}) const;
    std::vector<PXR_NS::HdCommandDescriptor> CommandDescriptors() const;
    bool Invoke(PXR_NS::TfToken const &command, PXR_NS::HdCommandArgs const &args = {});
    PXR_NS::VtDictionary RenderStats() const;
    PXR_NS::VtValue GetRenderSetting(PXR_NS::TfToken const &key) const;

    // Frame loop. Render() runs one Execute; Converged() reports the rendering tasks.
    void Render();
    bool Converged() const;
    // Reads any colour or depth texture of this host (depth lands in rgb), top-down.
    bool ReadTexture(PXR_NS::HgiTextureHandle const &tex, HostImage &out);
    // Maps the render buffer of an AOV the tasks render now (before colour correction), top-down, its own channels.
    bool ReadRenderBuffer(PXR_NS::TfToken const &aov, HostImage &out, std::string *why = nullptr);

    // For front ends that move the final image themselves: the colour texture (null before the first Execute).
    PXR_NS::HgiTextureHandle ColorTexture() const;
    PXR_NS::Hgi *GetHgi() const { return _hgi.get(); }
    PXR_NS::UsdStageRefPtr Stage() const { return _stage; }
    void MakeCurrent() { _gl.MakeCurrent(); }
    // The end, in this order. Stops the render and waits for it.
    void StopRender();
    // Waits until the GPU has done everything submitted in the graphics context.
    void FinishDrawing() { _gl.MakeCurrent(); _gl.Finish(); }
    // Releases the renderer, the stage and Hgi; the destructor does it when it was not done, then releases the context.
    void Close();
    // The colour texture before the outline was composited, premultiplied.
    PXR_NS::HgiTextureHandle RawColorTexture() const;

    std::string GlInfo() const { return _gl.Describe(); }
    std::string HgiApi() const { return _hgi ? std::string(_hgi->GetAPIName().GetText()) : std::string(); }
    int Width() const { return _w; }
    int Height() const { return _h; }

private:
    void Build(PXR_NS::TfToken const &rendererId, PXR_NS::HdRenderSettingsMap const &initial = {});
    void Teardown();
    void ApplyViewportState();
    void ApplyDisplayTransform();
    void ApplyColorClearValue();
    void AlphaPass(bool premultiply);
    // Draws `src` into `target`, made to fit, with its colours multiplied with their alpha or divided by it.
    void DrawAlpha(PXR_NS::HgiTextureHandle const &src, PXR_NS::HgiTextureHandle &target, bool premultiply);
    // Shows the current AOV through its mapping (aov_display.h) in place of Hydra's visualisation. False when the
    // AOV has none, or its texture is not the floats the mapping reads.
    bool AovPass();
    AovRange SceneRange();
    void MirrorRenderSettings();
    // Hands the stage's edits to Hydra, their notices in one batch.
    void ApplyPendingUpdates();
    void TouchEditedMaterials(PXR_NS::SdfPathVector const &specPaths);
    static PXR_NS::SdfPathVector PrimSpecPaths(PXR_NS::SdfLayerHandle const &layer);
    // The renderer's depth AOV from the task context, if it has one.
    PXR_NS::HgiTextureHandle SceneDepthTexture() const;

    HiddenGlContext _gl;
    std::string _viewportId;
    PXR_NS::HgiUniquePtr _hgi;
    PXR_NS::UsdStageRefPtr _stage;
    PXR_NS::UsdStageRefPtr _retiredStage;  // the stage an open replaced, released after the next Execute
    std::map<std::string, PXR_NS::SdfLayerRefPtr> _slots;
    std::map<std::string, PXR_NS::SdfPathVector> _slotSpecs;  // prim specs each slot authored last
    PXR_NS::SdfLayerRefPtr _touch;                              // session layer for the material invalidation (see TouchEditedMaterials)
    int64_t _touchRev = 0;

    // Hydra objects, destroyed in reverse order by Teardown().
    PXR_NS::HdMergingSceneIndexRefPtr _merging;
    PXR_NS::HdsiSceneGlobalsSceneIndexRefPtr _globals;
    PXR_NS::HdSceneIndexBaseRefPtr _terminal;
    PXR_NS::HdPluginRendererUniqueHandle _renderer;
    PXR_NS::UsdImagingSceneIndexRefPtr _usd;
    PXR_NS::HdxTaskControllerSceneIndexRefPtr _tc;
    std::unique_ptr<RenderControl> _rc;
    std::unique_ptr<SelectionOutline> _outline;  // composited at the end of Render
    PXR_NS::HgiTextureHandle _published;  // the outline composite or the straight colours of the last Render, or null
    std::unique_ptr<FullscreenPass> _alphaPass;
    PXR_NS::HgiTextureHandle _alphaTex;   // target of the alpha passes, handed to the tasks as `color`
    PXR_NS::HgiTextureHandle _straightTex;  // the last picture with straight colours
    std::unique_ptr<FullscreenPass> _aovPass;
    PXR_NS::HgiTextureHandle _aovTex;     // target of the AOV pass, handed on as `color`
    AovRange _sceneRange;                 // the stage's bounds, for world positions
    bool _sceneRangeStale = true;
    PXR_NS::HdxSelectionTrackerSharedPtr _sel;
    PXR_NS::TfToken _rendererId;

    // Viewport state kept across renderer switches.
    int _w = 512, _h = 512;
    PXR_NS::TfToken _aov;
    bool _freeCam = false;
    PXR_NS::GfMatrix4d _view{1.0}, _proj{1.0};
    PXR_NS::SdfPath _camPath;
    PXR_NS::SdfPathVector _selected;
    PXR_NS::GfVec4f _selColor{1.0f, 1.0f, 0.0f, 1.0f};
    bool _hasClear = false;
    PXR_NS::GfVec4f _clear{0.0f};
    PXR_NS::TfToken _ccMode;
    std::string _ccDisplay, _ccView, _ccColorspace, _ccConfig;
    PXR_NS::GlfSimpleLightingContextRefPtr _lights;
    PXR_NS::SdfPath _settingsPrim;
    PXR_NS::UsdTimeCode _time = PXR_NS::UsdTimeCode::Default();
    bool _paused = false;
    std::map<PXR_NS::TfToken, PXR_NS::VtValue> _mirrored;
    std::map<PXR_NS::TfToken, PXR_NS::VtValue> _declaredSettings;  // setting descriptor keys and defaults of the renderer
};
