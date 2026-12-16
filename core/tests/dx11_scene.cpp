// D3D11 test scene for the two-device layer: many objects, every object has its own large texture (the textures together are
// bigger than one card's memory). One card: the textures do not fit. Two cards through the layer: every card holds half.
//   CrossFireDx11Scene [--objects N] [--texsize S] [--size WxH] [--frames F] [--shot file.ppm] [--noshow]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <chrono>
#include <string>

static double nowMs() { using namespace std::chrono; return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count(); }

static const char* kShader = R"(
#pragma pack_matrix(row_major)
cbuffer Frame : register(b0) { float4x4 viewProj; float4 lightDir; };
cbuffer Obj : register(b1) { float4x4 world; float4 tint; };
Texture2D tex0 : register(t0);
SamplerState smp : register(s0);
struct VSIn { float3 pos : POSITION; float3 nrm : NORMAL; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; float2 uv : TEXCOORD0; };
VSOut vs_main(VSIn i) {
    VSOut o;
    float4 wp = mul(float4(i.pos, 1), world);
    o.pos = mul(wp, viewProj);
    o.nrm = mul(float4(i.nrm, 0), world).xyz;
    o.uv = i.uv;
    return o;
}
struct SOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
SOut vs_stream(uint id : SV_VertexID) {
    SOut o; float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), tint.z, 1);
    o.uv = p * float2(1.25, 0.703125) + tint.xy;   // 4 texels per pixel step: one pass touches every 8x8 tile of the 4096 texture
    return o;
}
float4 ps_stream(SOut i) : SV_Target { return tex0.SampleLevel(smp, i.uv, 0); }
struct MOut { float4 a : SV_Target0; float4 b : SV_Target1; };
MOut ps_mrt(VSOut i) {
    float3 n = normalize(i.nrm);
    float l = saturate(dot(n, -lightDir.xyz)) * 0.8 + 0.2;
    float4 c = tex0.Sample(smp, i.uv);
    MOut o; o.a = float4(c.rgb * tint.rgb * l, 1); o.b = float4(n * 0.5 + 0.5, 1); return o;
}
Texture2D<float4> rt0 : register(t0);
Texture2D<float4> rt1 : register(t1);
float4 ps_final(float4 pos : SV_Position) : SV_Target { int3 p = int3(pos.xy, 0); return float4(rt0.Load(p).rgb * 0.75 + rt1.Load(p).rgb * 0.25, 1); }
float4 ps_main(VSOut i) : SV_Target {
    float3 n = normalize(i.nrm);
    float l = saturate(dot(n, -lightDir.xyz)) * 0.8 + 0.2;
    float4 c = tex0.Sample(smp, i.uv);
    return float4(c.rgb * tint.rgb * l, 1);
}
)";

struct Vtx { float p[3], n[3], uv[2]; };
static void mulMat(const float* a, const float* b, float* o) {   // row-major 4x4, o = a * b
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { float s = 0; for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + c]; o[r * 4 + c] = s; }
}

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) { if (m == WM_DESTROY) PostQuitMessage(0); return DefWindowProcW(h, m, w, l); }

