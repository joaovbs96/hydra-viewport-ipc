// Windows and Linux: the calls that are the same in a WGL and an EGL context.
#include "gl_context.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <GL/gl.h>

void HiddenGlContext::Finish() { glFinish(); }

std::string HiddenGlContext::Describe() const
{
    auto s = [](GLenum e) { auto p = glGetString(e); return p ? std::string((char const *)p) : std::string("?"); };
    return s(GL_VERSION) + " | " + s(GL_RENDERER);
}
