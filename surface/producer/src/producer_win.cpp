// Viewport surface producer library, Windows: a named pipe to the main process and pool slots in D3D11 textures that both
// processes open. See protocol.h for the wire format.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

#include "pools.h"
#include "producer_common.h"

using Microsoft::WRL::ComPtr;

namespace hvp {

uint64_t WallClockUs()
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (u.QuadPart - 116444736000000000ull) / 10ull;
}

namespace {

using namespace proto;
using namespace detail;

DXGI_FORMAT DxgiFormat(PixelFormat f)
{
    return f == PixelFormat::Rgba16F ? DXGI_FORMAT_R16G16B16A16_FLOAT
         : f == PixelFormat::Rgba8 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
}

uint64_t LuidOf(const DXGI_ADAPTER_DESC1& d)
{
    return (uint64_t(uint32_t(d.AdapterLuid.HighPart)) << 32) | d.AdapterLuid.LowPart;
}

// Synchronous pipe handles serialise a read and a write; overlapped I/O avoids the deadlock.
class Pipe final : public Channel {
public:
    ~Pipe() override
    {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        for (HANDLE ev : {readEv_, writeEv_, stopEv_}) if (ev) CloseHandle(ev);
    }
    bool Open(const std::string& name, uint32_t timeoutMs)
    {
        const ULONGLONG end = GetTickCount64() + timeoutMs;
        for (;;) {
            // Whoever made the pipe can ask who this process runs for, but not act as that user.
            h_ = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (h_ != INVALID_HANDLE_VALUE) break;
            if (GetTickCount64() > end) return false;
            Sleep(20);
        }
        readEv_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        writeEv_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        stopEv_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        return readEv_ && writeEv_ && stopEv_;
    }
    // Ends the reader's call and every later one. The handle stays open for as long as the reader may use it.
    void Stop() { if (stopEv_) SetEvent(stopEv_); }
    bool ReadExact(void* dst, size_t n) override
    {
        auto* p = static_cast<uint8_t*>(dst);
        while (n) {
            DWORD got = 0, want = DWORD(std::min<size_t>(n, 1u << 20));
            if (!Io(true, p, want, &got) || got == 0) return false;
            p += got; n -= got;
        }
        return true;
    }
    bool WriteAll(const void* src, size_t n) override
    {
        auto* p = static_cast<const uint8_t*>(src);
        while (n) {
            DWORD put = 0, want = DWORD(std::min<size_t>(n, 1u << 20));
            if (!Io(false, const_cast<uint8_t*>(p), want, &put) || put == 0) return false;
            p += put; n -= put;
        }
        return true;
    }
private:
    bool Io(bool read, uint8_t* buf, DWORD n, DWORD* done)
    {
        OVERLAPPED ov{};
        HANDLE ev = read ? readEv_ : writeEv_;
        ResetEvent(ev);
        ov.hEvent = ev;
        BOOL ok = read ? ReadFile(h_, buf, n, nullptr, &ov) : WriteFile(h_, buf, n, nullptr, &ov);
        if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
        const HANDLE evs[] = {stopEv_, ev};
        const bool stopped = WaitForMultipleObjects(2, evs, FALSE, INFINITE) == WAIT_OBJECT_0;
        if (stopped) CancelIoEx(h_, &ov);
        // Also after the cancel: the system may write to `ov` and `buf` until the call has ended.
        return GetOverlappedResult(h_, &ov, done, TRUE) && !stopped;
    }
    HANDLE h_ = INVALID_HANDLE_VALUE;
    HANDLE readEv_ = nullptr, writeEv_ = nullptr, stopEv_ = nullptr;
};

struct SlotRes {
    ComPtr<ID3D11Texture2D> tex;
    HANDLE remote = nullptr;  // duplicate for the main process, valid there only
    bool free = true;
};
struct Pool {
    uint32_t gen = 0, w = 0, h = 0;
    bool shared = false;
    PixelFormat fmt = PixelFormat::Bgra8;
    std::vector<SlotRes> slots;
    uint64_t retiredAt = 0;
};

class SurfaceImpl final : public SurfaceCommon {
public:
    explicit SurfaceImpl(const Options& o) : SurfaceCommon(o) { ch_ = &pipe_; }
    ~SurfaceImpl() override { Shutdown(); }