int main(int argc, char** argv) {
    UINT W = 1280, H = 720, nObj = 48, texSize = 4096, frames = 300;
    std::string shot; bool stream = false, dyn = false, mrt = false;
    float zoom = 1.0f;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--objects") && i + 1 < argc) nObj = static_cast<UINT>(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--texsize") && i + 1 < argc) texSize = static_cast<UINT>(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--size") && i + 1 < argc) { unsigned w = 0, h = 0; if (std::sscanf(argv[++i], "%ux%u", &w, &h) == 2) { W = w; H = h; } }
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) frames = static_cast<UINT>(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--stream")) stream = true;
        else if (!std::strcmp(argv[i], "--dyn")) dyn = true;
        else if (!std::strcmp(argv[i], "--mrt")) mrt = true;
        else if (!std::strcmp(argv[i], "--zoom") && i + 1 < argc) zoom = static_cast<float>(std::atof(argv[++i]));
        else if (!std::strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
    }
    WNDCLASSW wc{}; wc.lpfnWndProc = wp; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CfrDx11Scene"; RegisterClassW(&wc);
    RECT rc{0, 0, static_cast<LONG>(W), static_cast<LONG>(H)}; AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hw = CreateWindowW(L"CfrDx11Scene", L"CrossFire Reborn D3D11 scene", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2; sd.BufferDesc.Width = W; sd.BufferDesc.Height = H; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = hw; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; IDXGISwapChain* sc = nullptr; D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
    if (FAILED(hr)) { std::printf("device failed 0x%08lx\n", static_cast<unsigned long>(hr)); return 1; }

    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    auto pD3DCompile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(comp, "D3DCompile"));
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(pD3DCompile(kShader, std::strlen(kShader), "scene", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vsb, &err))) { std::printf("vs: %s\n", err ? static_cast<char*>(err->GetBufferPointer()) : "?"); return 2; }
    if (FAILED(pD3DCompile(kShader, std::strlen(kShader), "scene", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &psb, &err))) { std::printf("ps: %s\n", err ? static_cast<char*>(err->GetBufferPointer()) : "?"); return 2; }
    ID3DBlob *svb = nullptr, *spb = nullptr;
    if (FAILED(pD3DCompile(kShader, std::strlen(kShader), "scene", nullptr, nullptr, "vs_stream", "vs_5_0", 0, 0, &svb, &err)) || FAILED(pD3DCompile(kShader, std::strlen(kShader), "scene", nullptr, nullptr, "ps_stream", "ps_5_0", 0, 0, &spb, &err))) { std::printf("stream shaders failed\n"); return 2; }
    ID3DBlob *mpb = nullptr, *fpb = nullptr;
    if (FAILED(pD3DCompile(kShader, std::strlen(kShader), "scene", nullptr, nullptr, "ps_mrt", "ps_5_0", 0, 0, &mpb, &err)) || FAILED(pD3DCompile(kShader, std::strlen(kShader), "scene", nullptr, nullptr, "ps_final", "ps_5_0", 0, 0, &fpb, &err))) { std::printf("mrt shaders: %s\n", err ? static_cast<char*>(err->GetBufferPointer()) : "?"); return 2; }
    ID3D11PixelShader *psMrt = nullptr, *psFinal = nullptr;
    dev->CreatePixelShader(mpb->GetBufferPointer(), mpb->GetBufferSize(), nullptr, &psMrt);
    dev->CreatePixelShader(fpb->GetBufferPointer(), fpb->GetBufferSize(), nullptr, &psFinal);
    ID3D11VertexShader *vsS = nullptr; ID3D11PixelShader* psS = nullptr;
    dev->CreateVertexShader(svb->GetBufferPointer(), svb->GetBufferSize(), nullptr, &vsS);
    dev->CreatePixelShader(spb->GetBufferPointer(), spb->GetBufferSize(), nullptr, &psS);
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    const D3D11_INPUT_ELEMENT_DESC il[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                           {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    ID3D11InputLayout* lay = nullptr;
    dev->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &lay);

    // cube
    std::vector<Vtx> v; std::vector<unsigned short> idx;
    const float N[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    const float U[6][3] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {-1, 0, 0}};
    for (int f = 0; f < 6; ++f) {
        const float* n = N[f]; const float* u = U[f];
        const float t[3] = {n[1] * u[2] - n[2] * u[1], n[2] * u[0] - n[0] * u[2], n[0] * u[1] - n[1] * u[0]};
        const int base = static_cast<int>(v.size());
        for (int k = 0; k < 4; ++k) {
            const float su = (k & 1) ? 1.f : -1.f, sv = (k & 2) ? 1.f : -1.f;
            Vtx x; for (int a = 0; a < 3; ++a) x.p[a] = (n[a] + su * u[a] + sv * t[a]) * 0.5f;
            x.n[0] = n[0]; x.n[1] = n[1]; x.n[2] = n[2]; x.uv[0] = (su + 1) * 0.5f; x.uv[1] = (sv + 1) * 0.5f; v.push_back(x);
        }
        const unsigned short q[6] = {0, 1, 2, 1, 3, 2}; for (int k = 0; k < 6; ++k) idx.push_back(static_cast<unsigned short>(base + q[k]));
    }
    D3D11_BUFFER_DESC bd{}; D3D11_SUBRESOURCE_DATA sdt{};
    bd.ByteWidth = static_cast<UINT>(v.size() * sizeof(Vtx)); bd.Usage = D3D11_USAGE_IMMUTABLE; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER; sdt.pSysMem = v.data();
    ID3D11Buffer *vb = nullptr, *ib = nullptr, *cbF = nullptr, *cbO = nullptr;
    dev->CreateBuffer(&bd, &sdt, &vb);
    bd.ByteWidth = static_cast<UINT>(idx.size() * 2); bd.BindFlags = D3D11_BIND_INDEX_BUFFER; sdt.pSysMem = idx.data();
    dev->CreateBuffer(&bd, &sdt, &ib);
    bd.ByteWidth = 80; bd.Usage = dyn ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = dyn ? D3D11_CPU_ACCESS_WRITE : 0; dev->CreateBuffer(&bd, nullptr, &cbF);
    bd.ByteWidth = 80; dev->CreateBuffer(&bd, nullptr, &cbO);
    auto upd = [&](ID3D11Buffer* b, const void* data) {
        if (!dyn) { ctx->UpdateSubresource(b, 0, nullptr, data, 0, 0); return; }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { std::memcpy(m.pData, data, 80); ctx->Unmap(b, 0); }
    };

    D3D11_SAMPLER_DESC smd{}; smd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP; smd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* smp = nullptr; dev->CreateSamplerState(&smd, &smp);
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_BACK; rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState* rs = nullptr; dev->CreateRasterizerState(&rd, &rs);
    D3D11_DEPTH_STENCIL_DESC dsd{}; dsd.DepthEnable = TRUE; dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; dsd.DepthFunc = D3D11_COMPARISON_LESS;
    ID3D11DepthStencilState* dss = nullptr; dev->CreateDepthStencilState(&dsd, &dss);

    // render targets: the swap chain buffer plus a typeless depth buffer (so that the layer can read the depth)
    ID3D11Texture2D* bb = nullptr; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb));
    ID3D11RenderTargetView* rtv = nullptr; dev->CreateRenderTargetView(bb, nullptr, &rtv);
    D3D11_TEXTURE2D_DESC dd{}; dd.Width = W; dd.Height = H; dd.MipLevels = 1; dd.ArraySize = 1; dd.Format = DXGI_FORMAT_R32_TYPELESS; dd.SampleDesc.Count = 1; dd.Usage = D3D11_USAGE_DEFAULT; dd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* depth = nullptr; dev->CreateTexture2D(&dd, nullptr, &depth);
    D3D11_DEPTH_STENCIL_VIEW_DESC dvd{}; dvd.Format = DXGI_FORMAT_D32_FLOAT; dvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ID3D11DepthStencilView* dsv = nullptr; dev->CreateDepthStencilView(depth, &dvd, &dsv);

    ID3D11Texture2D *mrtA = nullptr, *mrtB = nullptr; ID3D11RenderTargetView *mrtAv = nullptr, *mrtBv = nullptr; ID3D11ShaderResourceView *mrtAs = nullptr, *mrtBs = nullptr;
    if (mrt) {
        D3D11_TEXTURE2D_DESC md{}; md.Width = W; md.Height = H; md.MipLevels = 1; md.ArraySize = 1; md.SampleDesc.Count = 1; md.Usage = D3D11_USAGE_DEFAULT; md.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        md.Format = DXGI_FORMAT_R8G8B8A8_UNORM; dev->CreateTexture2D(&md, nullptr, &mrtA);
        md.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; dev->CreateTexture2D(&md, nullptr, &mrtB);
        dev->CreateRenderTargetView(mrtA, nullptr, &mrtAv); dev->CreateRenderTargetView(mrtB, nullptr, &mrtBv);
        dev->CreateShaderResourceView(mrtA, nullptr, &mrtAs); dev->CreateShaderResourceView(mrtB, nullptr, &mrtBs);
    }
    // the big part: one texture per object, with initial data for every mip level
    const UINT mips = [&] { UINT m = 1, s = texSize; while (s > 1) { s >>= 1; ++m; } return m; }();
    std::vector<ID3D11Texture2D*> tex(nObj); std::vector<ID3D11ShaderResourceView*> srv(nObj);
    std::vector<unsigned char> pix(static_cast<size_t>(texSize) * texSize * 4 * 4 / 3 + 4096);   // all mip levels
    uint64_t total = 0;
    const double tl0 = nowMs();
    for (UINT o = 0; o < nObj; ++o) {
        std::vector<D3D11_SUBRESOURCE_DATA> init(mips);
        UINT s = texSize; size_t off = 0;
        for (UINT m = 0; m < mips; ++m) { init[m].pSysMem = pix.data() + off; init[m].SysMemPitch = s * 4; off += static_cast<size_t>(s) * s * 4; s = s > 1 ? s >> 1 : 1; }
        // procedural content: a checker pattern with an own colour per object (the same bytes are used for all mips, only the pitch differs)
        const unsigned char r = static_cast<unsigned char>(60 + (o * 53) % 190), g = static_cast<unsigned char>(60 + (o * 97) % 190), b = static_cast<unsigned char>(60 + (o * 31) % 190);
        {
            size_t pos = 0; UINT ms = texSize;
            for (UINT m = 0; m < mips; ++m) {
                const UINT shift = 8 * ms / texSize > 0 ? 0 : 0; (void)shift;
                for (UINT y = 0; y < ms; ++y) for (UINT x = 0; x < ms; ++x) {
                    const UINT cx = static_cast<UINT>(static_cast<uint64_t>(x) * 16 / ms), cy = static_cast<UINT>(static_cast<uint64_t>(y) * 16 / ms);   // 16x16 big cells at every mip level
                    const bool c = (cx ^ cy) & 1;
                    unsigned char* q = &pix[pos++ * 4];
                    q[0] = c ? r : static_cast<unsigned char>(r / 3); q[1] = c ? g : static_cast<unsigned char>(g / 3); q[2] = c ? b : static_cast<unsigned char>(b / 3); q[3] = 255;
                }
                ms = ms > 1 ? ms >> 1 : 1;
            }
        }
        D3D11_TEXTURE2D_DESC td{}; td.Width = td.Height = texSize; td.MipLevels = mips; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        hr = dev->CreateTexture2D(&td, init.data(), &tex[o]);
        if (FAILED(hr)) { std::printf("texture %u failed 0x%08lx\n", o, static_cast<unsigned long>(hr)); return 3; }
        dev->CreateShaderResourceView(tex[o], nullptr, &srv[o]);
        total += off;
    }
    std::printf("created %u textures %ux%u with %u mips: %.0f MB in %.0f ms\n", nObj, texSize, texSize, mips, total / 1048576.0, nowMs() - tl0);

    std::vector<unsigned char> frameOut;
    const int grid = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(nObj))));
    double t0 = nowMs(), lastReport = t0; UINT counted = 0;
    ID3D11Texture2D* stg = nullptr;
    for (UINT f = 0; f < frames; ++f) {
        MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        const float a = 0.35f + f * 0.0f;   // fixed camera: the same frame every time (needed to compare images)
        const float R = grid * 1.9f * zoom;
        const float eye[3] = {R * std::sin(a), R * 0.55f, R * std::cos(a)};
        // look-at (row-major, left-handed) toward the middle of the grid
        float zf[3] = {-eye[0], -eye[1], -eye[2]}; float zl = std::sqrt(zf[0] * zf[0] + zf[1] * zf[1] + zf[2] * zf[2]); for (float& x : zf) x /= zl;
        float xr[3] = {zf[2], 0, -zf[0]}; float xl = std::sqrt(xr[0] * xr[0] + xr[2] * xr[2]); xr[0] /= xl; xr[2] /= xl;
        float yu[3] = {zf[1] * xr[2] - zf[2] * xr[1], zf[2] * xr[0] - zf[0] * xr[2], zf[0] * xr[1] - zf[1] * xr[0]};
        float view[16] = {xr[0], yu[0], zf[0], 0, xr[1], yu[1], zf[1], 0, xr[2], yu[2], zf[2], 0,
                          -(xr[0] * eye[0] + xr[1] * eye[1] + xr[2] * eye[2]), -(yu[0] * eye[0] + yu[1] * eye[1] + yu[2] * eye[2]), -(zf[0] * eye[0] + zf[1] * eye[1] + zf[2] * eye[2]), 1};
        const float fy = 1.0f / std::tan(0.5f), asp = static_cast<float>(W) / H, zn = 0.5f, zfar = 200.f;
        float proj[16] = {fy / asp, 0, 0, 0, 0, fy, 0, 0, 0, 0, zfar / (zfar - zn), 1, 0, 0, -zn * zfar / (zfar - zn), 0};
        float vp[16]; mulMat(view, proj, vp);
        float fb[20]; std::memcpy(fb, vp, 64); fb[16] = 0.3f; fb[17] = -0.8f; fb[18] = 0.4f; fb[19] = 0;
        upd(cbF, fb);
        const float clear[4] = {0.45f, 0.62f, 0.85f, 1.f};
        ID3D11RenderTargetView* rts[2] = {mrt ? mrtAv : rtv, mrtBv};
        ctx->OMSetRenderTargets(mrt ? 2 : 1, rts, dsv);
        ctx->ClearRenderTargetView(rts[0], clear);
        if (mrt) { const float c2[4] = {0, 0, 0, 0}; ctx->ClearRenderTargetView(mrtBv, c2); }
        ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
        D3D11_VIEWPORT vpt{0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1}; ctx->RSSetViewports(1, &vpt);
        ctx->RSSetState(rs); ctx->OMSetDepthStencilState(dss, 0);
        ctx->IASetInputLayout(lay); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        UINT stride = sizeof(Vtx), off0 = 0; ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off0); ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
        ctx->VSSetShader(vs, nullptr, 0); ctx->PSSetShader(mrt ? psMrt : ps, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cbF); ctx->PSSetConstantBuffers(0, 1, &cbF); ctx->VSSetConstantBuffers(1, 1, &cbO); ctx->PSSetConstantBuffers(1, 1, &cbO);
        ctx->PSSetSamplers(0, 1, &smp);
        if (stream) {
            ctx->IASetInputLayout(nullptr); ctx->VSSetShader(vsS, nullptr, 0); ctx->PSSetShader(psS, nullptr, 0);
            for (UINT o = 0; o < nObj; ++o) {   // back to front: the later object has the smaller z and is always shaded
                float cb[20] = {}; cb[16] = static_cast<float>((f * 37 + o * 101) % 64) / 100.f; cb[17] = static_cast<float>((f * 53 + o * 17) % 64) / 100.f; cb[18] = 0.95f - 0.9f * o / nObj;
                upd(cbO, cb);
                ctx->PSSetShaderResources(0, 1, &srv[o]);
                ctx->Draw(3, 0);
            }
        } else
        for (UINT o = 0; o < nObj; ++o) {
            const int gx = static_cast<int>(o) % grid, gz = static_cast<int>(o) / grid;
            const float px = (gx - grid * 0.5f) * 3.0f, pz = (gz - grid * 0.5f) * 3.0f;
            const float sc2 = 2.2f;
            const float world[20] = {sc2, 0, 0, 0, 0, sc2, 0, 0, 0, 0, sc2, 0, px, sc2 * 0.5f, pz, 1, 1, 1, 1, 1};
            upd(cbO, world);
            ctx->PSSetShaderResources(0, 1, &srv[o]);
            ctx->DrawIndexed(36, 0, 0);
        }
        if (mrt) {
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            ctx->IASetInputLayout(nullptr); ctx->VSSetShader(vsS, nullptr, 0); ctx->PSSetShader(psFinal, nullptr, 0);
            float cb[20] = {}; cb[18] = 0.5f; upd(cbO, cb);
            ID3D11ShaderResourceView* two[2] = {mrtAs, mrtBs}; ctx->PSSetShaderResources(0, 2, two);
            ctx->Draw(3, 0);
            ID3D11ShaderResourceView* none[2] = {}; ctx->PSSetShaderResources(0, 2, none);
        }
        const bool capture = !shot.empty() && f == frames - 1;
        if (capture) {
            D3D11_TEXTURE2D_DESC sdd{}; bb->GetDesc(&sdd); sdd.Usage = D3D11_USAGE_STAGING; sdd.BindFlags = 0; sdd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sdd.SampleDesc.Count = 1;
            dev->CreateTexture2D(&sdd, nullptr, &stg);
            ctx->CopyResource(stg, bb);
        }
        sc->Present(0, 0);
        ++counted;
        const double t = nowMs();
        if (t - lastReport > 2000) { std::printf("frame %u: %.1f FPS\n", f, counted * 1000.0 / (t - lastReport)); lastReport = t; counted = 0; }
    }
    ctx->Flush();
    const double tEnd = nowMs();
    std::printf("average: %.1f FPS over %u frames\n", frames * 1000.0 / (tEnd - t0), frames);
    if (stg) {
        D3D11_MAPPED_SUBRESOURCE mp{};
        if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mp))) {
            FILE* fo = std::fopen(shot.c_str(), "wb");
            if (fo) { std::fprintf(fo, "P6\n%u %u\n255\n", W, H); for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) { const unsigned char* p = static_cast<unsigned char*>(mp.pData) + y * mp.RowPitch + x * 4; std::fputc(p[0], fo); std::fputc(p[1], fo); std::fputc(p[2], fo); } std::fclose(fo); }
            ctx->Unmap(stg, 0);
            std::printf("screenshot %s\n", shot.c_str());
        }
    }
    return 0;
}
