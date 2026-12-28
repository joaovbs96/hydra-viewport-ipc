// Test producer for the viewport surface: an animated pattern with a frame stamp in pixels, drawn
// with D3D11 (Windows) or on the CPU (--cpu; the only mode on Linux and macOS). --no-gpu: no graphics device at all.
// The stamp (frame number and clock) lets the receiver detect torn, stale or dropped frames.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "hydra_viewport_producer.h"

#ifdef _WIN32
using Microsoft::WRL::ComPtr;

static const char* kHlsl = R"(
cbuffer C : register(b0) { float time; float flip; float w; float h; float4 cell[6]; };
float4 VS(uint id : SV_VertexID, out float2 uv : TEXCOORD0) : SV_Position {
  float2 p = float2((id << 1) & 2, id & 2);
  uv = p;
  return float4(p * 2 - 1, 0, 1);
}
float3 hue(float t) { return saturate(abs(frac(t + float3(0, 2.0/3, 1.0/3)) * 6 - 3) - 1); }
float4 PS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  float2 p = floor(pos.xy);
  float py = flip > 0.5 ? h - 1 - p.y : p.y;   // picture row, 0 = top of the picture
  if (p.x < 24) return float4(cell[(int)(p.x / 4)].rgb, 1);
  float3 c = hue(p.x / w * 0.6 + time * 0.01) * (0.35 + 0.65 * (1 - py / h));
  float bar = abs(p.x - fmod(time * 6.0, w));
  c = lerp(float3(1, 1, 1), c, saturate(bar / 12.0));
  if (((int)(p.x / 32) + (int)(py / 32)) % 2 == 0) c *= 0.85;
  if (p.x >= 24 && p.x < 84 && py < 60) c = float3(1, 0, 0);
  if (p.x >= w - 60 && py < 60) c = float3(0, 1, 0);
  if (p.x >= 24 && p.x < 84 && py >= h - 60) c = float3(0, 0, 1);
  if (p.x >= w - 60 && py >= h - 60) c = float3(1, 1, 1);
  return float4(c, 1);
}
)";

#endif

struct Cb { float time, flip, w, h; float cell[6][4]; };

// The pixel shader above, per pixel on the CPU, into 8-bit RGBA or BGRA rows.
static void DrawPatternCpu(const Cb& c, bool bgra, uint8_t* rows, size_t pitch)
{
    auto sat = [](float v) { return std::min(1.f, std::max(0.f, v)); };
    auto frac = [](float v) { return v - std::floor(v); };
    const uint32_t w = uint32_t(c.w), h = uint32_t(c.h);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* d = rows + y * pitch;
        const float py = c.flip > 0.5f ? float(h - 1 - y) : float(y);
        for (uint32_t x = 0; x < w; ++x) {
            const float px = float(x);
            float r, g, b;
            if (px < 24) { const float* k = c.cell[int(px / 4)]; r = k[0]; g = k[1]; b = k[2]; }
            else {
                const float t = px / c.w * 0.6f + c.time * 0.01f;
                const float s = 0.35f + 0.65f * (1 - py / c.h);
                r = sat(std::fabs(frac(t) * 6 - 3) - 1) * s;
                g = sat(std::fabs(frac(t + 2.f / 3) * 6 - 3) - 1) * s;
                b = sat(std::fabs(frac(t + 1.f / 3) * 6 - 3) - 1) * s;
                const float bar = sat(std::fabs(px - std::fmod(c.time * 6.f, c.w)) / 12.f);
                r = 1 + (r - 1) * bar; g = 1 + (g - 1) * bar; b = 1 + (b - 1) * bar;
                if ((int(px / 32) + int(py / 32)) % 2 == 0) { r *= 0.85f; g *= 0.85f; b *= 0.85f; }
                if (px >= 24 && px < 84 && py < 60) { r = 1; g = 0; b = 0; }
                if (px >= c.w - 60 && py < 60) { r = 0; g = 1; b = 0; }
                if (px >= 24 && px < 84 && py >= c.h - 60) { r = 0; g = 0; b = 1; }
                if (px >= c.w - 60 && py >= c.h - 60) { r = 1; g = 1; b = 1; }
            }
            const uint8_t R = uint8_t(sat(r) * 255.f + 0.5f), G = uint8_t(sat(g) * 255.f + 0.5f), B = uint8_t(sat(b) * 255.f + 0.5f);
            d[4 * x + 0] = bgra ? B : R;
            d[4 * x + 1] = G;
            d[4 * x + 2] = bgra ? R : B;
            d[4 * x + 3] = 255;
        }
    }
}

static std::string Arg(int argc, char** argv, const char* name, const char* def)
{
    for (int i = 1; i + 1 < argc; ++i) if (!std::strcmp(argv[i], name)) return argv[i + 1];
    return def;
}
static bool Flag(int argc, char** argv, const char* name)
{
    for (int i = 1; i < argc; ++i) if (!std::strcmp(argv[i], name)) return true;
    return false;
}

