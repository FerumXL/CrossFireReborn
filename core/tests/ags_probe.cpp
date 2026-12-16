// Probe for AMD's explicit CrossFire API (AGS) on this machine.
//   CrossFireAgsProbe <dir with amd_ags_x64.dll> <driver|explicit|disable> [--frames N] [--iters I] [--hist none|default|p2p] [--fs]
// Reports what AGS sees (GPUs, driver, crossfireAPI support, active GPU count), then renders a GPU-heavy full-screen pass and
// (optionally) keeps a per-frame counter in a ping-pong texture that every frame reads and increments: with working AFR transfers the
// counter reaches exactly the number of frames; if the history is not transferred between the cards it ends up near half.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#define AGS_EXCLUDE_DIRECTX_TYPES
#include <d3d12.h>
#include "../../third_party/ags/inc/amd_ags.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <string>

static double nowMs() { using namespace std::chrono; return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count(); }

typedef AGSReturnCode(__cdecl* PInit)(int, const AGSConfiguration*, AGSContext**, AGSGPUInfo*);
typedef AGSReturnCode(__cdecl* PDeinit)(AGSContext*);
typedef AGSReturnCode(__cdecl* PCreateDev)(AGSContext*, const AGSDX11DeviceCreationParams*, const AGSDX11ExtensionParams*, AGSDX11ReturnedParams*);
typedef AGSReturnCode(__cdecl* PCreateTex2D)(AGSContext*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**, AGSAfrTransferType, AGSAfrTransferEngine);
typedef AGSReturnCode(__cdecl* PBegin)(AGSContext*, ID3D11Resource*);
typedef AGSReturnCode(__cdecl* PEndWrites)(AGSContext*, ID3D11Resource*, const D3D11_RECT*, const unsigned int*, unsigned int);
typedef AGSReturnCode(__cdecl* PEndAll)(AGSContext*, ID3D11Resource*);

static const char* kShader = R"(
cbuffer C : register(b0) { float4 p; };   // x = frame, y = iterations
Texture2D hist : register(t0);
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO vs_main(uint id : SV_VertexID) { VO o; float2 q = float2((id << 1) & 2, id & 2); o.pos = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = q; return o; }
struct PO { float4 col : SV_Target0; float h : SV_Target1; };
PO ps_main(VO i) {
    PO o;
    float v = 0; float2 q = i.pos.xy * 0.01 + p.x * 0.001;
    [loop] for (int k = 0; k < (int)p.y; ++k) { v += sin(q.x + v) * cos(q.y - v); q += float2(0.001, 0.002); }
    float old = hist.Load(int3(0, 0, 0)).r;
    o.col = float4(frac(v * 0.1), old / 1000.0, 0.2, 1);
    o.h = old + 1.0;
    return o;
}
)";