    bool Init(std::string* err) override
    {
        if (!pipe_.Open(opt_.pipeName, opt_.connectTimeoutMs)) { *err = "cannot open pipe " + opt_.pipeName; return false; }
        if (opt_.cpuOnly) adapterName_ = "CPU";
        else if (!InitD3D(err)) return false;
        const uint32_t offered = opt_.cpuOnly ? kCapCpu : kCapTexture | kCapCpu;
        char hello[1024];
        std::snprintf(hello, sizeof hello,
                      "{\"v\":%u,\"vmax\":%u,\"pid\":%lu,\"adapter\":\"%s\",\"luid\":\"%llx\",\"vendor\":%u,\"device\":%u,\"caps\":[%s\"cpu\"],\"capsMask\":%u,\"format\":\"%s\"}",
                      kMinProtocolVersion, kProtocolVersion, GetCurrentProcessId(), JsonEscape(adapterName_).c_str(),
                      static_cast<unsigned long long>(luid_), vendor_, device_id_, opt_.cpuOnly ? "" : "\"texture\",", unsigned(offered),
                      FormatName(opt_.format, false));
        if (!SendJson(kHello, hello)) { *err = "hello failed"; return false; }
        Header h;
        std::vector<uint8_t> body;
        if (!ReadMessage(&h, &body) || h.type != kWelcome) { *err = "no welcome from main"; return false; }
        Welcome w;
        uint32_t caps = 0;
        if (!ParseWelcome(body, &w, &caps, err)) return false;
        caps &= offered;
        if (!caps) { *err = opt_.cpuOnly ? "main accepts no CPU frames, the only frame path here" : "main accepts no frame path of this producer"; return false; }
        textures_ = (caps & kCapTexture) != 0;
        parent_ = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, w.mainPid);
        if (!parent_) { *err = "cannot open the main process for handle duplication"; return false; }
        SetWindow(w);
        cpuMode_ = w.mode == 1 || !textures_;
        if (!SetSize(std::max(1u, w.width), std::max(1u, w.height))) { *err = "pool creation failed"; return false; }
        if (cpuMode_ && w.mode != 1) SendMode();
        stopEv_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        reader_ = std::thread([this] { ReaderLoop(); });
        watcher_ = std::thread([this] { ParentWatch(); });
        return true;
    }

    // ------------------------------------------------------------------ slots
    bool AcquireSlot(Slot* out) override
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!cur_) return false;
        SlotRes* s = FindFreeSlot(*cur_, nextSlot_, out);
        if (!s) { misses_++; return false; }
        s->free = false;
        out->texture = s->tex.Get();
        return true;
    }

    bool UploadCpu(const Slot& s, const void* pixels, size_t rowPitch, PixelFormat src) override
    {
        if (!s.texture) return false;
        if (src == s.format) {
            ctx_->UpdateSubresource(s.texture, 0, nullptr, pixels, UINT(rowPitch), 0);
            return true;
        }
        if (src == PixelFormat::Rgba16F || s.format == PixelFormat::Rgba16F) return false;
        const size_t pitch = size_t(s.width) * 4;
        swizzle_.resize(pitch * s.height);
        SwapRedAndBlue(pixels, rowPitch, swizzle_.data(), pitch, s.width, s.height);
        ctx_->UpdateSubresource(s.texture, 0, nullptr, swizzle_.data(), UINT(pitch), 0);
        return true;
    }

    bool Present(const Slot& s, const PresentInfo& info) override
    {
        const auto t0 = std::chrono::steady_clock::now();
        if (cpuMode_) {
            const bool ok = PresentReadback(s, info);
            SetFree(s.gen, s.index);
            return ok;
        }
        ctx_->End(query_.Get());
        ctx_->Flush();
        BOOL done = FALSE;
        HRESULT hr;
        while ((hr = ctx_->GetData(query_.Get(), &done, sizeof done, 0)) == S_FALSE) SwitchToThread();
        if (hr != S_OK) { DeviceLost(hr); SetFree(s.gen, s.index); return false; }
        gpuWaitUs_ += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        const std::string j = FrameJson(info, "\"gen\":" + std::to_string(s.gen) + ",\"slot\":" + std::to_string(s.index) + ",", s.width, s.height);
        if (!SendFrame(kFrame, j, nullptr, 0)) { SetFree(s.gen, s.index); return false; }
        presented_++;
        return true;
    }

    bool PresentPixels(const void* pixels, size_t rowPitch, PixelFormat src, const PresentInfo& info) override
    {
        if (cpuMode_) return SendCpuFrame(info, src, w_, h_, pixels, rowPitch);
        Slot s;
        if (!AcquireSlot(&s)) return false;
        if (!UploadCpu(s, pixels, rowPitch, src)) { Cancel(s); return false; }
        return Present(s, info);
    }

    bool WaitGpuIdle() override
    {
        if (!query_) return true;
        ctx_->End(query_.Get());
        ctx_->Flush();
        BOOL done = FALSE;
        HRESULT hr;
        while ((hr = ctx_->GetData(query_.Get(), &done, sizeof done, 0)) == S_FALSE) Sleep(1);
        return hr == S_OK;
    }

    void ReleaseFrames() override
    {
        std::vector<std::shared_ptr<Pool>> pools;
        {
            std::lock_guard<std::mutex> lk(m_);
            pools.swap(retired_);
            if (cur_) pools.push_back(std::move(cur_));
            cur_.reset();
        }
        for (auto& p : pools) CloseRemote(*p);
        pools.clear();
        staging_.Reset();
        if (ctx_) { ctx_->ClearState(); ctx_->Flush(); }  // Direct3D 11 destroys released objects at the next flush
    }

    ID3D11Device* Device() override { return device_.Get(); }
    ID3D11DeviceContext* Context() override { return ctx_.Get(); }

