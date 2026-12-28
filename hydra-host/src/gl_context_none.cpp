// macOS: no GL context. Hgi::CreatePlatformDefaultHgi gives HgiMetal, which needs none.
#include "gl_context.h"

HiddenGlContext::HiddenGlContext() = default;
HiddenGlContext::~HiddenGlContext() = default;
void HiddenGlContext::MakeCurrent() {}
void HiddenGlContext::Finish() {}  // Metal's command buffers keep what they use until they are done
std::string HiddenGlContext::Describe() const { return "none (Metal)"; }