int main(int argc, char** argv) {
    if (argc < 3) { std::printf("usage: CrossFireAgsProbe <dir with amd_ags_x64.dll> <driver|explicit|disable> [--frames N] [--iters I] [--hist none|default|p2p] [--fs]\n"); return 1; }
    std::string dir = argv[1], mode = argv[2], hist = "none"; int frames = 300, iters = 300; bool fs = false;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--iters") && i + 1 < argc) iters = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--hist") && i + 1 < argc) hist = argv[++i];
        else if (!std::strcmp(argv[i], "--fs")) fs = true;
    }
    HMODULE ags = LoadLibraryA((dir + "\\amd_ags_x64.dll").c_str());
    if (!ags) { std::printf("cannot load amd_ags_x64.dll (error %lu)\n", GetLastError()); return 2; }
    auto agsInit = reinterpret_cast<PInit>(GetProcAddress(ags, "agsInitialize"));
    auto agsDeinit = reinterpret_cast<PDeinit>(GetProcAddress(ags, "agsDeInitialize"));
    auto agsCreateDev = reinterpret_cast<PCreateDev>(GetProcAddress(ags, "agsDriverExtensionsDX11_CreateDevice"));
    auto agsCreateTex2D = reinterpret_cast<PCreateTex2D>(GetProcAddress(ags, "agsDriverExtensionsDX11_CreateTexture2D"));
    auto agsBegin = reinterpret_cast<PBegin>(GetProcAddress(ags, "agsDriverExtensionsDX11_NotifyResourceBeginAllAccess"));
    auto agsEndWrites = reinterpret_cast<PEndWrites>(GetProcAddress(ags, "agsDriverExtensionsDX11_NotifyResourceEndWrites"));
    auto agsEndAll = reinterpret_cast<PEndAll>(GetProcAddress(ags, "agsDriverExtensionsDX11_NotifyResourceEndAllAccess"));
    if (!agsInit || !agsCreateDev || !agsCreateTex2D || !agsBegin || !agsEndWrites || !agsEndAll) { std::printf("missing AGS exports\n"); return 2; }

    AGSContext* ctx = nullptr; AGSGPUInfo gi{};
    const AGSReturnCode rc = agsInit(AGS_CURRENT_VERSION, nullptr, &ctx, &gi);
    std::printf("agsInitialize: %d, driver '%s', Radeon Software '%s', GPUs seen by AGS: %d\n", static_cast<int>(rc), gi.driverVersion ? gi.driverVersion : "?", gi.radeonSoftwareVersion ? gi.radeonSoftwareVersion : "?", gi.numDevices);
    for (int i = 0; i < gi.numDevices; ++i) std::printf("  [%d] %s asic family %d, %d CUs, local memory %llu MB, primary %u\n", i, gi.devices[i].adapterString, static_cast<int>(gi.devices[i].asicFamily), gi.devices[i].numCUs, gi.devices[i].localMemoryInBytes >> 20, gi.devices[i].isPrimaryDevice);
    if (rc != AGS_SUCCESS) return 3;

    int W = 1280, H = 720;
    if (fs) { W = GetSystemMetrics(SM_CXSCREEN); H = GetSystemMetrics(SM_CYSCREEN); }
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CfrAgsProbe"; RegisterClassW(&wc);
    HWND hw = fs ? CreateWindowW(L"CfrAgsProbe", L"AGS probe", WS_POPUP | WS_VISIBLE, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr)
                 : CreateWindowW(L"CfrAgsProbe", L"AGS probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, W + 16, H + 39, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{}; sd.BufferCount = 2; sd.BufferDesc.Width = W; sd.BufferDesc.Height = H; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = hw; sd.SampleDesc.Count = 1; sd.Windowed = !fs; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    AGSDX11DeviceCreationParams cp{nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd};
    AGSDX11ExtensionParams ep{}; ep.uavSlot = 7;
    ep.crossfireMode = mode == "explicit" ? AGS_CROSSFIRE_MODE_EXPLICIT_AFR : (mode == "disable" ? AGS_CROSSFIRE_MODE_DISABLE : AGS_CROSSFIRE_MODE_DRIVER_AFR);
    AGSDX11ReturnedParams rp{};
    const AGSReturnCode dr = agsCreateDev(ctx, &cp, &ep, &rp);
    std::printf("agsDriverExtensionsDX11_CreateDevice (%s): %d, crossfireAPI supported %u, active GPUs for this app: %u\n", mode.c_str(), static_cast<int>(dr), rp.extensionsSupported.crossfireAPI, rp.crossfireGPUCount);
    if (dr != AGS_SUCCESS || !rp.pDevice) return 4;
    if (fs && rp.pSwapChain) std::printf("fullscreen state: 0x%08lx\n", static_cast<unsigned long>(rp.pSwapChain->SetFullscreenState(TRUE, nullptr)));
    ID3D11Device* dev = rp.pDevice; ID3D11DeviceContext* dc = rp.pImmediateContext; IDXGISwapChain* sc = rp.pSwapChain;
    const bool cfx = rp.extensionsSupported.crossfireAPI && mode == "explicit";

    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    auto pCompile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(comp, "D3DCompile"));
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(pCompile(kShader, std::strlen(kShader), "p", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vsb, &err))) { std::printf("vs: %s\n", err ? static_cast<char*>(err->GetBufferPointer()) : "?"); return 5; }
    if (FAILED(pCompile(kShader, std::strlen(kShader), "p", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &psb, &err))) { std::printf("ps: %s\n", err ? static_cast<char*>(err->GetBufferPointer()) : "?"); return 5; }
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs); dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    ID3D11Texture2D* bb = nullptr; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb));
    ID3D11RenderTargetView* bbRtv = nullptr; dev->CreateRenderTargetView(bb, nullptr, &bbRtv);

    // ping-pong history: 1x1 R32_FLOAT, read in frame k from tex[k & 1], written (old + 1) into tex[(k + 1) & 1]
    ID3D11Texture2D* ht[2] = {}; ID3D11ShaderResourceView* hs[2] = {}; ID3D11RenderTargetView* hr[2] = {};
    D3D11_TEXTURE2D_DESC td{}; td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R32_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const AGSAfrTransferType tt = hist == "p2p" ? AGS_AFR_TRANSFER_1STEP_P2P : AGS_AFR_TRANSFER_DEFAULT;
    for (int i = 0; i < 2; ++i) {
        if (cfx) { if (agsCreateTex2D(ctx, &td, nullptr, &ht[i], tt, AGS_AFR_TRANSFERENGINE_DEFAULT) != AGS_SUCCESS) { std::printf("agsCreateTexture2D failed\n"); return 6; } }
        else dev->CreateTexture2D(&td, nullptr, &ht[i]);
        dev->CreateShaderResourceView(ht[i], nullptr, &hs[i]); dev->CreateRenderTargetView(ht[i], nullptr, &hr[i]);
        const float z[4] = {0, 0, 0, 0}; dc->ClearRenderTargetView(hr[i], z);
    }
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; ID3D11Buffer* cb = nullptr; dev->CreateBuffer(&bd, nullptr, &cb);
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
    ID3D11Texture2D* stg = nullptr; { D3D11_TEXTURE2D_DESC s = td; s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; dev->CreateTexture2D(&s, nullptr, &stg); }

    std::printf("rendering %d frames, %d iterations per pixel, history '%s'%s\n", frames, iters, hist.c_str(), cfx ? " (explicit CrossFire API calls)" : "");
    const bool useHist = hist != "none";
    double t0 = 0; double worst = 0, last = 0;
    for (int k = 0; k < frames; ++k) {
        MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        if (k == 20) t0 = nowMs();
        const int r = k & 1, w = (k + 1) & 1;
        if (cfx && useHist) { agsBegin(ctx, ht[r]); agsBegin(ctx, ht[w]); }
        float c[4] = {static_cast<float>(k), static_cast<float>(iters), 0, 0}; dc->UpdateSubresource(cb, 0, nullptr, c, 0, 0);
        ID3D11RenderTargetView* rtvs[2] = {bbRtv, useHist ? hr[w] : nullptr};
        dc->OMSetRenderTargets(2, rtvs, nullptr);
        dc->RSSetViewports(1, &vp); dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); dc->IASetInputLayout(nullptr);
        dc->VSSetShader(vs, nullptr, 0); dc->PSSetShader(ps, nullptr, 0); dc->PSSetConstantBuffers(0, 1, &cb);
        ID3D11ShaderResourceView* srv = useHist ? hs[r] : nullptr; dc->PSSetShaderResources(0, 1, &srv);
        dc->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr; dc->PSSetShaderResources(0, 1, &none);
        if (cfx && useHist) { agsEndWrites(ctx, ht[w], nullptr, nullptr, 0); agsEndAll(ctx, ht[r]); }
        sc->Present(0, 0);
        const double now = nowMs(); if (k > 20 && now - last > worst) worst = now - last; last = now;
    }
    const double t1 = nowMs();
    // read the counter back: after `frames` frames the last written texture holds exactly `frames` if the history travelled correctly
    const int lastW = frames & 1; float value = -1;
    if (useHist) {
        if (cfx) agsBegin(ctx, ht[lastW]);
        dc->CopyResource(stg, ht[lastW]); D3D11_MAPPED_SUBRESOURCE mp{};
        if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &mp))) { value = *static_cast<float*>(mp.pData); dc->Unmap(stg, 0); }
    }
    std::printf("RESULT mode=%s gpus=%u: %.1f FPS over %d frames, worst frame %.0f ms", mode.c_str(), rp.crossfireGPUCount, (frames - 20) * 1000.0 / (t1 - t0), frames - 20, worst);
    if (useHist) std::printf(", history counter %.0f (expected %d) -> %s", value, frames, value == static_cast<float>(frames) ? "CORRECT" : "WRONG");
    std::printf("\n");
    return 0;
}
