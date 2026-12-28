#include "render_control.h"

#include <pxr/imaging/hd/legacyRenderControlInterface.h>
#include <pxr/imaging/hd/renderBuffer.h>
#include <pxr/imaging/hd/renderer.h>

PXR_NAMESPACE_USING_DIRECTIVE

void RenderControl::Execute(SdfPathVector const &p) { _c->Execute(p); }
bool RenderControl::AreTasksConverged(SdfPathVector const &p) const { return _c->AreTasksConverged(p); }
bool RenderControl::GetTaskContextData(TfToken const &n, VtValue *d) const { return _c->GetTaskContextData(n, d); }
void RenderControl::SetTaskContextData(TfToken const &n, VtValue const &d) { _c->SetTaskContextData(n, d); }
HdAovDescriptor RenderControl::GetDefaultAovDescriptor(TfToken const &n) const { return _c->GetDefaultAovDescriptor(n); }
HdRenderBuffer *RenderControl::GetRenderBuffer(SdfPath const &p) const { return _c->GetRenderBuffer(p); }
bool RenderControl::RequiresStormTasks() const { return _c->RequiresStormTasks(); }
std::vector<HdRenderSettingDescriptor> RenderControl::GetRenderSettingDescriptors() const { return _c->GetRenderSettingDescriptors(); }
VtValue RenderControl::GetRenderSetting(TfToken const &n) const { return _c->GetRenderSetting(n); }
void RenderControl::SetRenderSetting(TfToken const &n, VtValue const &v) { _c->SetRenderSetting(n, v); }
TfTokenVector RenderControl::GetRenderSettingsNamespaces() const { return _c->GetRenderSettingsNamespaces(); }
std::vector<HdCommandDescriptor> RenderControl::GetCommandDescriptors() const { return _c->GetCommandDescriptors(); }
bool RenderControl::InvokeCommand(TfToken const &n, HdCommandArgs const &a) { return _c->InvokeCommand(n, a); }
bool RenderControl::IsPauseSupported() const { return _c->IsPauseSupported(); }
bool RenderControl::Pause() { return _c->Pause(); }
bool RenderControl::Resume() { return _c->Resume(); }
bool RenderControl::Stop(bool blocking) { return _c->Stop(blocking); }
VtDictionary RenderControl::GetRenderStats() const { return _c->GetRenderStats(); }

std::unique_ptr<RenderControl> RenderControl::FromRenderer(HdRenderer *r)
{
    HdLegacyRenderControlInterface *const c = r ? r->GetLegacyRenderControl() : nullptr;
    return c ? std::make_unique<RenderControl>(c) : nullptr;
}
