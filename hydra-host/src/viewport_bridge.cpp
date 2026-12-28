#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "viewport_bridge.h"

#include <pxr/imaging/garch/glApi.h>
#include <pxr/imaging/hgiGL/texture.h>

#include <chrono>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
PXR_NAMESPACE_USING_DIRECTIVE

namespace {
typedef HANDLE(WINAPI *DXOpenDeviceFn)(void *);
typedef BOOL(WINAPI *DXCloseDeviceFn)(HANDLE);
typedef HANDLE(WINAPI *DXRegisterObjectFn)(HANDLE, void *, GLuint, GLenum, GLenum);
typedef BOOL(WINAPI *DXUnregisterObjectFn)(HANDLE, HANDLE);
typedef BOOL(WINAPI *DXLockObjectsFn)(HANDLE, GLint, HANDLE *);
typedef BOOL(WINAPI *DXUnlockObjectsFn)(HANDLE, GLint, HANDLE *);
typedef const char *(WINAPI *GetExtensionsStringFn)(HDC);
constexpr GLenum kAccessReadWrite = 0x0001;
double NowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}

struct ViewportBridge::Impl {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    bool ok = false;
    DXOpenDeviceFn open = nullptr;
    DXCloseDeviceFn close = nullptr;
    DXRegisterObjectFn reg = nullptr;
    DXUnregisterObjectFn unreg = nullptr;
    DXLockObjectsFn lock = nullptr;
    DXUnlockObjectsFn unlock = nullptr;
    HANDLE interopDev = nullptr, obj = nullptr;
    ComPtr<ID3D11Texture2D> priv;
    GLuint glTex = 0, drawFbo = 0, readFbo = 0;
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;

    void DropTarget()
    {
        if (obj) { unreg(interopDev, obj); obj = nullptr; }
        if (drawFbo) { glDeleteFramebuffers(1, &drawFbo); drawFbo = 0; }
        if (glTex) { glDeleteTextures(1, &glTex); glTex = 0; }
        priv.Reset();
    }

    bool EnsureTarget(UINT nw, UINT nh, DXGI_FORMAT nf)
    {
        if (priv && nw == w && nh == h && nf == fmt) return true;
        DropTarget();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = nw; d.Height = nh; d.MipLevels = 1; d.ArraySize = 1; d.Format = nf;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &priv))) { priv.Reset(); return false; }
        glGenTextures(1, &glTex);
        obj = reg(interopDev, priv.Get(), glTex, GL_TEXTURE_2D, kAccessReadWrite);
        if (!obj) { std::fprintf(stderr, "[bridge] wglDXRegisterObjectNV failed %lu\n", GetLastError()); DropTarget(); return false; }
        if (!lock(interopDev, 1, &obj)) { DropTarget(); return false; }
        glGenFramebuffers(1, &drawFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, drawFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, glTex, 0);
        const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        unlock(interopDev, 1, &obj);
        if (!complete) { DropTarget(); return false; }
        w = nw; h = nh; fmt = nf;
        return true;
    }
};

ViewportBridge::ViewportBridge(ID3D11Device *dev, ID3D11DeviceContext *ctx) : _i(new Impl)
{
    _i->dev = dev; _i->ctx = ctx;
    auto getExt = (GetExtensionsStringFn)wglGetProcAddress("wglGetExtensionsStringARB");
    const char *ext = getExt ? getExt(wglGetCurrentDC()) : nullptr;
    if (!ext || !std::strstr(ext, "WGL_NV_DX_interop2")) return;
    _i->open = (DXOpenDeviceFn)wglGetProcAddress("wglDXOpenDeviceNV");
    _i->close = (DXCloseDeviceFn)wglGetProcAddress("wglDXCloseDeviceNV");
    _i->reg = (DXRegisterObjectFn)wglGetProcAddress("wglDXRegisterObjectNV");
    _i->unreg = (DXUnregisterObjectFn)wglGetProcAddress("wglDXUnregisterObjectNV");
    _i->lock = (DXLockObjectsFn)wglGetProcAddress("wglDXLockObjectsNV");
    _i->unlock = (DXUnlockObjectsFn)wglGetProcAddress("wglDXUnlockObjectsNV");
    if (!_i->open || !_i->reg || !_i->lock || !_i->unlock || !_i->unreg || !_i->close) return;
    _i->interopDev = _i->open(dev);
    if (!_i->interopDev) return;
    glGenFramebuffers(1, &_i->readFbo);
    _i->ok = true;
}

ViewportBridge::~ViewportBridge()
{
    if (!_i) return;
    if (_i->ok) {
        _i->DropTarget();
        if (_i->readFbo) glDeleteFramebuffers(1, &_i->readFbo);
        _i->close(_i->interopDev);
    }
}

bool ViewportBridge::InteropOk() const { return _i->ok; }

bool ViewportBridge::CopyToSlot(HgiTextureHandle const &src, ID3D11Texture2D *slot, bool syncTiming, BridgeTiming *t)
{
    if (!_i->ok || !src || !slot) return false;
    D3D11_TEXTURE2D_DESC sd;
    slot->GetDesc(&sd);
    HgiTextureDesc const &d = src->GetDescriptor();
    if ((UINT)d.dimensions[0] != sd.Width || (UINT)d.dimensions[1] != sd.Height) return false;
    if (!_i->EnsureTarget(sd.Width, sd.Height, sd.Format)) return false;
    const GLuint srcId = static_cast<HgiGLTexture *>(src.Get())->GetTextureId();
    if (!_i->lock(_i->interopDev, 1, &_i->obj)) return false;
    if (syncTiming) glFinish();
    const double tb = NowMs();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, _i->readFbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcId, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, _i->drawFbo);
    glBlitFramebuffer(0, 0, sd.Width, sd.Height, 0, 0, sd.Width, sd.Height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (syncTiming) glFinish(); else glFlush();
    if (t) t->blitMs = NowMs() - tb;
    _i->unlock(_i->interopDev, 1, &_i->obj);
    _i->ctx->CopyResource(slot, _i->priv.Get());
    return true;
}