// For the shutdown tests: a step that never ends, or that fills an output nobody reads.
static void Hang(const std::string& how)
{
    while (how == "output") std::fprintf(stderr, "%s\n", std::string(1000, '.').c_str());
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}

int main(int argc, char** argv)
{
    hvp::Options opt;
    std::string err;
    if (!hvp::ParseCommandLine(argc, argv, &opt, &err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
    const double fps = std::atof(Arg(argc, argv, "--fps", "60").c_str());
    const bool bottomUp = Flag(argc, argv, "--bottom-up");
    const std::string hang = Arg(argc, argv, "--hang", "");  // gpu, output
    const bool fail = Flag(argc, argv, "--fail");  // the last GPU work fails
    const int busyMs = std::atoi(Arg(argc, argv, "--busy", "0").c_str());  // the first frame takes this long
    const int releaseMs = std::atoi(Arg(argc, argv, "--release", "0").c_str());  // the renderer's release takes this long
    static const int exitMs = std::atoi(Arg(argc, argv, "--exit", "0").c_str());  // an exit handler takes this long
    if (exitMs) std::atexit([] { std::this_thread::sleep_for(std::chrono::milliseconds(exitMs)); });
#ifdef _WIN32
    opt.cpuOnly = Flag(argc, argv, "--no-gpu");
    const bool cpuDraw = opt.cpuOnly || Flag(argc, argv, "--cpu");
#else
    const bool cpuDraw = true;
#endif

    auto surf = hvp::Surface::Create(opt, &err);
    if (!surf) { std::fprintf(stderr, "surface: %s\n", err.c_str()); return hvp::kExitNoSurface; }
    std::fprintf(stderr, "producer on %s, %ux%u pool %u%s\n", surf->AdapterName().c_str(), surf->Width(), surf->Height(), opt.poolSize, cpuDraw ? ", CPU pattern" : "");
    if (cpuDraw && surf->Format() == hvp::PixelFormat::Rgba16F) { std::fprintf(stderr, "--cpu draws 8-bit formats only\n"); return 2; }
    std::vector<uint8_t> cpuPixels;

#ifdef _WIN32
    ID3D11Device* dev = surf->Device();
    ID3D11DeviceContext* ctx = surf->Context();
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11RasterizerState> rs;
    if (dev) {
        ComPtr<ID3DBlob> vsb, psb, eb;
        if (FAILED(D3DCompile(kHlsl, std::strlen(kHlsl), nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vsb, &eb)) ||
            FAILED(D3DCompile(kHlsl, std::strlen(kHlsl), nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &psb, &eb))) {
            std::fprintf(stderr, "shader: %s\n", eb ? static_cast<const char*>(eb->GetBufferPointer()) : "?");
            return 2;
        }
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        D3D11_BUFFER_DESC bd{sizeof(Cb), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        dev->CreateBuffer(&bd, nullptr, &cb);

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        dev->CreateRasterizerState(&rd, &rs);
        ctx->RSSetState(rs.Get());
    }

    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11RenderTargetView>> rtvs;
    uint32_t rtvGen = 0;
#endif

    uint64_t frame = 0, inputs = 0;
    bool visible = true, running = true;
    int exitCode = hvp::kExitQuit;  // from the Shutdown event
    const auto period = fps > 0 ? std::chrono::duration<double>(1.0 / fps) : std::chrono::duration<double>(0);
    auto next = std::chrono::steady_clock::now();

    while (running) {
        // Wait for work: an event or the next tick.
        hvp::Event ev;
        uint32_t wait = 0;
        if (fps > 0) {
            const auto now = std::chrono::steady_clock::now();
            wait = next > now ? uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(next - now).count()) : 0;
        }
        while (surf->PollEvent(&ev, wait)) {
            wait = 0;
            switch (ev.type) {
            case hvp::EventType::Shutdown: std::fprintf(stderr, "shutdown: %s\n", ev.reason.c_str()); running = false; exitCode = ev.exitCode; break;
            case hvp::EventType::Visibility: visible = ev.visible; std::fprintf(stderr, "visibility %d\n", int(visible)); break;
            case hvp::EventType::Resize: std::fprintf(stderr, "resize %ux%u\n", ev.width, ev.height); break;
            case hvp::EventType::ModeChanged: std::fprintf(stderr, "mode cpu=%d\n", int(ev.cpuMode)); break;
            case hvp::EventType::App: {
                std::string s = "echo:" + std::string(ev.app.begin(), ev.app.end());
                surf->SendApp(s.data(), s.size());
                break;
            }
            case hvp::EventType::Input: {
                ++inputs;
                if (ev.inputKind != hvp::InputKind::PointerMove || inputs % 5 == 0) {
                    char b[160];
                    std::snprintf(b, sizeof b, "input:%d:%.0f:%.0f:%s:%u", int(ev.inputKind), ev.x, ev.y, ev.key, ev.mods);
                    surf->SendApp(b, std::strlen(b));
                }
                break;
            }
            default: break;
            }
        }
        if (!running) break;
        if (!visible) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }

        if (fps > 0) {
            if (std::chrono::steady_clock::now() < next) continue;
            next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(period);
            if (next < std::chrono::steady_clock::now()) next = std::chrono::steady_clock::now();
        }

        hvp::Slot slot;
        if (opt.cpuOnly) { slot.width = surf->Width(); slot.height = surf->Height(); slot.format = surf->Format(); }
        else if (!surf->AcquireSlot(&slot)) { if (fps == 0) std::this_thread::yield(); continue; }

        const uint64_t t0 = hvp::WallClockUs();
        Cb c{};
        c.time = float(frame);
        c.flip = bottomUp ? 1.f : 0.f;
        c.w = float(slot.width);
        c.h = float(slot.height);
        int digits[18];
        for (int i = 0; i < 6; ++i) digits[i] = int((frame >> (20 - 4 * i)) & 0xf);
        for (int i = 0; i < 12; ++i) digits[6 + i] = int(((t0 & 0xffffffffffffull) >> (44 - 4 * i)) & 0xf);
        for (int k = 0; k < 6; ++k) for (int j = 0; j < 3; ++j) c.cell[k][j] = float(digits[k * 3 + j] * 17) / 255.f;
        if (cpuDraw) {
            const size_t pitch = size_t(slot.width) * 4;
            cpuPixels.resize(pitch * slot.height);
            const bool bgra = slot.format == hvp::PixelFormat::Bgra8;
            DrawPatternCpu(c, bgra, cpuPixels.data(), pitch);
            if (!opt.cpuOnly && !surf->UploadCpu(slot, cpuPixels.data(), pitch, slot.format)) { surf->Cancel(slot); continue; }
        }
#ifdef _WIN32
        else {
            if (rtvGen != slot.gen) { rtvs.clear(); rtvGen = slot.gen; }
            auto& rtv = rtvs[slot.texture];
            if (!rtv) dev->CreateRenderTargetView(slot.texture, nullptr, &rtv);
            ctx->UpdateSubresource(cb.Get(), 0, nullptr, &c, 0, 0);
            ID3D11RenderTargetView* r = rtv.Get();
            ctx->OMSetRenderTargets(1, &r, nullptr);
            D3D11_VIEWPORT vp{0, 0, float(slot.width), float(slot.height), 0, 1};
            ctx->RSSetViewports(1, &vp);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(ps.Get(), nullptr, 0);
            ID3D11Buffer* b = cb.Get();
            ctx->PSSetConstantBuffers(0, 1, &b);
            ctx->Draw(3, 0);
        }
#endif

        hvp::PresentInfo info;
        info.frame = frame;
        info.bottomUp = bottomUp;
        char meta[96];
        std::snprintf(meta, sizeof meta, "{\"t0\":%llu,\"inputs\":%llu}", static_cast<unsigned long long>(t0), static_cast<unsigned long long>(inputs));
        info.metadata = meta;
        if (opt.cpuOnly) surf->PresentPixels(cpuPixels.data(), size_t(slot.width) * 4, slot.format, info);
        else surf->Present(slot, info);
        if (frame == 0 && busyMs) std::this_thread::sleep_for(std::chrono::milliseconds(busyMs));
        ++frame;
    }
    const hvp::Stats s = surf->GetStats();
    std::fprintf(stderr, "producer done: presented %llu misses %llu cpu %.0f ms\n", static_cast<unsigned long long>(s.presented), static_cast<unsigned long long>(s.acquireMisses), s.processCpuMs);
    hvp::BeginShutdown(opt.shutdownLimits);
    hvp::ShutdownStep("finish the GPU work", [&] {
        if (!hang.empty()) Hang(hang);
        if (!surf->WaitGpuIdle() || fail) throw std::runtime_error("the device is lost");
    });
    hvp::ShutdownStep("let go of the shared picture", [&] {
#ifdef _WIN32
        rtvs.clear(); vs.Reset(); ps.Reset(); cb.Reset(); rs.Reset();
#endif
        surf->ReleaseFrames();
    });
    hvp::ShutdownStep("release the renderer", [&] { std::this_thread::sleep_for(std::chrono::milliseconds(releaseMs)); }, &hvp::ShutdownLimits::rendererMs);
    hvp::ShutdownStep("close the connection", [&] { surf.reset(); });
    hvp::EndProcess(exitCode);
}
