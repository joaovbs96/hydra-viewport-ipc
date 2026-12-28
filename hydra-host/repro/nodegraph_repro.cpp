// An edit of a node graph's input does not arrive through UsdImagingSceneIndex (README.md). Prints the notices and the
// value of /Mat/NG/Inner.inputs:in1, which is connected to that input. Exit code 0: the new value arrives, 1: it does not.
#include <pxr/pxr.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/sceneIndexObserver.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/editContext.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usdImaging/usdImaging/sceneIndex.h>

#include <cstdio>
#include <string>

PXR_NAMESPACE_USING_DIRECTIVE

struct Notices : HdSceneIndexObserver {
    void PrimsAdded(HdSceneIndexBase const &, AddedPrimEntries const &) override {}
    void PrimsRemoved(HdSceneIndexBase const &, RemovedPrimEntries const &) override {}
    void PrimsRenamed(HdSceneIndexBase const &, RenamedPrimEntries const &) override {}
    void PrimsDirtied(HdSceneIndexBase const &, DirtiedPrimEntries const &e) override
    {
        for (auto const &d : e) {
            std::string l;
            for (HdDataSourceLocator const &loc : d.dirtyLocators) l += " " + loc.GetString();
            std::printf("  dirtied %s:%s\n", d.primPath.GetText(), l.c_str());
        }
    }
};

// Prints every copy of the input's value below `ds`. True when all of them are `want`.
static bool Print(HdDataSourceBaseHandle const &ds, std::string const &path, GfVec3f const &want)
{
    bool same = true;
    if (auto c = HdContainerDataSource::Cast(ds)) {
        for (TfToken const &n : c->GetNames()) same = Print(c->Get(n), path + "|" + n.GetString(), want) && same;
    } else if (auto s = HdSampledDataSource::Cast(ds); s && TfStringEndsWith(path, "Inner|parameters|in1|value")) {
        VtValue const v = s->GetValue(0);
        std::printf("  %s = %s\n", path.c_str(), TfStringify(v).c_str());
        same = v == VtValue(want);
    }
    return same;
}

int main(int argc, char **argv)
{
    UsdStageRefPtr const stage = argc == 2 ? UsdStage::Open(argv[1]) : nullptr;
    UsdAttribute const tint = stage ? stage->GetAttributeAtPath(SdfPath("/Mat/NG.inputs:tint")) : UsdAttribute();
    if (!tint) { std::fprintf(stderr, "usage: nodegraph_repro nodegraph_interface_input.usda\n"); return 2; }
    UsdImagingSceneIndexRefPtr si = UsdImagingSceneIndex::New(nullptr, [](HdSceneIndexBaseRefPtr const &in) { return in; });
    si->SetStage(stage);
    Notices notices;
    si->AddObserver(HdSceneIndexObserverPtr(&notices));
    GfVec3f before(0), after(0.9f, 0.1f, 0.1f);
    tint.Get(&before);
    std::printf("before:\n");
    Print(si->GetPrim(SdfPath("/Mat")).dataSource, "", before);
    {
        UsdEditContext const session(stage, stage->GetSessionLayer());
        tint.Set(after);
    }
    si->ApplyPendingUpdates();
    std::printf("after the edit to %s:\n", TfStringify(after).c_str());
    bool const arrived = Print(si->GetPrim(SdfPath("/Mat")).dataSource, "", after);
    si->RemoveObserver(HdSceneIndexObserverPtr(&notices));
    std::printf(arrived ? "the new value arrives\n" : "the old value stays\n");
    return arrived ? 0 : 1;
}
