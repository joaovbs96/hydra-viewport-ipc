// Windows: a WGL OpenGL 4.5 compatibility context on a window that is never shown.
#include "gl_context.h"

#include <windows.h>
#include <GL/gl.h>

namespace {
constexpr int WGL_CONTEXT_MAJOR_VERSION_ARB = 0x2091;
constexpr int WGL_CONTEXT_MINOR_VERSION_ARB = 0x2092;
constexpr int WGL_CONTEXT_PROFILE_MASK_ARB = 0x9126;
constexpr int WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB = 0x2;
using CreateCtxAttribs = HGLRC(WINAPI *)(HDC, HGLRC, int const *);
using GenVertexArrays = void(WINAPI *)(GLsizei, GLuint *);
using BindVertexArray = void(WINAPI *)(GLuint);

// The window lives as long as the context: programs that ask every window to close must not take it away.
LRESULT CALLBACK HiddenWindowProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return msg == WM_CLOSE ? 0 : DefWindowProcW(wnd, msg, wp, lp);
}
}

HiddenGlContext::HiddenGlContext()
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = HiddenWindowProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"HydraHostHiddenGl";
    RegisterClassW(&wc);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 16, 16, nullptr, nullptr, inst, nullptr);
    if (!wnd) throw GlContextError("no window for the OpenGL context");
    HDC dc = GetDC(wnd);
    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    int fmt = ChoosePixelFormat(dc, &pfd);
    if (!fmt || !SetPixelFormat(dc, fmt, &pfd)) throw GlContextError("no pixel format for OpenGL");
    // A legacy context bootstraps wglCreateContextAttribsARB; the real one is a 4.5 compatibility context.
    HGLRC boot = wglCreateContext(dc);
    if (!boot || !wglMakeCurrent(dc, boot)) throw GlContextError("no OpenGL context");
    auto create = (CreateCtxAttribs)wglGetProcAddress("wglCreateContextAttribsARB");
    HGLRC rc = nullptr;
    if (create) {
        int const attribs[] = {WGL_CONTEXT_MAJOR_VERSION_ARB, 4, WGL_CONTEXT_MINOR_VERSION_ARB, 5,
                               WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB, 0};
        rc = create(dc, nullptr, attribs);
    }
    // The bootstrap context is current: name what the driver has instead.
    if (!rc) throw GlContextError("no OpenGL 4.5 compatibility context: the driver has " + Describe());
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(boot);
    if (!wglMakeCurrent(dc, rc)) throw GlContextError("wglMakeCurrent failed");
    _wnd = wnd; _dc = dc; _rc = rc;
    // HgiGL expects a bound VAO on a compatibility context.
    auto gen = (GenVertexArrays)wglGetProcAddress("glGenVertexArrays");
    auto bind = (BindVertexArray)wglGetProcAddress("glBindVertexArray");
    if (gen && bind) { gen(1, &_vao); bind(_vao); }
}

HiddenGlContext::~HiddenGlContext()
{
    wglMakeCurrent(nullptr, nullptr);
    if (_rc) wglDeleteContext((HGLRC)_rc);
    if (_dc && _wnd) ReleaseDC((HWND)_wnd, (HDC)_dc);
    if (_wnd) DestroyWindow((HWND)_wnd);
}

void HiddenGlContext::MakeCurrent()
{
    wglMakeCurrent((HDC)_dc, (HGLRC)_rc);
}
