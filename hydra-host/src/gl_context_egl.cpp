// Linux: an EGL OpenGL 4.5 compatibility context with no window, on the first EGL device that can make
// one (no display server needed), else on the default display. Current on a 16x16 pbuffer, or surfaceless
// where there is none.
#include "gl_context.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
using GenVertexArrays = void (*)(GLsizei, GLuint *);
using BindVertexArray = void (*)(GLuint);

bool HasExtension(char const *list, char const *name)
{
    if (!list) return false;
    const size_t n = std::strlen(name);
    for (char const *p = std::strstr(list, name); p; p = std::strstr(p + n, name))
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0')) return true;
    return false;
}

struct Binding {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext rc = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
};

// Makes a current context on the display. On failure the display is terminated and the failed step,
// with its EGL error, is appended to `failures`.
bool TryDisplay(EGLDisplay dpy, std::string const &name, Binding &out, std::string &failures)
{
    Binding c;
    c.dpy = dpy;
    auto fail = [&](char const *step) {
        char code[16];
        std::snprintf(code, sizeof code, " (0x%04x)", (unsigned)eglGetError());
        if (!failures.empty()) failures += "; ";
        failures += name + ": " + step + code;
        if (c.surface != EGL_NO_SURFACE) eglDestroySurface(dpy, c.surface);
        if (c.rc != EGL_NO_CONTEXT) eglDestroyContext(dpy, c.rc);
        if (dpy != EGL_NO_DISPLAY) eglTerminate(dpy);
        return false;
    };
    if (dpy == EGL_NO_DISPLAY) return fail("no display");
    EGLint major = 0, minor = 0;
    if (!eglInitialize(dpy, &major, &minor)) return fail("eglInitialize failed");
    if (!eglBindAPI(EGL_OPENGL_API)) return fail("eglBindAPI(EGL_OPENGL_API) failed");
    EGLint const configAttribs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                    EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    if (!eglChooseConfig(dpy, configAttribs, &config, 1, &configs) || configs < 1) return fail("no EGL config for OpenGL");
    EGLint const contextAttribs[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
                                     EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE};
    c.rc = eglCreateContext(dpy, config, EGL_NO_CONTEXT, contextAttribs);
    if (c.rc == EGL_NO_CONTEXT) return fail("GL 4.5 compatibility context creation failed");
    // Storm's culling on the graphics card draws without a framebuffer of its own: with no surface that is an error, and
    // every object is culled.
    EGLint const pbufferAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    c.surface = eglCreatePbufferSurface(dpy, config, pbufferAttribs);
    if (c.surface == EGL_NO_SURFACE && !HasExtension(eglQueryString(dpy, EGL_EXTENSIONS), "EGL_KHR_surfaceless_context"))
        return fail("eglCreatePbufferSurface failed");
    if (!eglMakeCurrent(dpy, c.surface, c.surface, c.rc)) return fail("eglMakeCurrent failed");
    out = c;
    return true;
}

// Every EGL device in turn, so that no X11 or Wayland server is needed.
bool TryDevices(Binding &out, std::string &failures)
{
    char const *client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (!HasExtension(client, "EGL_EXT_platform_device")) return false;
    auto query = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    auto getDisplay = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!query || !getDisplay) return false;
    EGLint count = 0;
    if (!query(0, nullptr, &count) || count < 1) return false;
    std::vector<EGLDeviceEXT> devices(count);
    if (!query(count, devices.data(), &count)) return false;
    for (EGLint i = 0; i < count; ++i)
        if (TryDisplay(getDisplay(EGL_PLATFORM_DEVICE_EXT, devices[i], nullptr), "EGL device " + std::to_string(i), out, failures))
            return true;
    return false;
}
}  // namespace

HiddenGlContext::HiddenGlContext()
{
    Binding c;
    std::string failures;
    if (!TryDevices(c, failures) && !TryDisplay(eglGetDisplay(EGL_DEFAULT_DISPLAY), "default EGL display", c, failures))
        throw GlContextError("no OpenGL 4.5 compatibility context: " + failures);
    _display = c.dpy; _surface = c.surface; _context = c.rc;
    // HgiGL expects a bound VAO on a compatibility context.
    auto gen = (GenVertexArrays)eglGetProcAddress("glGenVertexArrays");
    auto bind = (BindVertexArray)eglGetProcAddress("glBindVertexArray");
    if (gen && bind) { gen(1, &_vao); bind(_vao); }
}

HiddenGlContext::~HiddenGlContext()
{
    if (!_display) return;
    eglMakeCurrent(_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (_context) eglDestroyContext(_display, _context);
    if (_surface) eglDestroySurface(_display, _surface);
    eglTerminate(_display);
}

void HiddenGlContext::MakeCurrent()
{
    eglBindAPI(EGL_OPENGL_API);  // eglReleaseThread, which a driver can call, takes this away too
    eglMakeCurrent(_display, _surface, _surface, _context);
}