private:
    // ------------------------------------------------------------------ D3D11
    bool InitD3D(std::string* err)
    {
        ComPtr<IDXGIFactory1> f1;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f1)))) { *err = "no DXGI factory"; return false; }
        ComPtr<IDXGIAdapter1> adapter;
        const auto find = [&](auto isRequested) {
            for (UINT i = 0; f1->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
                DXGI_ADAPTER_DESC1 d;
                adapter->GetDesc1(&d);
                if (isRequested(d)) return true;
                adapter.Reset();
            }
            return false;
        };
        if (opt_.adapterLuid) {
            if (!find([this](auto& d) { return LuidOf(d) == opt_.adapterLuid; })) { *err = "requested adapter LUID not found"; return false; }
        } else if (opt_.vendorId) {
            const auto isIt = [this](auto& d) { return d.VendorId == opt_.vendorId && (!opt_.deviceId || d.DeviceId == opt_.deviceId); };
            if (!find(isIt)) { *err = "requested adapter vendor and device not found"; return false; }
        } else {
            ComPtr<IDXGIFactory6> f6;
            if (SUCCEEDED(f1.As(&f6)))
                f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
            if (!adapter) f1->EnumAdapters1(0, &adapter);
        }
        if (!adapter) { *err = "no adapter"; return false; }
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        luid_ = LuidOf(d);
        vendor_ = d.VendorId; device_id_ = d.DeviceId;
        char name[3 * 128] = {};  // the description has at most 127 UTF-16 units, each at most 3 bytes in UTF-8
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, nullptr, nullptr);
        adapterName_ = name;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL got;
        HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       levels, 2, D3D11_SDK_VERSION, &device_, &got, &ctx_);
        if (FAILED(hr)) { *err = "D3D11CreateDevice failed"; return false; }
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        if (FAILED(device_->CreateQuery(&qd, &query_))) { *err = "cannot create a Direct3D 11 query"; return false; }
        return true;
    }

    bool MakeTexture(const Pool& p, ComPtr<ID3D11Texture2D>* tex, bool staging)
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = p.w; d.Height = p.h; d.MipLevels = 1; d.ArraySize = 1;
        d.Format = DxgiFormat(p.fmt);
        d.SampleDesc.Count = 1;
        if (staging) { d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; }
        else {
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            // NT handle sharing without a keyed mutex: a slot is one process's at a time (Present, Release).
            d.MiscFlags = p.shared ? (D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED) : 0;
        }
        return SUCCEEDED(device_->CreateTexture2D(&d, nullptr, tex->ReleaseAndGetAddressOf()));
    }

    void CloseRemote(Pool& p)
    {
        for (auto& s : p.slots)
            if (s.remote && parent_) { DuplicateHandle(parent_, s.remote, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE); s.remote = nullptr; }
    }

    bool BuildPool(uint32_t w, uint32_t h) override
    {
        auto p = std::make_shared<Pool>();
        p->gen = gen_ + 1;
        p->w = w; p->h = h; p->fmt = opt_.format;
        p->shared = !cpuMode_;
        if (!opt_.cpuOnly) p->slots.resize(opt_.poolSize);
        std::string handles;
        for (size_t i = 0; i < p->slots.size(); ++i) {
            SlotRes& s = p->slots[i];
            if (!MakeTexture(*p, &s.tex, false)) { CloseRemote(*p); return false; }
            if (p->shared) {
                ComPtr<IDXGIResource1> res;
                HANDLE local = nullptr;
                s.tex.As(&res);
                if (!res || FAILED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &local))) { CloseRemote(*p); return false; }
                const BOOL ok = DuplicateHandle(GetCurrentProcess(), local, parent_, &s.remote, 0, FALSE, DUPLICATE_SAME_ACCESS);
                CloseHandle(local);
                if (!ok) { CloseRemote(*p); return false; }
                char b[40];
                std::snprintf(b, sizeof b, "%s\"%llu\"", i ? "," : "", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s.remote)));
                handles += b;
            }
        }
        ComPtr<ID3D11Texture2D> staging;
        if (cpuMode_ && !opt_.cpuOnly && !MakeTexture(*p, &staging, true)) return false;
        staging_ = staging;
        std::shared_ptr<Pool> old;
        {
            std::lock_guard<std::mutex> lk(m_);
            old = cur_;
            cur_ = p;
            if (old) { old->retiredAt = GetTickCount64(); retired_.push_back(old); }
            gen_ = p->gen;
            w_ = w; h_ = h;
            nextSlot_ = 0;
        }
        if (p->shared) {
            char j[1024];
            std::snprintf(j, sizeof j, "{\"gen\":%u,\"w\":%u,\"h\":%u,\"format\":\"%s\",\"colorSpace\":\"%s\",\"alpha\":\"%s\",\"handles\":[%s]}",
                          p->gen, w, h, FormatName(opt_.format, false), ColorSpaceName(opt_.colorSpace), AlphaName(opt_.alpha), handles.c_str());
            SendJson(kPool, j);
        }
        return true;
    }

    void SweepRetired() override
    {
        std::vector<std::shared_ptr<Pool>> old;
        {
            std::lock_guard<std::mutex> lk(m_);
            old = TakeOldPools(retired_, GetTickCount64());
        }
        for (auto& p : old) CloseRemote(*p);
    }

    void SetFree(uint32_t gen, int slot) override
    {
        std::lock_guard<std::mutex> lk(m_);
        FreeSlot(cur_, retired_, gen, slot);
    }

    bool SupportsTextures() const override { return textures_; }

    bool PresentReadback(const Slot& s, const PresentInfo& info)
    {
        if (!staging_) return false;
        ctx_->CopyResource(staging_.Get(), s.texture);
        D3D11_MAPPED_SUBRESOURCE m;
        const HRESULT hr = ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr)) { if (FAILED(device_->GetDeviceRemovedReason())) DeviceLost(hr); return false; }
        const bool ok = SendCpuFrame(info, s.format, s.width, s.height, m.pData, m.RowPitch);
        ctx_->Unmap(staging_.Get(), 0);
        return ok;
    }

    void ParentWatch()
    {
        HANDLE hs[2] = {parent_, stopEv_};
        if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0) RequestShutdown("parent process exited");
    }

    // A removed device fails every wait and copy: reported once, and the host is asked to exit so the app can restart it.
    void DeviceLost(HRESULT hr)
    {
        if (deviceLost_.exchange(true)) return;
        char t[128];
        std::snprintf(t, sizeof t, "D3D11 device lost (0x%08lx, removed reason 0x%08lx)", static_cast<unsigned long>(hr),
                      static_cast<unsigned long>(device_->GetDeviceRemovedReason()));
        Log(t);
        RequestShutdown(t, kExitDeviceLost);
    }

    void Shutdown()
    {
        stopping_ = true;
        if (stopEv_) SetEvent(stopEv_);
        pipe_.Stop();
        if (reader_.joinable()) reader_.join();
        if (watcher_.joinable()) watcher_.join();
        ReleaseFrames();
        if (parent_) CloseHandle(parent_);
        if (stopEv_) CloseHandle(stopEv_);
    }

    Pipe pipe_;
    std::thread reader_, watcher_;
    HANDLE parent_ = nullptr, stopEv_ = nullptr;
    std::atomic<bool> deviceLost_{false};
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11Query> query_;
    ComPtr<ID3D11Texture2D> staging_;
    uint64_t luid_ = 0;
    uint32_t vendor_ = 0, device_id_ = 0;
    std::shared_ptr<Pool> cur_;
    std::vector<std::shared_ptr<Pool>> retired_;
    std::vector<uint8_t> swizzle_;
    bool textures_ = true;  // the main process takes shared textures (Welcome caps)
};

}  // namespace

void detail::ExitNow(int code)
{
    TerminateProcess(GetCurrentProcess(), UINT(code));
    for (;;) Sleep(INFINITE);  // the call only asks for the end
}

double detail::ProcessCpuMs()
{
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto ms = [](FILETIME f) { ULARGE_INTEGER x; x.LowPart = f.dwLowDateTime; x.HighPart = f.dwHighDateTime; return double(x.QuadPart) / 1e4; };
    return ms(k) + ms(u);
}

std::unique_ptr<detail::SurfaceCommon> detail::MakeSurface(const Options& opt) { return std::make_unique<SurfaceImpl>(opt); }

}  // namespace hvp
