// The only file pair that touches HdLegacyRenderControlInterface (transitional Hydra 2.0 control surface).
#pragma once
#include <pxr/pxr.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/dictionary.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/aov.h>
#include <pxr/imaging/hd/command.h>
#include <pxr/imaging/hd/renderDelegate.h>
#include <pxr/usd/sdf/path.h>

#include <memory>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE
class HdLegacyRenderControlInterface;
class HdRenderer;
class HdRenderBuffer;
PXR_NAMESPACE_CLOSE_SCOPE

class RenderControl {
public:
    explicit RenderControl(PXR_NS::HdLegacyRenderControlInterface *c) : _c(c) {}
    // Null for a renderer without this interface.
    static std::unique_ptr<RenderControl> FromRenderer(PXR_NS::HdRenderer *r);

    void Execute(PXR_NS::SdfPathVector const &taskPaths);
    bool AreTasksConverged(PXR_NS::SdfPathVector const &taskPaths) const;
    bool GetTaskContextData(PXR_NS::TfToken const &name, PXR_NS::VtValue *data) const;
    void SetTaskContextData(PXR_NS::TfToken const &name, PXR_NS::VtValue const &data);

    PXR_NS::HdAovDescriptor GetDefaultAovDescriptor(PXR_NS::TfToken const &name) const;
    PXR_NS::HdRenderBuffer *GetRenderBuffer(PXR_NS::SdfPath const &path) const;
    bool RequiresStormTasks() const;

    std::vector<PXR_NS::HdRenderSettingDescriptor> GetRenderSettingDescriptors() const;
    PXR_NS::VtValue GetRenderSetting(PXR_NS::TfToken const &name) const;
    void SetRenderSetting(PXR_NS::TfToken const &name, PXR_NS::VtValue const &value);
    PXR_NS::TfTokenVector GetRenderSettingsNamespaces() const;

    std::vector<PXR_NS::HdCommandDescriptor> GetCommandDescriptors() const;
    bool InvokeCommand(PXR_NS::TfToken const &name, PXR_NS::HdCommandArgs const &args);

    bool IsPauseSupported() const;
    bool Pause();
    bool Resume();
    bool Stop(bool blocking);

    PXR_NS::VtDictionary GetRenderStats() const;

private:
    PXR_NS::HdLegacyRenderControlInterface *_c;
};
