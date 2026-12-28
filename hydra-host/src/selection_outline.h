// Selection outline for any render delegate: a constant-width ring around the selection's silhouette,
// solid where visible and dotted where hidden, composited by the host into the final colour texture.
// The delegate never knows: the mask is a separate Storm renderer fed by a filtered view of the same scene.
#pragma once
#include <pxr/pxr.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/pluginRendererUniqueHandle.h>
#include <pxr/imaging/hd/mergingSceneIndex.h>
#include <pxr/imaging/hd/retainedSceneIndex.h>
#include <pxr/imaging/hdx/freeCameraPrimDataSource.h>
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/imaging/hgi/texture.h>

#include <map>
#include <memory>
#include <set>
#include <string>

class FullscreenPass;
class RenderControl;

// Keeps only what the selection draws: the subtrees of prims carrying Hydra's `selections` data, their ancestors
// as typeless prims, and the instancers named by nested instance indices with their instances masked to the selected ones.
class OutlineMaskSceneIndex;
using OutlineMaskSceneIndexRefPtr = PXR_NS::TfRefPtr<OutlineMaskSceneIndex>;
class OutlineMaskSceneIndex final : public PXR_NS::HdSingleInputFilteringSceneIndexBase {
public:
    static OutlineMaskSceneIndexRefPtr New(PXR_NS::HdSceneIndexBaseRefPtr const &input);
    // Applies pending selection changes (sends the downstream notices). Returns true when something is selected.
    bool Sync();
    uint64_t Revision() const { return _rev; }  // bumped by anything the mask would draw differently
    bool Thin() const { return _thin; }  // the selection draws curves or points

    PXR_NS::HdSceneIndexPrim GetPrim(PXR_NS::SdfPath const &path) const override;
    PXR_NS::SdfPathVector GetChildPrimPaths(PXR_NS::SdfPath const &path) const override;

protected:
    explicit OutlineMaskSceneIndex(PXR_NS::HdSceneIndexBaseRefPtr const &input);
    void _PrimsAdded(PXR_NS::HdSceneIndexBase const &, PXR_NS::HdSceneIndexObserver::AddedPrimEntries const &e) override;
    void _PrimsRemoved(PXR_NS::HdSceneIndexBase const &, PXR_NS::HdSceneIndexObserver::RemovedPrimEntries const &e) override;
    void _PrimsDirtied(PXR_NS::HdSceneIndexBase const &, PXR_NS::HdSceneIndexObserver::DirtiedPrimEntries const &e) override;

private:
    struct Sel { bool all = false; std::map<PXR_NS::SdfPath, std::set<int>> instances; };
    bool _ReadSelection(PXR_NS::SdfPath const &p, Sel *out) const;
    void _Rebuild();
    bool _Under(PXR_NS::SdfPath const &p) const;   // at or below a root
    bool _Above(PXR_NS::SdfPath const &p) const;   // strict ancestor of a kept path
    bool _Kept(PXR_NS::SdfPath const &p) const { return _Under(p) || _masks.count(p); }

    std::map<PXR_NS::SdfPath, Sel> _selected;      // prims whose `selections` data is non-empty
    bool _dirty = false;
    std::set<PXR_NS::SdfPath> _roots;              // drawn subtrees
    std::map<PXR_NS::SdfPath, std::set<int>> _masks;  // instancer -> selected instance indices
    bool _thin = false;
    uint64_t _rev = 1;
};

class SelectionOutline {
public:
    // `input`: the scene before any renderer's scene index plugins (the host's scene globals level).
    SelectionOutline(PXR_NS::Hgi *hgi, PXR_NS::HdSceneIndexBaseRefPtr const &input, std::string const &instanceId);
    ~SelectionOutline();

    // Runs after the main Execute. Returns the texture to publish: `color` itself when nothing is selected.
    PXR_NS::HgiTextureHandle Composite(PXR_NS::HgiTextureHandle const &color, PXR_NS::HgiTextureHandle const &sceneDepth,
                                       PXR_NS::GfMatrix4d const &view, PXR_NS::GfMatrix4d const &proj, int w, int h,
                                       PXR_NS::GfVec4f const &rgba);

private:
    // Line width, dash length and the gap closed between thin prims, in pixels.
    static constexpr float kWidth = 2.0f, kDash = 3.0f, kGap = 4.0f;
    // Depth slack, a part of the linear eye depth.
    static constexpr float kRelSlack = 5e-3f;

    PXR_NS::HgiTextureHandle MaskDepth() const;
    bool _EnsureMask();
    void _DrawMask(PXR_NS::GfMatrix4d const &view, PXR_NS::GfMatrix4d const &proj, int w, int h);
    PXR_NS::HgiTextureHandle _CloseGaps(PXR_NS::HgiTextureHandle const &mask);

    PXR_NS::Hgi *_hgi;
    std::string _id;
    OutlineMaskSceneIndexRefPtr _filter;

    // The mask renderer (lazy).
    PXR_NS::HdRetainedSceneIndexRefPtr _tasks;
    PXR_NS::HdMergingSceneIndexRefPtr _merge;
    PXR_NS::HdSceneIndexBaseRefPtr _terminal;
    PXR_NS::HdPluginRendererUniqueHandle _renderer;
    std::unique_ptr<RenderControl> _rc;
    PXR_NS::HdxFreeCameraPrimDataSource::Handle _cam;
    PXR_NS::SdfPath _root, _taskPath, _camPath, _depthPath;

    struct Key {
        PXR_NS::GfMatrix4d view{0.0}, proj{0.0};
        int w = 0, h = 0;
        uint64_t rev = 0;
        bool operator==(Key const &o) const { return view == o.view && proj == o.proj && w == o.w && h == o.h && rev == o.rev; }
    } _key;
    bool _drawn = false, _failed = false;  // _failed: there is no mask renderer, so no outline
    int _bufW = 0, _bufH = 0;

    std::unique_ptr<FullscreenPass> _ring, _close;
    PXR_NS::HgiTextureHandle _out, _closed;
};
