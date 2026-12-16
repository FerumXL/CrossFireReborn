// CrossFire Reborn: Direct3D 11 layer for two cards (CrossFire OFF: every card is its own D3D11 device).
// The program keeps using ONE device (card A) and its immediate context. The layer
//   * creates a second device (card B) and mirrors the program's objects on it (buffers, textures, shaders, states, views);
//   * keeps every big static texture REAL on one card only (the program's handle on the other card is a 4x4 stand-in);
//     a draw goes to the card that already holds most of the textures it samples; a texture that the other card needs is
//     duplicated there once (read back from the holder), so memory is added up and only shared textures are stored twice;
//   * state calls go to both cards, draws only to the chosen card; per pass the render targets + depth that card B drew are
//     moved to card A (through system memory) and merged by depth into card A's render targets (all MRT slots);
//   * dynamic buffers/textures are mapped through a shadow copy that is written to both cards at Unmap (dirty pages only).
// Prototype. Not supported yet (counted in the log): compute/UAV results on card B, deferred contexts, tessellation/geometry stages on B,
// MSAA targets, stencil merge, texture arrays as render targets.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

namespace {

FILE* g_log = nullptr;
CRITICAL_SECTION g_cs;
struct Lk { Lk() { EnterCriticalSection(&g_cs); } ~Lk() { LeaveCriticalSection(&g_cs); } };
void logf(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    std::fprintf(g_log, "[%02u:%02u:%02u.%03u] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); std::vfprintf(g_log, fmt, ap); va_end(ap);
    std::fputc('\n', g_log); std::fflush(g_log);
}
double nowMs() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart); }

// ---- state ------------------------------------------------------------------------------------------------------------
ID3D11Device* gDev[2] = {};
ID3D11DeviceContext* gCtx[2] = {};
IDXGIAdapter3* gAd[2] = {};
bool g_noMirror = false;          // true while the layer itself drives card A (our own passes): hooks pass through
uint64_t g_minSplitBytes = 1u << 20;
uint64_t g_minPassPixels = 500000;

struct TexInfo { ID3D11Texture2D* real[2]; D3D11_TEXTURE2D_DESC desc; uint64_t bytes; int home; bool split; };
struct SrvInfo { void* res; ID3D11ShaderResourceView* v[2]; bool hasDesc; D3D11_SHADER_RESOURCE_VIEW_DESC desc; };
std::unordered_map<void*, TexInfo> g_tex;      // texture handle (card A object) -> info
std::unordered_map<void*, SrvInfo> g_srv;      // shader resource view handle -> info
std::unordered_map<void*, void*> g_pair;       // other A object -> its card B object (buffers, shaders, states, layouts, RTV/DSV, ...)
std::unordered_map<void*, void*> g_viewRes;    // RTV / DSV handle -> resource handle
std::unordered_map<void*, D3D11_BUFFER_DESC> g_buf;
struct DssInfo { D3D11_COMPARISON_FUNC func; bool enable, write; };
std::unordered_map<void*, DssInfo> g_dssFunc;
struct GpuRes { long long lastWriteFrame = -1; long long writes = 0, syncedWrites = -1; int syncs = 0; };
std::unordered_map<void*, GpuRes> g_gpu;      // resources the GPU of card A writes (render targets, depth, UAVs, generated mips): card B's copy goes stale
long long g_present = 0;
long long g_syncCount = 0, g_syncBytes = 0; double g_syncMs = 0;
void markGpu(void* res) { if (res) { Lk l; GpuRes& g = g_gpu[res]; g.lastWriteFrame = g_present; ++g.writes; } }
std::unordered_map<void*, bool> g_blendOn;   // blend state -> blending enabled on any target
uint64_t g_bytes[2] = {};
long long g_drawsOn[2] = {}, g_dupCount = 0, g_dupBytes = 0, g_merged = 0, g_mergeSkip = 0, g_unmirrored = 0, g_mapMirror = 0, g_mapBytes = 0, g_defCtx = 0, g_uavCreates = 0, g_dispatches = 0;
double g_phMerge = 0, g_phDup = 0, g_phBind = 0, g_phMap = 0, g_phChoose = 0;
long long g_mergeBytes = 0;

void* mirrorOf(void* a) {
    if (!a) return nullptr;
    Lk l;
    auto t = g_tex.find(a); if (t != g_tex.end()) return t->second.real[1];
    auto it = g_pair.find(a); return it == g_pair.end() ? nullptr : it->second;
}

// ---- originals --------------------------------------------------------------------------------------------------------
void* g_oDev[48] = {};
struct VtOrig { void* f[200]; bool main = false; };
std::unordered_map<void**, VtOrig> g_vt;     // context vtable copy -> original entries
void* ctxOrig(void* c, int i) { return g_vt[*reinterpret_cast<void***>(c)].f[i]; }
bool g_passthru = false;          // CFR_DX11_PASSTHRU=1: the layer only observes, the program runs on card A alone
bool bypass(void* c) { return g_passthru || g_noMirror || !g_vt[*reinterpret_cast<void***>(c)].main; }

#define CF(i, ret, ...) reinterpret_cast<ret(STDMETHODCALLTYPE*)(__VA_ARGS__)>(ctxOrig(c, i))
#define A_CTX gCtx[0]

bool patchSlot(void** slot, void* hook, void** orig) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    if (orig) *orig = *slot;
    *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

// ---- formats ----------------------------------------------------------------------------------------------------------
uint32_t bitsPerPixel(uint32_t f) {
    if (f >= 1 && f <= 4) return 128;
    if (f >= 5 && f <= 8) return 96;
    if (f >= 9 && f <= 22) return 64;
    if (f >= 23 && f <= 47) return 32;
    if (f >= 48 && f <= 59) return 16;
    if (f >= 60 && f <= 65) return 8;
    if (f == 66) return 1;
    if (f == 67) return 32;
    if (f == 68 || f == 69) return 16;
    if (f >= 70 && f <= 72) return 4;
    if (f >= 73 && f <= 78) return 8;
    if (f >= 79 && f <= 81) return 4;
    if (f >= 82 && f <= 84) return 8;
    if (f == 85 || f == 86) return 16;
    if (f >= 87 && f <= 93) return 32;
    if (f >= 94 && f <= 99) return 8;
    return 32;
}
bool isBc(uint32_t f) { return (f >= 70 && f <= 84) || (f >= 94 && f <= 99); }
uint64_t mipBytes(uint32_t f, uint64_t w, uint64_t h) {
    if (!w) w = 1;
    if (!h) h = 1;
    if (isBc(f)) return ((w + 3) / 4) * ((h + 3) / 4) * (bitsPerPixel(f) * 2);   // 4x4 block = 16 texels
    return w * h * bitsPerPixel(f) / 8;
}
UINT mipCount(const D3D11_TEXTURE2D_DESC& d) {
    if (d.MipLevels) return d.MipLevels;
    UINT m = d.Width > d.Height ? d.Width : d.Height, n = 1;
    while (m > 1) { m >>= 1; ++n; }
    return n;
}
uint64_t texBytes(const D3D11_TEXTURE2D_DESC& d) {
    uint64_t sum = 0; const UINT mips = mipCount(d);
    for (UINT m = 0; m < mips; ++m) sum += mipBytes(d.Format, d.Width >> m, d.Height >> m);
    return sum * (d.ArraySize ? d.ArraySize : 1);
}
DXGI_FORMAT typedColor(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
        default: return f;
    }
}
bool uintFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT: return true;
        default: return false;
    }
}

// ---- creating objects on a given card ---------------------------------------------------------------------------------
using CreateTexFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using CreateBufFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
using CreateSrvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
using CreateRtvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
using CreateDsvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**);
ID3D11Texture2D* makeTex(int card, const D3D11_TEXTURE2D_DESC& d, const D3D11_SUBRESOURCE_DATA* init) {
    ID3D11Texture2D* t = nullptr;
    if (FAILED(reinterpret_cast<CreateTexFn>(g_oDev[5])(gDev[card], &d, init, &t))) return nullptr;
    return t;
}
// the program's view description for a stand-in that has a single mip level
bool oneMipDesc(const D3D11_SHADER_RESOURCE_VIEW_DESC* in, D3D11_SHADER_RESOURCE_VIEW_DESC* out) {
    if (!in) return false;
    *out = *in;
    switch (in->ViewDimension) {
        case D3D11_SRV_DIMENSION_TEXTURE2D: out->Texture2D.MostDetailedMip = 0; out->Texture2D.MipLevels = 1; return true;
        case D3D11_SRV_DIMENSION_TEXTURE2DARRAY: out->Texture2DArray.MostDetailedMip = 0; out->Texture2DArray.MipLevels = 1; return true;
        case D3D11_SRV_DIMENSION_TEXTURECUBE: out->TextureCube.MostDetailedMip = 0; out->TextureCube.MipLevels = 1; return true;
        case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY: out->TextureCubeArray.MostDetailedMip = 0; out->TextureCubeArray.MipLevels = 1; return true;
        default: return false;
    }
}
ID3D11ShaderResourceView* makeSrv(int card, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* d) {
    ID3D11ShaderResourceView* v = nullptr;
    auto fn = reinterpret_cast<CreateSrvFn>(g_oDev[7]);
    if (SUCCEEDED(fn(gDev[card], r, d, &v)) && v) return v;
    { D3D11_SHADER_RESOURCE_VIEW_DESC d2; if (oneMipDesc(d, &d2) && SUCCEEDED(fn(gDev[card], r, &d2, &v)) && v) return v; }   // stand-ins have fewer mip levels than the program's view asks for
    if (d && SUCCEEDED(fn(gDev[card], r, nullptr, &v)) && v) return v;
    return nullptr;
}

ID3D11Texture2D* makeTexOn(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC& d, const D3D11_SUBRESOURCE_DATA* init) {
    ID3D11Texture2D* t = nullptr;
    if (!dev || FAILED(reinterpret_cast<CreateTexFn>(g_oDev[5])(dev, &d, init, &t))) return nullptr;
    return t;
}
ID3D11ShaderResourceView* makeSrvOn(ID3D11Device* dev, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* d) {
    ID3D11ShaderResourceView* v = nullptr;
    if (!dev) return nullptr;
    auto fn = reinterpret_cast<CreateSrvFn>(g_oDev[7]);
    if (SUCCEEDED(fn(dev, r, d, &v)) && v) return v;
    { D3D11_SHADER_RESOURCE_VIEW_DESC d2; if (oneMipDesc(d, &d2) && SUCCEEDED(fn(dev, r, &d2, &v)) && v) return v; }
    if (d && SUCCEEDED(fn(dev, r, nullptr, &v)) && v) return v;
    return nullptr;
}
// Every program device gets a twin on the other hardware adapter (shared per adapter). Programs create short-lived probe devices first,
// so objects of ALL devices are mirrored; the device that creates the swap chain becomes the main one (gDev[0]) later.
std::unordered_map<ID3D11Device*, ID3D11Device*> g_twinOfDev;   // program device -> twin
std::unordered_map<unsigned long long, ID3D11Device*> g_twinOnAdapter;   // LUID of the program's adapter -> twin device on the other adapter
std::unordered_map<ID3D11Device*, ID3D11DeviceContext*> g_twinCtx;
bool g_creatingTwin = false;
bool isTwin(ID3D11Device* d) { Lk l; return g_creatingTwin || g_twinCtx.count(d) != 0; }
ID3D11Device* twinOf(ID3D11Device* d) {
    { Lk l; auto it = g_twinOfDev.find(d); if (it != g_twinOfDev.end()) return it->second; }
    ID3D11Device* result = nullptr;
    IDXGIDevice* dd = nullptr; IDXGIAdapter* adA = nullptr;
    if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dd))) && dd) {
        dd->GetAdapter(&adA); dd->Release();
        DXGI_ADAPTER_DESC ad{}; if (adA) adA->GetDesc(&ad);
        IDXGIAdapter1* a1 = nullptr; DXGI_ADAPTER_DESC1 ad1{};
        if (adA && SUCCEEDED(adA->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&a1))) && a1) { a1->GetDesc1(&ad1); a1->Release(); }
        const unsigned long long key = (static_cast<unsigned long long>(ad.AdapterLuid.HighPart) << 32) | ad.AdapterLuid.LowPart;
        if (adA && !(ad1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            { Lk l; auto it = g_twinOnAdapter.find(key); if (it != g_twinOnAdapter.end()) result = it->second; }
            if (!result) {
                IDXGIFactory1* fac = nullptr; CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac));
                IDXGIAdapter1* adB = nullptr;
                for (UINT i = 0; fac;  ++i) {
                    IDXGIAdapter1* a = nullptr;
                    if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
                    DXGI_ADAPTER_DESC1 x{}; a->GetDesc1(&x);
                    if (!(x.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && std::memcmp(&x.AdapterLuid, &ad.AdapterLuid, sizeof(LUID)) != 0 && !adB) adB = a; else a->Release();
                }
                if (fac) fac->Release();
                if (adB) {
                    ID3D11Device* tw = nullptr; ID3D11DeviceContext* tc = nullptr; D3D_FEATURE_LEVEL fl;
                    g_creatingTwin = true;
                    const HRESULT chr = D3D11CreateDevice(adB, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &tw, &fl, &tc);
                    g_creatingTwin = false;
                    if (SUCCEEDED(chr) && tw) {
                        { Lk l; g_twinCtx[tw] = tc; g_twinOnAdapter[key] = tw; }
                        result = tw;
                        DXGI_ADAPTER_DESC bd{}; adB->GetDesc(&bd);
                        logf("twin device %p on '%ls' for program devices on '%ls'", static_cast<void*>(tw), bd.Description, ad.Description);
                    }
                    adB->Release();
                }
            }
        }
        if (adA) adA->Release();
    }
    { Lk l; g_twinOfDev[d] = result; }
    return result;
}

// ---- release tracking: free the card B side when the program frees its object ----------------------------------------
std::unordered_map<void**, void*> g_relOrig;   // vtable -> original Release
void onDestroy(void* self);
ULONG STDMETHODCALLTYPE hRelease(IUnknown* self) {
    void* orig;
    { Lk l; auto it = g_relOrig.find(*reinterpret_cast<void***>(self)); orig = it == g_relOrig.end() ? nullptr : it->second; }
    if (!orig) return 0;
    const bool tracked = [&] { Lk l; return g_tex.count(self) || g_srv.count(self) || g_pair.count(self) || g_viewRes.count(self) || g_buf.count(self); }();
    const ULONG r = reinterpret_cast<ULONG(STDMETHODCALLTYPE*)(IUnknown*)>(orig)(self);
    if (r == 0 && tracked) onDestroy(self);
    return r;
}
void trackRelease(void* obj) {
    void** vt = *reinterpret_cast<void***>(obj);
    { Lk l; if (g_relOrig.count(vt)) return; g_relOrig[vt] = nullptr; }
    void* orig = nullptr;
    if (patchSlot(&vt[2], reinterpret_cast<void*>(&hRelease), &orig)) { Lk l; g_relOrig[vt] = orig; }
}
void onDestroy(void* self) {
    IUnknown* rel[4] = {};
    {
        Lk l;
        auto t = g_tex.find(self);
        if (t != g_tex.end()) {
            TexInfo& ti = t->second;
            for (int x = 0; x < 2; ++x) if (ti.real[x]) g_bytes[x] -= ti.bytes;
            if (ti.real[1] && ti.real[1] != self) rel[0] = ti.real[1];
            if (ti.real[0] && ti.real[0] != self) rel[1] = ti.real[0];
            g_tex.erase(t);
        }
        auto s = g_srv.find(self);
        if (s != g_srv.end()) { if (s->second.v[1] && s->second.v[1] != self) rel[2] = s->second.v[1]; if (s->second.v[0] && s->second.v[0] != self) rel[3] = s->second.v[0]; g_srv.erase(s); }
        auto p = g_pair.find(self);
        if (p != g_pair.end()) { if (!rel[0]) rel[0] = static_cast<IUnknown*>(p->second); g_pair.erase(p); }
        auto b = g_buf.find(self);
        if (b != g_buf.end()) { g_bytes[0] -= b->second.ByteWidth; g_bytes[1] -= b->second.ByteWidth; g_buf.erase(b); }
        g_viewRes.erase(self); g_dssFunc.erase(self); g_blendOn.erase(self); g_gpu.erase(self);
    }
    for (IUnknown* u : rel) if (u) u->Release();
}

// ---- device hooks -----------------------------------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE hCreateBuffer(ID3D11Device* d, const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
    auto real = reinterpret_cast<CreateBufFn>(g_oDev[3]);
    HRESULT hr = real(d, desc, init, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11Buffer* b = nullptr;
    if (SUCCEEDED(real(tw, desc, init, &b)) && b) { Lk l; g_pair[*out] = b; g_buf[*out] = *desc; g_bytes[0] += desc->ByteWidth; g_bytes[1] += desc->ByteWidth; }
    else ++g_unmirrored;
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateTex2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    auto real = reinterpret_cast<CreateTexFn>(g_oDev[5]);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || !desc || !out) return real(d, desc, init, out);
    const uint64_t bytes = texBytes(*desc);
    const bool split = desc->BindFlags == D3D11_BIND_SHADER_RESOURCE && (desc->Usage == D3D11_USAGE_IMMUTABLE || desc->Usage == D3D11_USAGE_DEFAULT) && bytes >= g_minSplitBytes &&
                       desc->SampleDesc.Count == 1 && desc->CPUAccessFlags == 0 && desc->MiscFlags == 0 && gDev[0] && d == gDev[0] && tw == gDev[1];
    TexInfo ti{}; ti.desc = *desc; ti.bytes = bytes;
    if (split) {
        static const int mode = [] { char e[8]; return GetEnvironmentVariableA("CFR_DX11_PLACE", e, sizeof(e)) ? e[0] : 0; }();   // test knob: A / B = everything on one card
        const int home = mode == 'B' ? 1 : mode == 'A' ? 0 : (g_bytes[1] < g_bytes[0] ? 1 : 0);
        ID3D11Texture2D* realTex = makeTex(home, *desc, init);
        if (!realTex) { logf("split texture failed on card %d, falling back to a mirror", home); }
        else {
            D3D11_TEXTURE2D_DESC sd = *desc; sd.Width = 4; sd.Height = 4; sd.MipLevels = 1; sd.Usage = D3D11_USAGE_DEFAULT;
            if (home == 0) { *out = realTex; ti.real[0] = realTex; }
            else {
                ID3D11Texture2D* stand = makeTex(0, sd, nullptr);
                if (!stand) { realTex->Release(); return real(d, desc, init, out); }
                *out = stand; ti.real[1] = realTex;
            }
            ti.home = home; ti.split = true;
            { Lk l; g_tex[*out] = ti; g_bytes[home] += bytes; }
            trackRelease(*out);
            return S_OK;
        }
    }
    HRESULT hr = real(d, desc, init, out);
    if (FAILED(hr) || !*out) return hr;
    ti.real[0] = *out;
    ti.real[1] = makeTexOn(tw, *desc, init);
    if (!ti.real[1]) ++g_unmirrored;
    { Lk l; g_tex[*out] = ti; g_bytes[0] += bytes; if (ti.real[1]) g_bytes[1] += bytes; }
    trackRelease(*out);
    return hr;
}
// 1D and 3D textures: plain mirrors
HRESULT STDMETHODCALLTYPE hCreateTex3D(ID3D11Device* d, const D3D11_TEXTURE3D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture3D** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture3D**);
    auto real = reinterpret_cast<Fn>(g_oDev[6]);
    HRESULT hr = real(d, desc, init, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11Texture3D* t = nullptr;
    if (SUCCEEDED(real(tw, desc, init, &t)) && t) { Lk l; g_pair[*out] = t; } else ++g_unmirrored;
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateTex1D(ID3D11Device* d, const D3D11_TEXTURE1D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture1D** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture1D**);
    auto real = reinterpret_cast<Fn>(g_oDev[4]);
    HRESULT hr = real(d, desc, init, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11Texture1D* t = nullptr;
    if (SUCCEEDED(real(tw, desc, init, &t)) && t) { Lk l; g_pair[*out] = t; } else ++g_unmirrored;
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateSrv(ID3D11Device* d, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ID3D11ShaderResourceView** out) {
    auto real = reinterpret_cast<CreateSrvFn>(g_oDev[7]);
    HRESULT hr = real(d, r, desc, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw) return hr;
    if (FAILED(hr) && desc) { D3D11_SHADER_RESOURCE_VIEW_DESC d2; if (oneMipDesc(desc, &d2)) hr = real(d, r, &d2, out); if (FAILED(hr)) hr = real(d, r, nullptr, out); }
    if (FAILED(hr)) { static int n = 0; if (n++ < 10) logf("CreateShaderResourceView failed even with fallbacks: 0x%08lx view dim %d fmt %d", static_cast<unsigned long>(hr), desc ? static_cast<int>(desc->ViewDimension) : -1, desc ? static_cast<int>(desc->Format) : -1); }
    if (FAILED(hr) || !out || !*out) return hr;
    SrvInfo si{}; si.res = r; si.hasDesc = desc != nullptr; if (desc) si.desc = *desc;
    TexInfo ti{}; bool isTex = false;
    { Lk l; auto t = g_tex.find(r); if (t != g_tex.end()) { ti = t->second; isTex = true; } }
    if (isTex) {
        if (!ti.split) { si.v[0] = *out; if (ti.real[1]) si.v[1] = makeSrvOn(tw, ti.real[1], desc); }
        else if (ti.home == 0) si.v[0] = *out;
        else si.v[1] = makeSrvOn(tw, ti.real[1], desc);
    } else {
        void* rb = mirrorOf(r);
        si.v[0] = *out;
        if (rb) si.v[1] = makeSrvOn(tw, static_cast<ID3D11Resource*>(rb), desc); else ++g_unmirrored;
    }
    { Lk l; g_srv[*out] = si; }
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateRtv(ID3D11Device* d, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* desc, ID3D11RenderTargetView** out) {
    auto real = reinterpret_cast<CreateRtvFn>(g_oDev[9]);
    HRESULT hr = real(d, r, desc, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11RenderTargetView* v = nullptr;
    if (void* rb = mirrorOf(r)) real(tw, static_cast<ID3D11Resource*>(rb), desc, &v);
    { Lk l; g_viewRes[*out] = r; if (v) g_pair[*out] = v; }
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateDsv(ID3D11Device* d, ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView** out) {
    auto real = reinterpret_cast<CreateDsvFn>(g_oDev[10]);
    HRESULT hr = real(d, r, desc, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11DepthStencilView* v = nullptr;
    if (void* rb = mirrorOf(r)) real(tw, static_cast<ID3D11Resource*>(rb), desc, &v);
    { Lk l; g_viewRes[*out] = r; if (v) g_pair[*out] = v; }
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateUav(ID3D11Device* d, ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc, ID3D11UnorderedAccessView** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*, ID3D11UnorderedAccessView**)>(g_oDev[8])(d, r, desc, out);
    if (d == gDev[0]) { ++g_uavCreates; if (SUCCEEDED(hr) && out && *out) { { Lk l; g_viewRes[*out] = r; } trackRelease(*out); } }
    return hr;
}
#define MIRROR_CREATE(NAME, IDX, DESCT, OUTT)                                                                                           \
    HRESULT STDMETHODCALLTYPE NAME(ID3D11Device* d, const DESCT* desc, OUTT** out) {                                                     \
        using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const DESCT*, OUTT**);                                                       \
        Fn real = reinterpret_cast<Fn>(g_oDev[IDX]);                                                                                       \
        HRESULT hr = real(d, desc, out);                                                                                                   \
        ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;                                                          \
        OUTT* o = nullptr; if (SUCCEEDED(real(tw, desc, &o)) && o) { Lk l; g_pair[*out] = o; } else ++g_unmirrored;                   \
        trackRelease(*out);                                                                                                                \
        return hr;                                                                                                                         \
    }
MIRROR_CREATE(hCreateSampler, 23, D3D11_SAMPLER_DESC, ID3D11SamplerState)
MIRROR_CREATE(hCreateRaster, 22, D3D11_RASTERIZER_DESC, ID3D11RasterizerState)
HRESULT STDMETHODCALLTYPE hCreateBlend(ID3D11Device* d, const D3D11_BLEND_DESC* desc, ID3D11BlendState** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BLEND_DESC*, ID3D11BlendState**);
    Fn real = reinterpret_cast<Fn>(g_oDev[20]);
    HRESULT hr = real(d, desc, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && desc && out && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11BlendState* o = nullptr;
    if (SUCCEEDED(real(tw, desc, &o)) && o) { bool on = false; for (int i = 0; i < 8; ++i) if (desc->RenderTarget[i].BlendEnable) on = true; Lk l; g_pair[*out] = o; g_blendOn[*out] = on; } else ++g_unmirrored;
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateDss(ID3D11Device* d, const D3D11_DEPTH_STENCIL_DESC* desc, ID3D11DepthStencilState** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_DEPTH_STENCIL_DESC*, ID3D11DepthStencilState**);
    Fn real = reinterpret_cast<Fn>(g_oDev[21]);
    HRESULT hr = real(d, desc, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11DepthStencilState* o = nullptr;
    if (SUCCEEDED(real(tw, desc, &o)) && o) { Lk l; g_pair[*out] = o; g_dssFunc[*out] = DssInfo{desc->DepthFunc, desc->DepthEnable != 0, desc->DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL}; } else ++g_unmirrored;
    trackRelease(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateLayout(ID3D11Device* d, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* code, SIZE_T len, ID3D11InputLayout** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**);
    Fn real = reinterpret_cast<Fn>(g_oDev[11]);
    HRESULT hr = real(d, e, n, code, len, out);
    ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;
    ID3D11InputLayout* o = nullptr; if (SUCCEEDED(real(tw, e, n, code, len, &o)) && o) { Lk l; g_pair[*out] = o; } else ++g_unmirrored;
    trackRelease(*out);
    return hr;
}
#define MIRROR_SHADER(NAME, IDX, OUTT)                                                                                                  \
    HRESULT STDMETHODCALLTYPE NAME(ID3D11Device* d, const void* code, SIZE_T len, ID3D11ClassLinkage* cl, OUTT** out) {                  \
        using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, OUTT**);                           \
        Fn real = reinterpret_cast<Fn>(g_oDev[IDX]);                                                                                       \
        HRESULT hr = real(d, code, len, cl, out);                                                                                          \
        ID3D11Device* tw = (!g_passthru && !g_noMirror && d && !isTwin(d)) ? twinOf(d) : nullptr; if (!tw || FAILED(hr) || !out || !*out) return hr;                                                          \
        OUTT* o = nullptr; if (SUCCEEDED(real(tw, code, len, nullptr, &o)) && o) { Lk l; g_pair[*out] = o; } else ++g_unmirrored;    \
        trackRelease(*out);                                                                                                                \
        return hr;                                                                                                                         \
    }
MIRROR_SHADER(hCreateVs, 12, ID3D11VertexShader)
MIRROR_SHADER(hCreatePs, 15, ID3D11PixelShader)
MIRROR_SHADER(hCreateHs, 16, ID3D11HullShader)
MIRROR_SHADER(hCreateDs, 17, ID3D11DomainShader)
MIRROR_SHADER(hCreateCs, 18, ID3D11ComputeShader)

// ---- pass state -------------------------------------------------------------------------------------------------------
ID3D11RenderTargetView* g_rtv[8] = {};   // render targets the program has bound (card A handles)
UINT g_nRt = 0;
ID3D11DepthStencilView* g_dsv = nullptr;
ID3D11DepthStencilState* g_dss = nullptr;
ID3D11BlendState* g_blendSt = nullptr;
D3D11_COMPARISON_FUNC g_passFunc = D3D11_COMPARISON_LESS;
bool g_passB = false;                    // card B drew something in this pass
struct PassStat { long long cur = 0, prev = 0; };
std::unordered_map<unsigned long long, PassStat> g_passStats;
PassStat* g_passStat = nullptr;
long long g_minPassDraws = 300;
double g_ftMax = 0; long long g_ftSlow = 0, g_ftHitch = 0;
unsigned long long g_passKey = 0;
long long g_maxElig = 0, g_maxEligAny = 0;
std::unordered_map<void*, long long> g_blockCount;   // resource -> draws it kept on card A
// ---- per-pass GPU timing on card A (CFR_DX11_TIMING=1): a timestamp at every render-target change, read back a few frames later ---------------
bool g_timing = false;
struct TKey { std::string desc; int cls = 3; };   // cls: 0 depth only, 1 colour + depth, 2 colour only, 3 nothing bound
struct TFrame { ID3D11Query* disjoint = nullptr; std::vector<ID3D11Query*> ts; std::vector<unsigned long long> keys; std::vector<long long> draws; bool open = false, pending = false; };
struct TAgg { double ms = 0; long long draws = 0, count = 0; };
TFrame g_tf[6]; int g_tfCur = 0;
std::vector<ID3D11Query*> g_tpool;
std::unordered_map<unsigned long long, TKey> g_tkeys;
std::unordered_map<unsigned long long, TAgg> g_tagg;
double g_tGpuMs = 0, g_tWallMs = 0; long long g_tFrames = 0, g_tNotReady = 0, g_tDisjoint = 0, g_tSkipped = 0, g_tMarks = 0, g_tTsFail = 0, g_tHarvest = 0; HRESULT g_tFirstTsHr = S_OK;
unsigned long long g_tLastTick = 0;
ID3D11Query* tsQuery() {
    if (!g_tpool.empty()) { ID3D11Query* q = g_tpool.back(); g_tpool.pop_back(); return q; }
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP, 0}; ID3D11Query* q = nullptr;
    return SUCCEEDED(gDev[0]->CreateQuery(&qd, &q)) ? q : nullptr;
}
std::string describeRes(void* res) {
    Lk l; auto t = g_tex.find(res);
    if (t == g_tex.end()) return "?";
    char b[96]; std::snprintf(b, sizeof(b), "%ux%u fmt%u%s", t->second.desc.Width, t->second.desc.Height, static_cast<unsigned>(t->second.desc.Format), t->second.desc.ArraySize > 1 ? " array" : "");
    return b;
}
void timingMark(unsigned long long key, UINT nRt, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (!g_timing || !gCtx[0]) return;
    if (!g_tkeys.count(key)) {
        TKey k; void* r0 = nullptr; void* dr = nullptr;
        { Lk l; if (nRt && rtv && rtv[0]) { auto v = g_viewRes.find(rtv[0]); if (v != g_viewRes.end()) r0 = v->second; } if (dsv) { auto v = g_viewRes.find(dsv); if (v != g_viewRes.end()) dr = v->second; } }
        k.cls = (nRt && dsv) ? 1 : (dsv ? 0 : (nRt ? 2 : 3));
        char b[64]; std::snprintf(b, sizeof(b), "%u RT", nRt);
        k.desc = std::string(b) + (nRt ? " [" + describeRes(r0) + "]" : "") + (dsv ? " + depth [" + describeRes(dr) + "]" : " no depth");
        g_tkeys[key] = k;
    }
    TFrame& f = g_tf[g_tfCur];
    if (f.pending) { ++g_tSkipped; return; }   // the ring is full: this frame is not measured
    ++g_tMarks;
    if (!f.open) {
        if (!f.disjoint) { D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}; gDev[0]->CreateQuery(&qd, &f.disjoint); }
        if (!f.disjoint) return;
        gCtx[0]->Begin(f.disjoint); f.open = true;
    }
    ID3D11Query* q = tsQuery(); if (!q) return;
    gCtx[0]->End(q); f.ts.push_back(q); f.keys.push_back(key); f.draws.push_back(g_drawsOn[0]);
}
void timingFrameEnd() {
    if (!g_timing || !gCtx[0]) return;
    TFrame& f = g_tf[g_tfCur];
    if (f.open) {
        ID3D11Query* q = tsQuery();
        if (q) { gCtx[0]->End(q); f.ts.push_back(q); f.keys.push_back(0); f.draws.push_back(g_drawsOn[0]); }
        gCtx[0]->End(f.disjoint); f.open = false; f.pending = true;
        g_tfCur = (g_tfCur + 1) % 6;
    }
    static double lastWall = 0; const double now = nowMs();
    for (int step = 0; step < 6; ++step) {   // oldest pending first (the slot about to be reused)
        TFrame& o = g_tf[(g_tfCur + step) % 6];
        if (!o.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        if (gCtx[0]->GetData(o.disjoint, &dj, sizeof(dj), 0) != S_OK) { ++g_tNotReady; break; }
        if (dj.Disjoint) ++g_tDisjoint;
        std::vector<UINT64> t(o.ts.size()); bool ok = !dj.Disjoint, wait = false;
        ++g_tHarvest;
        for (size_t i = 0; i < o.ts.size() && ok; ++i) { const HRESULT th = gCtx[0]->GetData(o.ts[i], &t[i], sizeof(UINT64), 0); if (th != S_OK) { ok = false; if (th == S_FALSE) wait = true; else { ++g_tTsFail; if (g_tFirstTsHr == S_OK) g_tFirstTsHr = th; } } }
        if (wait) { ++g_tNotReady; break; }   // not finished yet: try again next frame
        if (ok && t.size() >= 2) {
            for (size_t i = 0; i + 1 < t.size(); ++i) { TAgg& a = g_tagg[o.keys[i]]; a.ms += (t[i + 1] - t[i]) * 1000.0 / static_cast<double>(dj.Frequency); a.draws += o.draws[i + 1] - o.draws[i]; ++a.count; }
            g_tGpuMs += (t.back() - t.front()) * 1000.0 / static_cast<double>(dj.Frequency); ++g_tFrames;
        }
        for (auto q : o.ts) g_tpool.push_back(q);
        o.ts.clear(); o.keys.clear(); o.draws.clear(); o.pending = false;
    }
    if (lastWall > 0) g_tWallMs += now - lastWall;
    lastWall = now;
}
void dumpTiming() {
    if (!g_timing) return;
    logf("timing debug: marks %lld, skipped %lld, not ready %lld, disjoint %lld, frames %lld, harvest attempts %lld, timestamp read failures %lld (first hr 0x%08lx)", g_tMarks, g_tSkipped, g_tNotReady, g_tDisjoint, g_tFrames, g_tHarvest, g_tTsFail, static_cast<unsigned long>(g_tFirstTsHr));
    if (g_tFrames == 0) return;
    std::vector<std::pair<double, unsigned long long>> v; double cls[4] = {}; long long clsPass[4] = {};
    for (auto& kv : g_tagg) { if (!kv.first) continue; v.push_back({kv.second.ms, kv.first}); auto k = g_tkeys.find(kv.first); const int c = k != g_tkeys.end() ? k->second.cls : 3; cls[c] += kv.second.ms; clsPass[c] += kv.second.count; }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    const double nf = static_cast<double>(g_tFrames);
    logf("timing: %lld frames measured; GPU time per frame %.2f ms (sum of passes), wall time per frame %.2f ms; passes per frame %lld", g_tFrames, g_tGpuMs / nf, g_tWallMs / nf, (clsPass[0] + clsPass[1] + clsPass[2] + clsPass[3]) / g_tFrames);
    logf("timing by class (ms per frame / share of GPU time / passes per frame): depth only %.2f / %.0f%% / %lld, colour+depth %.2f / %.0f%% / %lld, colour only %.2f / %.0f%% / %lld, nothing bound %.2f / %.0f%% / %lld",
         cls[0] / nf, 100 * cls[0] / g_tGpuMs, clsPass[0] / g_tFrames, cls[1] / nf, 100 * cls[1] / g_tGpuMs, clsPass[1] / g_tFrames, cls[2] / nf, 100 * cls[2] / g_tGpuMs, clsPass[2] / g_tFrames, cls[3] / nf, 100 * cls[3] / g_tGpuMs, clsPass[3] / g_tFrames);
    for (size_t i = 0; i < v.size() && i < 20; ++i) {
        const TAgg& a = g_tagg[v[i].second]; const TKey& k = g_tkeys[v[i].second];
        logf("  %6.2f ms/frame (%4.1f%%), %5.1f runs/frame, %7.0f draws/frame: %s", a.ms / nf, 100 * a.ms / g_tGpuMs, static_cast<double>(a.count) / nf, static_cast<double>(a.draws) / nf, k.desc.c_str());
    }
}
void dumpBlockers() {
    std::vector<std::pair<long long, void*>> v;
    { Lk l; for (auto& kv : g_blockCount) v.push_back({kv.second, kv.first}); }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    long long total = 0; for (auto& e : v) total += e.first;
    logf("blockers: %zu distinct resources kept %lld draws on card A; top 25:", v.size(), total);
    for (size_t i = 0; i < v.size() && i < 25; ++i) {
        Lk l; auto t = g_tex.find(v[i].second); auto b = g_buf.find(v[i].second);
        if (t != g_tex.end()) logf("  %9lld draws: texture %ux%u fmt %u mips %u array %u bind 0x%x usage %d (%.1f MB)", v[i].first, t->second.desc.Width, t->second.desc.Height, t->second.desc.Format, t->second.desc.MipLevels, t->second.desc.ArraySize, t->second.desc.BindFlags, static_cast<int>(t->second.desc.Usage), t->second.bytes / 1048576.0);
        else if (b != g_buf.end()) logf("  %9lld draws: buffer %u bytes bind 0x%x usage %d misc 0x%x", v[i].first, b->second.ByteWidth, b->second.BindFlags, static_cast<int>(b->second.Usage), b->second.MiscFlags);
        else logf("  %9lld draws: unknown resource", v[i].first);
    }
}
void dumpMemory() {
    dumpTiming();
    dumpBlockers();
        struct Cat { const char* name; uint64_t bytes = 0; long long n = 0; };
        Cat c[8] = {{"split (one card holds it)"}, {"SRV only, immutable/default, < min split size"}, {"SRV only, with CPU/misc flags or MSAA"}, {"render target / depth / UAV textures"}, {"dynamic or staging textures"}, {"other textures"}, {"buffers"}, {"-"}};
        { Lk l;
          for (auto& kv : g_tex) { const TexInfo& t = kv.second; int k = 5;
            if (t.split) k = 0; else if (t.desc.BindFlags == D3D11_BIND_SHADER_RESOURCE && (t.desc.Usage == D3D11_USAGE_IMMUTABLE || t.desc.Usage == D3D11_USAGE_DEFAULT) && t.desc.CPUAccessFlags == 0 && t.desc.MiscFlags == 0 && t.desc.SampleDesc.Count == 1) k = 1;
            else if (t.desc.BindFlags == D3D11_BIND_SHADER_RESOURCE) k = 2; else if (t.desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) k = 3; else if (t.desc.Usage == D3D11_USAGE_DYNAMIC || t.desc.Usage == D3D11_USAGE_STAGING) k = 4;
            c[k].bytes += t.bytes; ++c[k].n; }
          for (auto& kv : g_buf) { c[6].bytes += kv.second.ByteWidth; ++c[6].n; } }
        for (int i = 0; i < 7; ++i) logf("memory by kind: %-48s %6lld objects %8.0f MB", c[i].name, c[i].n, c[i].bytes / 1048576.0);
}

std::wstring g_cfgPath;
void passStatsRoll() {
    long long m = 0;
    for (auto& kv : g_passStats) { kv.second.prev = kv.second.cur; if (kv.second.cur > m) m = kv.second.cur; kv.second.cur = 0; }
    g_maxElig = m; if (m > g_maxEligAny) g_maxEligAny = m;
}
// live tuning: %LOCALAPPDATA%\CrossFireReborn\dx11_min_pass_draws.txt holds the threshold (checked every 120 frames)
void readLiveConfig() {
    if (g_cfgPath.empty()) return;
    { const std::wstring dp = g_cfgPath.substr(0, g_cfgPath.rfind(L'\\')) + L"\\dx11_dump_now.txt"; if (GetFileAttributesW(dp.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(dp.c_str()); dumpMemory(); } }
    FILE* f = _wfopen(g_cfgPath.c_str(), L"r");
    if (!f) return;
    long long v = 0; if (std::fscanf(f, "%lld", &v) == 1 && v >= 0 && v != g_minPassDraws) { g_minPassDraws = v; logf("live config: pass draw threshold %lld", v); }
    std::fclose(f);
}
bool g_passOk = false;                   // this pass can be merged (depth known, writable, supported format)
long long g_drawsGpuInput = 0;           // draws kept on card A because they read something card A's GPU wrote
long long g_whyNo[6] = {};               // why passes are not given to card B: no depth, no twin depth, MSAA/format, read-only depth, other
ID3D11ShaderResourceView* g_vsSrvH[32] = {};
UINT g_vsN = 0, g_vsVer = 1, g_boundVsVer[2] = {}, g_lastVsN[2] = {};
ID3D11Buffer* g_vbH[32] = {};
ID3D11Buffer* g_ibH = nullptr;
ID3D11ShaderResourceView* g_psSrvH[128] = {};   // pixel shader views the program has bound (applied at draw time)
UINT g_psN = 0, g_srvVer = 1, g_boundVer[2] = {}, g_lastN[2] = {};
long long g_load[2] = {};
void* gBackbuffer = nullptr;
bool g_inMerge = false;

// ---- lazy duplication of a split texture onto the other card ----------------------------------------------------------
bool ensureReal(void* handle, int X) {
    TexInfo ti{};
    { Lk l; auto t = g_tex.find(handle); if (t == g_tex.end()) return true; ti = t->second; }
    if (ti.real[X]) return true;
    const double t0 = nowMs();
    const int S = 1 - X;
    ID3D11Texture2D* src = ti.real[S];
    if (!src) return false;
    D3D11_TEXTURE2D_DESC sd = ti.desc; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Texture2D* stg = makeTex(S, sd, nullptr);
    if (!stg) return false;
    const UINT n = mipCount(ti.desc) * (ti.desc.ArraySize ? ti.desc.ArraySize : 1);
    if (S == 0) reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)>(ctxOrig(A_CTX, 47))(A_CTX, stg, src);
    else gCtx[1]->CopyResource(stg, src);
    std::vector<D3D11_SUBRESOURCE_DATA> init(n);
    bool ok = true; UINT mapped = 0;
    for (UINT i = 0; i < n; ++i) {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = S == 0 ? reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*)>(ctxOrig(A_CTX, 14))(A_CTX, stg, i, D3D11_MAP_READ, 0, &m)
                                  : gCtx[1]->Map(stg, i, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr)) { ok = false; break; }
        init[i].pSysMem = m.pData; init[i].SysMemPitch = m.RowPitch; init[i].SysMemSlicePitch = m.DepthPitch; ++mapped;
    }
    ID3D11Texture2D* dup = nullptr;
    if (ok) dup = makeTex(X, ti.desc, init.data());
    for (UINT i = 0; i < mapped; ++i) {
        if (S == 0) reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT)>(ctxOrig(A_CTX, 15))(A_CTX, stg, i);
        else gCtx[1]->Unmap(stg, i);
    }
    stg->Release();
    if (!dup) { logf("duplicate of a %.1f MB texture onto card %d failed", ti.bytes / 1048576.0, X); return false; }
    { Lk l; auto t = g_tex.find(handle); if (t != g_tex.end()) { t->second.real[X] = dup; g_bytes[X] += ti.bytes; } else { dup->Release(); return true; } }
    ++g_dupCount; g_dupBytes += static_cast<long long>(ti.bytes); g_phDup += nowMs() - t0;
    return true;
}
ID3D11ShaderResourceView* localSrv(ID3D11ShaderResourceView* view, int X) {
    SrvInfo si{}; TexInfo ti{}; bool isTex = false;
    { Lk l; auto s = g_srv.find(view); if (s == g_srv.end()) return X == 0 ? view : nullptr; si = s->second; auto t = g_tex.find(si.res); if (t != g_tex.end()) { ti = t->second; isTex = true; } }
    if (si.v[X]) return si.v[X];
    if (!isTex) return nullptr;
    if (!ensureReal(si.res, X)) return nullptr;
    ID3D11Texture2D* r = nullptr;
    { Lk l; auto t = g_tex.find(si.res); if (t != g_tex.end()) r = t->second.real[X]; }
    if (!r) return nullptr;
    ID3D11ShaderResourceView* v = makeSrv(X, r, si.hasDesc ? &si.desc : nullptr);
    { Lk l; auto s = g_srv.find(view); if (s != g_srv.end()) s->second.v[X] = v; }
    return v;
}

// ---- merge of card B's pass result into card A ------------------------------------------------------------------------
struct Xfer { ID3D11Texture2D* stg = nullptr; ID3D11Texture2D* tex = nullptr; ID3D11ShaderResourceView* srv = nullptr; UINT w = 0, h = 0; DXGI_FORMAT stgFmt = DXGI_FORMAT_UNKNOWN, texFmt = DXGI_FORMAT_UNKNOWN; };
Xfer g_xf[9];
std::map<std::tuple<int, int, int>, ID3D11PixelShader*> g_mergePs;   // (rt count, depth kind, 0)
ID3D11VertexShader* g_mergeVs = nullptr;
ID3D11RasterizerState* g_mergeRs = nullptr;
std::map<int, ID3D11DepthStencilState*> g_mergeDss;
bool g_mergeFailed = false;

enum { DK_FLOAT = 0, DK_U24 = 1, DK_F32S8 = 2 };
bool depthKinds(DXGI_FORMAT f, DXGI_FORMAT* tex, int* kind) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: *tex = DXGI_FORMAT_R32_FLOAT; *kind = DK_FLOAT; return true;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM: *tex = DXGI_FORMAT_R16_UNORM; *kind = DK_FLOAT; return true;
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: *tex = DXGI_FORMAT_R32_UINT; *kind = DK_U24; return true;
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: *tex = DXGI_FORMAT_R32G32_UINT; *kind = DK_F32S8; return true;
        default: return false;
    }
}
ID3D11PixelShader* mergePs(int n, int kind) {
    auto key = std::make_tuple(n, kind, 0);
    auto it = g_mergePs.find(key); if (it != g_mergePs.end()) return it->second;
    std::string s;
    for (int i = 0; i < n; ++i) s += "Texture2D<float4> c" + std::to_string(i) + " : register(t" + std::to_string(i) + ");\n";
    s += kind == DK_FLOAT ? "Texture2D<float> d : register(t8);\n" : kind == DK_U24 ? "Texture2D<uint> d : register(t8);\n" : "Texture2D<uint2> d : register(t8);\n";
    s += "struct O {\n";
    for (int i = 0; i < n; ++i) s += "  float4 o" + std::to_string(i) + " : SV_Target" + std::to_string(i) + ";\n";
    s += "  float z : SV_Depth;\n};\nO ps_main(float4 pos : SV_Position) {\n  int3 p = int3(pos.xy, 0);\n  O r;\n";
    for (int i = 0; i < n; ++i) s += "  r.o" + std::to_string(i) + " = c" + std::to_string(i) + ".Load(p);\n";
    s += kind == DK_FLOAT ? "  r.z = d.Load(p);\n" : kind == DK_U24 ? "  r.z = float(d.Load(p) & 0xFFFFFF) / 16777215.0;\n" : "  r.z = asfloat(d.Load(p).x);\n";
    s += "  return r;\n}\n";
    static auto comp = [] { HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll"); return m ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(m, "D3DCompile")) : nullptr; }();
    ID3D11PixelShader* ps = nullptr;
    if (comp) {
        ID3DBlob *b = nullptr, *e = nullptr;
        if (SUCCEEDED(comp(s.data(), s.size(), "merge", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &b, &e))) {
            using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
            reinterpret_cast<Fn>(g_oDev[15])(gDev[0], b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps);
            b->Release();
        } else logf("merge shader compile failed: %s", e ? static_cast<char*>(e->GetBufferPointer()) : "?");
    }
    g_mergePs[key] = ps;
    return ps;
}
bool mergeSetup() {
    if (g_mergeVs && g_mergeRs) return true;
    if (g_mergeFailed) return false;
    g_mergeFailed = true;
    static const char* kVs = "float4 vs_main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!m) return false;
    auto comp = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(m, "D3DCompile"));
    ID3DBlob *b = nullptr, *e = nullptr;
    if (FAILED(comp(kVs, std::strlen(kVs), "mergevs", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &b, &e))) return false;
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
    reinterpret_cast<Fn>(g_oDev[12])(gDev[0], b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_mergeVs);
    b->Release();
    D3D11_RASTERIZER_DESC rs{}; rs.FillMode = D3D11_FILL_SOLID; rs.CullMode = D3D11_CULL_NONE; rs.DepthClipEnable = FALSE;
    reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_RASTERIZER_DESC*, ID3D11RasterizerState**)>(g_oDev[22])(gDev[0], &rs, &g_mergeRs);
    g_mergeFailed = !(g_mergeVs && g_mergeRs);
    return !g_mergeFailed;
}
ID3D11DepthStencilState* mergeDss(D3D11_COMPARISON_FUNC f) {
    // strict compare: card B's cleared pixels (depth == clear value) must never win against card A's pixels that were not drawn either
    if (f == D3D11_COMPARISON_LESS_EQUAL) f = D3D11_COMPARISON_LESS;
    else if (f == D3D11_COMPARISON_GREATER_EQUAL) f = D3D11_COMPARISON_GREATER;
    else if (f != D3D11_COMPARISON_LESS && f != D3D11_COMPARISON_GREATER) f = D3D11_COMPARISON_LESS;
    auto it = g_mergeDss.find(static_cast<int>(f)); if (it != g_mergeDss.end()) return it->second;
    D3D11_DEPTH_STENCIL_DESC d{}; d.DepthEnable = TRUE; d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; d.DepthFunc = f;
    ID3D11DepthStencilState* s = nullptr;
    reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_DEPTH_STENCIL_DESC*, ID3D11DepthStencilState**)>(g_oDev[21])(gDev[0], &d, &s);
    g_mergeDss[static_cast<int>(f)] = s;
    return s;
}
// make sure transfer buffers for slot `i` exist: staging on card B (same format as the source), default texture + view on card A
bool xferPrepare(int i, UINT w, UINT h, DXGI_FORMAT stgFmt, DXGI_FORMAT texFmt) {
    Xfer& x = g_xf[i];
    if (x.stg && x.w == w && x.h == h && x.stgFmt == stgFmt && x.texFmt == texFmt) return true;
    if (x.stg) x.stg->Release();
    if (x.tex) x.tex->Release();
    if (x.srv) x.srv->Release();
    x = Xfer{};
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
    d.Format = stgFmt; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    x.stg = makeTex(1, d, nullptr);
    d.Format = texFmt; d.Usage = D3D11_USAGE_DEFAULT; d.CPUAccessFlags = 0; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    x.tex = makeTex(0, d, nullptr);
    if (x.tex) { D3D11_SHADER_RESOURCE_VIEW_DESC sv{}; sv.Format = texFmt; sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1; x.srv = makeSrv(0, x.tex, &sv); }
    x.w = w; x.h = h; x.stgFmt = stgFmt; x.texFmt = texFmt;
    return x.stg && x.tex && x.srv;
}

void mergePass() {
    if (!g_passB || g_inMerge) return;
    g_passB = false;
    if (!g_dsv) { ++g_mergeSkip; return; }
    if (!mergeSetup()) { ++g_mergeSkip; return; }
    const double t0 = nowMs();
    g_inMerge = true;
    struct Slot { int idx; ID3D11Texture2D* srcB; };
    std::vector<Slot> slots; ID3D11Texture2D* depB = nullptr; UINT W = 0, H = 0;
    ID3D11RenderTargetView* useRtv[8] = {};
    int kind = DK_FLOAT; DXGI_FORMAT depTexFmt = DXGI_FORMAT_R32_FLOAT, depStgFmt = DXGI_FORMAT_R32_TYPELESS;
    bool ok = true;
    void* depRes = nullptr; { Lk l; auto v = g_viewRes.find(g_dsv); if (v != g_viewRes.end()) depRes = v->second; }
    TexInfo dti{}; { Lk l; auto t = g_tex.find(depRes); if (t != g_tex.end()) dti = t->second; }
    if (!dti.real[1] || dti.desc.SampleDesc.Count != 1 || !depthKinds(dti.desc.Format, &depTexFmt, &kind)) ok = false;
    else { depB = dti.real[1]; W = dti.desc.Width; H = dti.desc.Height; depStgFmt = dti.desc.Format; }
    if (ok) { D3D11_DEPTH_STENCIL_VIEW_DESC dvd{}; g_dsv->GetDesc(&dvd); if (dvd.Flags & D3D11_DSV_READ_ONLY_DEPTH) ok = false; }
    const UINT nSlots = g_nRt;
    if (ok) {
        for (UINT i = 0; i < nSlots; ++i) {
            if (!g_rtv[i]) continue;
            void* rres = nullptr; { Lk l; auto v = g_viewRes.find(g_rtv[i]); if (v != g_viewRes.end()) rres = v->second; }
            TexInfo rti{}; { Lk l; auto t = g_tex.find(rres); if (t != g_tex.end()) rti = t->second; }
            if (!rti.real[1] || rti.desc.SampleDesc.Count != 1 || rti.desc.Width != W || rti.desc.Height != H) continue;
            D3D11_RENDER_TARGET_VIEW_DESC rvd{}; g_rtv[i]->GetDesc(&rvd);
            DXGI_FORMAT f = typedColor(rvd.Format != DXGI_FORMAT_UNKNOWN ? rvd.Format : typedColor(rti.desc.Format));
            if (uintFormat(f) || rvd.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D) continue;
            if (!xferPrepare(static_cast<int>(i), W, H, rti.desc.Format, f)) continue;
            useRtv[i] = g_rtv[i]; slots.push_back({static_cast<int>(i), rti.real[1]});
        }
        if (!xferPrepare(8, W, H, depStgFmt, depTexFmt)) ok = false;
    }
    ID3D11PixelShader* ps = ok ? mergePs(static_cast<int>(nSlots), kind) : nullptr;
    if (!ok || !ps) { ++g_mergeSkip; g_inMerge = false; return; }
    // copy everything on card B, then map and upload to card A
    for (const Slot& s : slots) gCtx[1]->CopySubresourceRegion(g_xf[s.idx].stg, 0, 0, 0, 0, s.srcB, 0, nullptr);
    gCtx[1]->CopySubresourceRegion(g_xf[8].stg, 0, 0, 0, 0, depB, 0, nullptr);
    auto upload = [&](int i) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(gCtx[1]->Map(g_xf[i].stg, 0, D3D11_MAP_READ, 0, &m))) return;
        reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT)>(ctxOrig(A_CTX, 48))(A_CTX, g_xf[i].tex, 0, nullptr, m.pData, m.RowPitch, 0);
        gCtx[1]->Unmap(g_xf[i].stg, 0);
    };
    for (const Slot& s : slots) upload(s.idx);
    upload(8);
    // draw the merge on card A inside the program's own pass (same depth buffer, only the colour slots we could transfer)
    ID3D11DeviceContext* c = A_CTX;
    ID3D11VertexShader* oVs = nullptr; ID3D11PixelShader* oPs = nullptr; ID3D11GeometryShader* oGs = nullptr; ID3D11HullShader* oHs = nullptr; ID3D11DomainShader* oDs = nullptr;
    ID3D11InputLayout* oLay = nullptr; D3D11_PRIMITIVE_TOPOLOGY oTop; ID3D11RasterizerState* oRs = nullptr; ID3D11BlendState* oBl = nullptr; FLOAT oBf[4]; UINT oBm; ID3D11DepthStencilState* oDss = nullptr; UINT oRef;
    D3D11_VIEWPORT oVp[16]; UINT nVp = 16; ID3D11ShaderResourceView* oSrv[9] = {};
    c->VSGetShader(&oVs, nullptr, nullptr); c->PSGetShader(&oPs, nullptr, nullptr); c->GSGetShader(&oGs, nullptr, nullptr); c->HSGetShader(&oHs, nullptr, nullptr); c->DSGetShader(&oDs, nullptr, nullptr);
    c->IAGetInputLayout(&oLay); c->IAGetPrimitiveTopology(&oTop); c->RSGetState(&oRs); c->OMGetBlendState(&oBl, oBf, &oBm); c->OMGetDepthStencilState(&oDss, &oRef); c->RSGetViewports(&nVp, oVp);
    c->PSGetShaderResources(0, 9, oSrv);
    const D3D11_COMPARISON_FUNC gf = g_passFunc;
    g_noMirror = true;
    c->OMSetRenderTargets(nSlots, useRtv, g_dsv);
    c->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    c->OMSetDepthStencilState(mergeDss(gf), 0);
    c->RSSetState(g_mergeRs);
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1}; c->RSSetViewports(1, &vp);
    c->IASetInputLayout(nullptr); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g_mergeVs, nullptr, 0); c->GSSetShader(nullptr, nullptr, 0); c->HSSetShader(nullptr, nullptr, 0); c->DSSetShader(nullptr, nullptr, 0); c->PSSetShader(ps, nullptr, 0);
    ID3D11ShaderResourceView* in[9] = {};
    for (UINT i = 0; i < nSlots; ++i) in[i] = useRtv[i] ? g_xf[i].srv : nullptr;
    in[8] = g_xf[8].srv;
    c->PSSetShaderResources(0, 9, in);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* none[9] = {}; c->PSSetShaderResources(0, 9, none);
    // restore the program's state
    c->OMSetRenderTargets(g_nRt, g_rtv, g_dsv);
    c->OMSetBlendState(oBl, oBf, oBm); c->OMSetDepthStencilState(oDss, oRef); c->RSSetState(oRs); c->RSSetViewports(nVp, oVp);
    c->IASetInputLayout(oLay); c->IASetPrimitiveTopology(oTop);
    c->VSSetShader(oVs, nullptr, 0); c->GSSetShader(oGs, nullptr, 0); c->HSSetShader(oHs, nullptr, 0); c->DSSetShader(oDs, nullptr, 0); c->PSSetShader(oPs, nullptr, 0);
    c->PSSetShaderResources(0, 9, oSrv);
    g_noMirror = false;
    for (IUnknown* u : std::initializer_list<IUnknown*>{oVs, oPs, oGs, oHs, oDs, oLay, oRs, oBl, oDss}) if (u) u->Release();
    for (auto* s : oSrv) if (s) s->Release();
    g_inMerge = false;
    ++g_merged; g_phMerge += nowMs() - t0;
    g_boundVer[0] = 0;   // pixel shader views on card A were replaced
}

// ---- context hooks ----------------------------------------------------------------------------------------------------
template <typename T> void translate(UINT n, T* const* in, T** out) { for (UINT i = 0; i < n; ++i) out[i] = in && in[i] ? static_cast<T*>(mirrorOf(in[i])) : nullptr; }

void STDMETHODCALLTYPE hVsCb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) { CF(7, void, ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*)(c, s, n, b); if (bypass(c) || n > 16) return; ID3D11Buffer* t[16] = {}; translate(n, b, t); gCtx[1]->VSSetConstantBuffers(s, n, t); }
void STDMETHODCALLTYPE hPsCb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) { CF(16, void, ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*)(c, s, n, b); if (bypass(c) || n > 16) return; ID3D11Buffer* t[16] = {}; translate(n, b, t); gCtx[1]->PSSetConstantBuffers(s, n, t); }
void STDMETHODCALLTYPE hPsSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    if (bypass(c)) { CF(8, void, ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)(c, s, n, v); return; }
    for (UINT i = 0; i < n && s + i < 128; ++i) g_psSrvH[s + i] = v ? v[i] : nullptr;
    UINT top = 0; for (UINT i = 0; i < 128; ++i) if (g_psSrvH[i]) top = i + 1;
    g_psN = top; ++g_srvVer;   // applied to the card that gets the next draw
}
void STDMETHODCALLTYPE hVsSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    if (bypass(c) || n > 32) { CF(25, void, ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)(c, s, n, v); return; }
    for (UINT i = 0; i < n && s + i < 32; ++i) g_vsSrvH[s + i] = v ? v[i] : nullptr;
    UINT top = 0; for (UINT i = 0; i < 32; ++i) if (g_vsSrvH[i]) top = i + 1;
    g_vsN = top; ++g_vsVer;   // applied to the card that gets the next draw (like the pixel shader views)
}
void STDMETHODCALLTYPE hVsSmp(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11SamplerState* const* v) { CF(26, void, ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*)(c, s, n, v); if (bypass(c) || n > 16) return; ID3D11SamplerState* t[16] = {}; translate(n, v, t); gCtx[1]->VSSetSamplers(s, n, t); }
void STDMETHODCALLTYPE hPsSet(ID3D11DeviceContext* c, ID3D11PixelShader* p, ID3D11ClassInstance* const* ci, UINT n) { CF(9, void, ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT)(c, p, ci, n); if (!bypass(c)) gCtx[1]->PSSetShader(static_cast<ID3D11PixelShader*>(mirrorOf(p)), nullptr, 0); }
void STDMETHODCALLTYPE hVsSet(ID3D11DeviceContext* c, ID3D11VertexShader* p, ID3D11ClassInstance* const* ci, UINT n) { CF(11, void, ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT)(c, p, ci, n); if (!bypass(c)) gCtx[1]->VSSetShader(static_cast<ID3D11VertexShader*>(mirrorOf(p)), nullptr, 0); }
void STDMETHODCALLTYPE hPsSmp(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11SamplerState* const* v) { CF(10, void, ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*)(c, s, n, v); if (bypass(c) || n > 16) return; ID3D11SamplerState* t[16] = {}; translate(n, v, t); gCtx[1]->PSSetSamplers(s, n, t); }
void STDMETHODCALLTYPE hIaLayout(ID3D11DeviceContext* c, ID3D11InputLayout* l) { CF(17, void, ID3D11DeviceContext*, ID3D11InputLayout*)(c, l); if (!bypass(c)) gCtx[1]->IASetInputLayout(static_cast<ID3D11InputLayout*>(mirrorOf(l))); }
void STDMETHODCALLTYPE hIaVb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b, const UINT* st, const UINT* of) { CF(18, void, ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*)(c, s, n, b, st, of); if (bypass(c) || n > 32) return; for (UINT i = 0; i < n && s + i < 32; ++i) g_vbH[s + i] = b ? b[i] : nullptr; ID3D11Buffer* t[32] = {}; translate(n, b, t); gCtx[1]->IASetVertexBuffers(s, n, t, st, of); }
void STDMETHODCALLTYPE hIaIb(ID3D11DeviceContext* c, ID3D11Buffer* b, DXGI_FORMAT f, UINT o) { CF(19, void, ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT)(c, b, f, o); if (!bypass(c)) g_ibH = b; if (!bypass(c)) gCtx[1]->IASetIndexBuffer(static_cast<ID3D11Buffer*>(mirrorOf(b)), f, o); }
void STDMETHODCALLTYPE hIaTopo(ID3D11DeviceContext* c, D3D11_PRIMITIVE_TOPOLOGY t) { CF(24, void, ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY)(c, t); if (!bypass(c)) gCtx[1]->IASetPrimitiveTopology(t); }
void applyOm(UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d) {
    mergePass();
    g_nRt = n > 8 ? 8 : n;
    for (UINT i = 0; i < 8; ++i) g_rtv[i] = i < g_nRt && r ? r[i] : nullptr;
    g_dsv = d;
    for (UINT i = 0; i < g_nRt; ++i) if (g_rtv[i]) { void* rr = nullptr; { Lk l; auto v = g_viewRes.find(g_rtv[i]); if (v != g_viewRes.end()) rr = v->second; } markGpu(rr); }
    if (d) { void* dr = nullptr; { Lk l; auto v = g_viewRes.find(d); if (v != g_viewRes.end()) dr = v->second; } markGpu(dr); }
    g_passOk = false;
    if (!d) ++g_whyNo[0];
    else {
        void* depRes = nullptr; TexInfo ti{};
        { Lk l; auto v = g_viewRes.find(d); if (v != g_viewRes.end()) depRes = v->second; auto t = g_tex.find(depRes); if (t != g_tex.end()) ti = t->second; }
        DXGI_FORMAT tf; int k; D3D11_DEPTH_STENCIL_VIEW_DESC dvd{}; d->GetDesc(&dvd);
        if (!ti.real[1]) ++g_whyNo[1];
        else if (ti.desc.SampleDesc.Count != 1 || !depthKinds(ti.desc.Format, &tf, &k)) ++g_whyNo[2];
        else if (dvd.Flags & D3D11_DSV_READ_ONLY_DEPTH) ++g_whyNo[3];
        else g_passOk = true;
    }
    g_passKey = reinterpret_cast<unsigned long long>(d) * 1000003ull ^ (g_nRt ? reinterpret_cast<unsigned long long>(g_rtv[0]) * 7919ull : 0ull) ^ g_nRt;
    g_passStat = &g_passStats[g_passKey];
    timingMark(g_passKey, g_nRt, g_rtv, d);
    ID3D11RenderTargetView* t[8] = {}; for (UINT i = 0; i < g_nRt; ++i) t[i] = static_cast<ID3D11RenderTargetView*>(mirrorOf(g_rtv[i]));
    gCtx[1]->OMSetRenderTargets(g_nRt, t, static_cast<ID3D11DepthStencilView*>(mirrorOf(d)));
}
void STDMETHODCALLTYPE hOmRt(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d) {
    if (!bypass(c)) {
        bool same = n == g_nRt && d == g_dsv;
        for (UINT i = 0; same && i < n; ++i) if ((r ? r[i] : nullptr) != g_rtv[i]) same = false;
        if (!same) applyOm(n, r, d);
    }
    CF(33, void, ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*)(c, n, r, d);
}
void markUavs(UINT n, ID3D11UnorderedAccessView* const* u) { for (UINT i = 0; u && i < n; ++i) if (u[i]) { void* rr = nullptr; { Lk l; auto v = g_viewRes.find(u[i]); if (v != g_viewRes.end()) rr = v->second; } markGpu(rr); } }
void STDMETHODCALLTYPE hCsUav(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11UnorderedAccessView* const* u, const UINT* init) { if (!bypass(c)) markUavs(n, u); CF(68, void, ID3D11DeviceContext*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*)(c, s, n, u, init); }
void STDMETHODCALLTYPE hGenMips(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v) { if (!bypass(c)) { void* rr = nullptr; { Lk l; auto it = g_srv.find(v); if (it != g_srv.end()) rr = it->second.res; } markGpu(rr); } CF(54, void, ID3D11DeviceContext*, ID3D11ShaderResourceView*)(c, v); }
void STDMETHODCALLTYPE hOmRtUav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d, UINT us, UINT nu, ID3D11UnorderedAccessView* const* u, const UINT* init) {
    if (!bypass(c) && nu != D3D11_KEEP_UNORDERED_ACCESS_VIEWS) markUavs(nu, u);
    if (!bypass(c) && n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) applyOm(n, r, d);
    CF(34, void, ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*)(c, n, r, d, us, nu, u, init);
}
void STDMETHODCALLTYPE hOmBlend(ID3D11DeviceContext* c, ID3D11BlendState* s, const FLOAT f[4], UINT m) { CF(35, void, ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT)(c, s, f, m); if (!bypass(c)) g_blendSt = s; if (!bypass(c)) gCtx[1]->OMSetBlendState(static_cast<ID3D11BlendState*>(mirrorOf(s)), f, m); }
void STDMETHODCALLTYPE hOmDss(ID3D11DeviceContext* c, ID3D11DepthStencilState* s, UINT r) { CF(36, void, ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT)(c, s, r); if (!bypass(c)) { g_dss = s; gCtx[1]->OMSetDepthStencilState(static_cast<ID3D11DepthStencilState*>(mirrorOf(s)), r); } }
void STDMETHODCALLTYPE hRsState(ID3D11DeviceContext* c, ID3D11RasterizerState* s) { CF(43, void, ID3D11DeviceContext*, ID3D11RasterizerState*)(c, s); if (!bypass(c)) gCtx[1]->RSSetState(static_cast<ID3D11RasterizerState*>(mirrorOf(s))); }
void STDMETHODCALLTYPE hRsVp(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v) { CF(44, void, ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*)(c, n, v); if (!bypass(c)) gCtx[1]->RSSetViewports(n, v); }
void STDMETHODCALLTYPE hRsSc(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* v) { CF(45, void, ID3D11DeviceContext*, UINT, const D3D11_RECT*)(c, n, v); if (!bypass(c)) gCtx[1]->RSSetScissorRects(n, v); }
void STDMETHODCALLTYPE hClearRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) { CF(50, void, ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT*)(c, v, col); if (bypass(c)) return; if (void* b = mirrorOf(v)) gCtx[1]->ClearRenderTargetView(static_cast<ID3D11RenderTargetView*>(b), col); }
void STDMETHODCALLTYPE hClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT f, FLOAT d, UINT8 s) { CF(53, void, ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8)(c, v, f, d, s); if (bypass(c)) return; if (void* b = mirrorOf(v)) gCtx[1]->ClearDepthStencilView(static_cast<ID3D11DepthStencilView*>(b), f, d, s); }
void STDMETHODCALLTYPE hClearState(ID3D11DeviceContext* c) {
    CF(110, void, ID3D11DeviceContext*)(c);
    if (bypass(c)) return;
    gCtx[1]->ClearState();
    for (auto& h : g_psSrvH) h = nullptr;
    g_psN = 0; ++g_srvVer; g_nRt = 0; g_dsv = nullptr; g_lastN[0] = g_lastN[1] = 0;
    for (auto& h : g_vsSrvH) h = nullptr;
    g_vsN = 0; ++g_vsVer; g_lastVsN[0] = g_lastVsN[1] = 0;
    for (auto& r : g_rtv) r = nullptr;
}

// updates and copies: every card that holds a real copy of the destination gets the call
void STDMETHODCALLTYPE hUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box, const void* data, UINT rp, UINT dp) {
    if (bypass(c)) { CF(48, void, ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT)(c, dst, sub, box, data, rp, dp); return; }
    TexInfo ti{}; bool isTex = false; { Lk l; auto t = g_tex.find(dst); if (t != g_tex.end()) { ti = t->second; isTex = true; } }
    if (!isTex) {
        CF(48, void, ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT)(c, dst, sub, box, data, rp, dp);
        if (void* b = mirrorOf(dst)) gCtx[1]->UpdateSubresource(static_cast<ID3D11Resource*>(b), sub, box, data, rp, dp);
        return;
    }
    if (ti.real[0]) reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT)>(ctxOrig(c, 48))(c, ti.real[0], sub, box, data, rp, dp);
    if (ti.real[1]) gCtx[1]->UpdateSubresource(ti.real[1], sub, box, data, rp, dp);
}
void mergePass();
void copyCommon(ID3D11DeviceContext* c, ID3D11Resource* d, UINT dsub, UINT dx, UINT dy, UINT dz, ID3D11Resource* s, UINT ssub, const D3D11_BOX* box, bool whole) {
    TexInfo dt{}, st{}; bool dT = false, sT = false;
    { Lk l; auto a = g_tex.find(d); if (a != g_tex.end()) { dt = a->second; dT = true; } auto b = g_tex.find(s); if (b != g_tex.end()) { st = b->second; sT = true; } }
    { bool w; { Lk l; w = g_gpu.count(s) != 0; } if (w) markGpu(d); }
    for (int X = 0; X < 2; ++X) {
        ID3D11Resource* dd = dT ? static_cast<ID3D11Resource*>(dt.real[X]) : (X == 0 ? d : static_cast<ID3D11Resource*>(mirrorOf(d)));
        ID3D11Resource* ss = sT ? static_cast<ID3D11Resource*>(st.real[X]) : (X == 0 ? s : static_cast<ID3D11Resource*>(mirrorOf(s)));
        if (!dd) continue;
        if (!ss) {   // the source is not on this card: a copy of the destination there becomes stale
            if (dT && dt.split && dt.home != X) { Lk l; auto a = g_tex.find(d); if (a != g_tex.end() && a->second.real[X]) { ID3D11Texture2D* old = a->second.real[X]; a->second.real[X] = nullptr; g_bytes[X] -= a->second.bytes; old->Release(); } }
            continue;
        }
        if (X == 0) { if (whole) reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)>(ctxOrig(c, 47))(c, dd, ss); else reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*)>(ctxOrig(c, 46))(c, dd, dsub, dx, dy, dz, ss, ssub, box); }
        else { if (whole) gCtx[1]->CopyResource(dd, ss); else gCtx[1]->CopySubresourceRegion(dd, dsub, dx, dy, dz, ss, ssub, box); }
    }
}
void* gBackbufferPtr() { return gBackbuffer; }
void STDMETHODCALLTYPE hCopyRes(ID3D11DeviceContext* c, ID3D11Resource* d, ID3D11Resource* s) {
    if (bypass(c)) { CF(47, void, ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)(c, d, s); return; }
    if (s == gBackbufferPtr()) mergePass();
    copyCommon(c, d, 0, 0, 0, 0, s, 0, nullptr, true);
}
void STDMETHODCALLTYPE hCopySub(ID3D11DeviceContext* c, ID3D11Resource* d, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource* s, UINT ss, const D3D11_BOX* box) {
    if (bypass(c)) { CF(46, void, ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*)(c, d, ds, x, y, z, s, ss, box); return; }
    if (s == gBackbufferPtr()) mergePass();
    copyCommon(c, d, ds, x, y, z, s, ss, box, false);
}

// dynamic resources: the program writes into a shadow copy; at Unmap both cards get the dirty part
struct Shadow { BYTE* mem = nullptr; size_t size = 0; bool watch = false; D3D11_MAP type = D3D11_MAP_WRITE_DISCARD; UINT pitch = 0; UINT rows = 0; bool open = false; };
std::unordered_map<void*, Shadow> g_shadow;
HRESULT STDMETHODCALLTYPE hMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* m) {
    auto passthrough = [&] { return CF(14, HRESULT, ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*)(c, r, sub, type, flags, m); };
    if (bypass(c) || sub != 0 || (type != D3D11_MAP_WRITE_DISCARD && type != D3D11_MAP_WRITE_NO_OVERWRITE) || !m) return passthrough();
    D3D11_BUFFER_DESC bd{}; D3D11_TEXTURE2D_DESC td{}; bool isBuf = false, isTex = false;
    { Lk l; auto b = g_buf.find(r); if (b != g_buf.end()) { bd = b->second; isBuf = true; } auto t = g_tex.find(r); if (t != g_tex.end()) { td = t->second.desc; isTex = true; } }
    if (!((isBuf && bd.Usage == D3D11_USAGE_DYNAMIC) || (isTex && td.Usage == D3D11_USAGE_DYNAMIC))) return passthrough();
    if (!mirrorOf(r)) return passthrough();
    Shadow& s = g_shadow[r];
    UINT pitch = 0, rows = 0; size_t size;
    if (isBuf) size = bd.ByteWidth;
    else {
        pitch = static_cast<UINT>(isBc(td.Format) ? ((td.Width + 3) / 4) * bitsPerPixel(td.Format) * 2 : (static_cast<uint64_t>(td.Width) * bitsPerPixel(td.Format) + 7) / 8);
        pitch = (pitch + 15) & ~15u; rows = isBc(td.Format) ? (td.Height + 3) / 4 : td.Height; size = static_cast<size_t>(pitch) * rows;
    }
    if (!s.mem || s.size != size) {
        if (s.mem) VirtualFree(s.mem, 0, MEM_RELEASE);
        s.size = size; s.watch = size > 65536;
        s.mem = static_cast<BYTE*>(VirtualAlloc(nullptr, size ? size : 1, MEM_COMMIT | MEM_RESERVE | (s.watch ? MEM_WRITE_WATCH : 0), PAGE_READWRITE));
        if (!s.mem) return passthrough();
        if (s.watch) { void* a[1]; ULONG_PTR n = 1; ULONG gr = 0; GetWriteWatch(WRITE_WATCH_FLAG_RESET, s.mem, 1, a, &n, &gr); }
    }
    s.type = type; s.pitch = pitch; s.rows = rows; s.open = true;
    m->pData = s.mem; m->RowPitch = pitch ? pitch : static_cast<UINT>(size); m->DepthPitch = static_cast<UINT>(size);
    return S_OK;
}
void writeBack(int card, ID3D11Resource* res, Shadow& s, const std::vector<std::pair<size_t, size_t>>& ranges) {
    D3D11_MAPPED_SUBRESOURCE m{};
    const HRESULT hr = card == 0 ? reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*)>(ctxOrig(A_CTX, 14))(A_CTX, res, 0, s.type, 0, &m)
                                    : gCtx[1]->Map(res, 0, s.type, 0, &m);
    if (FAILED(hr)) return;
    if (s.pitch == 0) { for (auto& r : ranges) std::memcpy(static_cast<BYTE*>(m.pData) + r.first, s.mem + r.first, r.second); }
    else { const UINT cp = s.pitch < m.RowPitch ? s.pitch : m.RowPitch; for (UINT y = 0; y < s.rows; ++y) std::memcpy(static_cast<BYTE*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, s.mem + static_cast<size_t>(y) * s.pitch, cp); }
    if (card == 0) reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT)>(ctxOrig(A_CTX, 15))(A_CTX, res, 0);
    else gCtx[1]->Unmap(res, 0);
}
void STDMETHODCALLTYPE hUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    auto it = bypass(c) ? g_shadow.end() : g_shadow.find(r);
    if (it == g_shadow.end() || !it->second.open || sub != 0) { CF(15, void, ID3D11DeviceContext*, ID3D11Resource*, UINT)(c, r, sub); return; }
    Shadow& s = it->second; s.open = false;
    std::vector<std::pair<size_t, size_t>> ranges;
    if (s.pitch == 0) {
        if (s.watch) {
            void* addr[512]; ULONG_PTR n = 512; ULONG gran = 0;
            size_t lo = ~size_t(0), hi = 0;
            while (true) {
                n = 512;
                if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, s.mem, s.size, addr, &n, &gran) != 0) { lo = 0; hi = s.size; break; }
                for (ULONG_PTR i = 0; i < n; ++i) { const size_t off = static_cast<BYTE*>(addr[i]) - s.mem; if (off < lo) lo = off; if (off + gran > hi) hi = off + gran; }
                if (n < 512) break;
            }
            if (hi > s.size) hi = s.size;
            if (lo < hi) ranges.push_back({lo, hi - lo});   // one covering range of the dirty pages
        } else ranges.push_back({0, s.size});
        if (ranges.empty()) return;
    }
    const double tm0 = nowMs();
    ID3D11Resource* b = static_cast<ID3D11Resource*>(mirrorOf(r));
    TexInfo ti{}; { Lk l; auto t = g_tex.find(r); if (t != g_tex.end()) ti = t->second; }
    ID3D11Resource* a = ti.real[0] ? static_cast<ID3D11Resource*>(ti.real[0]) : r;
    writeBack(0, a, s, ranges);
    if (b) writeBack(1, b, s, ranges);
    ++g_mapMirror; for (auto& rg : ranges) g_mapBytes += static_cast<long long>(rg.second);
    g_phMap += nowMs() - tm0;
}

// Copies a GPU-written resource of card A to card B (through system memory) so that card B can read it.
bool syncToB(void* res) {
    const double t0 = nowMs();
    TexInfo ti{}; bool isTex = false; D3D11_BUFFER_DESC bd{}; bool isBuf = false;
    { Lk l; auto t = g_tex.find(res); if (t != g_tex.end()) { ti = t->second; isTex = true; } auto b = g_buf.find(res); if (b != g_buf.end()) { bd = b->second; isBuf = true; } }
    auto mapA = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*)>(ctxOrig(A_CTX, 14));
    auto unmapA = reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT)>(ctxOrig(A_CTX, 15));
    auto copyA = reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)>(ctxOrig(A_CTX, 47));
    if (isTex) {
        if (!ti.real[0] || !ti.real[1] || ti.desc.SampleDesc.Count != 1 || (ti.desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) return false;
        D3D11_TEXTURE2D_DESC sd = ti.desc; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
        ID3D11Texture2D* stg = makeTex(0, sd, nullptr);
        if (!stg) return false;
        copyA(A_CTX, stg, ti.real[0]);
        const UINT n = mipCount(ti.desc) * (ti.desc.ArraySize ? ti.desc.ArraySize : 1);
        bool ok = true;
        for (UINT i = 0; i < n && ok; ++i) {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(mapA(A_CTX, stg, i, D3D11_MAP_READ, 0, &m))) { ok = false; break; }
            gCtx[1]->UpdateSubresource(ti.real[1], i, nullptr, m.pData, m.RowPitch, m.DepthPitch);
            unmapA(A_CTX, stg, i);
        }
        stg->Release();
        if (ok) { ++g_syncCount; g_syncBytes += static_cast<long long>(ti.bytes); g_syncMs += nowMs() - t0; }
        return ok;
    }
    if (isBuf) {
        ID3D11Buffer* b = static_cast<ID3D11Buffer*>(mirrorOf(res));
        if (!b || bd.Usage == D3D11_USAGE_DYNAMIC) return false;
        D3D11_BUFFER_DESC sd = bd; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0; sd.StructureByteStride = 0;
        ID3D11Buffer* stg = nullptr;
        if (FAILED(reinterpret_cast<CreateBufFn>(g_oDev[3])(gDev[0], &sd, nullptr, &stg)) || !stg) return false;
        copyA(A_CTX, stg, static_cast<ID3D11Resource*>(res));
        D3D11_MAPPED_SUBRESOURCE m{}; bool ok = SUCCEEDED(mapA(A_CTX, stg, 0, D3D11_MAP_READ, 0, &m));
        if (ok) { gCtx[1]->UpdateSubresource(b, 0, nullptr, m.pData, 0, 0); unmapA(A_CTX, stg, 0); }
        stg->Release();
        if (ok) { ++g_syncCount; g_syncBytes += bd.ByteWidth; g_syncMs += nowMs() - t0; }
        return ok;
    }
    return false;
}
long long g_rejected = 0;
// May card B read this resource? Not if card A's GPU writes it every frame; a resource written earlier is copied over once.
bool inputOk(void* res) {
    long long writes, synced, lastFrame; int syncs;
    { Lk l; auto it = g_gpu.find(res); if (it == g_gpu.end()) return true; writes = it->second.writes; synced = it->second.syncedWrites; lastFrame = it->second.lastWriteFrame; syncs = it->second.syncs; }
    if (synced == writes) return true;
    if (lastFrame >= g_present || syncs >= 3) { Lk l; ++g_blockCount[res]; return false; }   // written this frame, or changes again and again
    if (!syncToB(res)) { Lk l; ++g_blockCount[res]; return false; }
    { Lk l; auto it = g_gpu.find(res); if (it != g_gpu.end()) { it->second.syncedWrites = writes; ++it->second.syncs; } }
    return true;
}
// draws: choose the card, apply the pixel shader views to it
void bindPs(int x) {
    if (g_boundVer[x] == g_srvVer) return;
    const double t0 = nowMs();
    ID3D11ShaderResourceView* arr[128] = {};
    for (UINT i = 0; i < g_psN; ++i) if (g_psSrvH[i]) arr[i] = localSrv(g_psSrvH[i], x);
    const UINT nn = g_psN > g_lastN[x] ? g_psN : g_lastN[x];
    if (nn) {
        if (x == 0) reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)>(ctxOrig(A_CTX, 8))(A_CTX, 0, nn, arr);
        else gCtx[1]->PSSetShaderResources(0, nn, arr);
    }
    g_lastN[x] = g_psN; g_boundVer[x] = g_srvVer;
    g_phBind += nowMs() - t0;
}
int chooseCardImpl(UINT weight);
void bindVs(int x) {
    if (g_boundVsVer[x] == g_vsVer) return;
    ID3D11ShaderResourceView* arr[32] = {};
    for (UINT i = 0; i < g_vsN; ++i) if (g_vsSrvH[i]) arr[i] = localSrv(g_vsSrvH[i], x);
    const UINT nn = g_vsN > g_lastVsN[x] ? g_vsN : g_lastVsN[x];
    if (nn) {
        if (x == 0) reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)>(ctxOrig(A_CTX, 25))(A_CTX, 0, nn, arr);
        else gCtx[1]->VSSetShaderResources(0, nn, arr);
    }
    g_lastVsN[x] = g_vsN; g_boundVsVer[x] = g_vsVer;
}
int chooseCard(UINT weight) { const double t0 = nowMs(); const int r = chooseCardImpl(weight); g_phChoose += nowMs() - t0; return r; }
int chooseCardImpl(UINT weight) {
    uint64_t miss[2] = {0, 0}; bool any = false;
    { Lk l; for (UINT i = 0; i < g_psN; ++i) { if (!g_psSrvH[i]) continue; auto s = g_srv.find(g_psSrvH[i]); if (s == g_srv.end()) continue; auto t = g_tex.find(s->second.res); if (t == g_tex.end() || !t->second.split) continue; any = true; for (int x = 0; x < 2; ++x) if (!t->second.real[x]) miss[x] += t->second.bytes; } }
    bool big = g_dsv != nullptr;   // small passes (shadow maps, lookups, UI) are not worth the transfer: card A
    if (big) {
        void* res = nullptr; { Lk l; auto v = g_viewRes.find(g_nRt && g_rtv[0] ? static_cast<void*>(g_rtv[0]) : static_cast<void*>(g_dsv)); if (v != g_viewRes.end()) res = v->second; }
        D3D11_TEXTURE2D_DESC d{}; bool ok = false; { Lk l; auto t = g_tex.find(res); if (t != g_tex.end()) { d = t->second.desc; ok = true; } }
        big = ok && static_cast<uint64_t>(d.Width) * d.Height >= g_minPassPixels;
    }
    // can this draw be given to card B at all?
    bool eligible = big && g_passOk && g_dsv && mirrorOf(g_dsv);
    for (UINT i = 0; i < g_nRt && eligible; ++i) if (g_rtv[i] && !mirrorOf(g_rtv[i])) eligible = false;
    D3D11_COMPARISON_FUNC fn = D3D11_COMPARISON_LESS;
    if (eligible) {   // only opaque draws can be merged by depth: depth test + write on, no blending
        bool de = true, dw = true, bl = false;
        { Lk l; if (g_dss) { auto f = g_dssFunc.find(g_dss); if (f != g_dssFunc.end()) { fn = f->second.func; de = f->second.enable; dw = f->second.write; } } if (g_blendSt) { auto b = g_blendOn.find(g_blendSt); if (b != g_blendOn.end()) bl = b->second; } }
        if (!de || !dw || bl) eligible = false;
    }
    if (eligible) {   // every input must be something card B holds correctly
        std::vector<void*> ins;
        { Lk l;
          for (UINT i = 0; i < g_psN; ++i) { if (!g_psSrvH[i]) continue; auto sv = g_srv.find(g_psSrvH[i]); if (sv != g_srv.end()) ins.push_back(sv->second.res); }
          for (UINT i = 0; i < 32; ++i) { if (g_vsSrvH[i]) { auto sv = g_srv.find(g_vsSrvH[i]); if (sv != g_srv.end()) ins.push_back(sv->second.res); } if (g_vbH[i]) ins.push_back(g_vbH[i]); }
          if (g_ibH) ins.push_back(g_ibH); }
        for (void* r : ins) if (!inputOk(r)) { eligible = false; ++g_drawsGpuInput; break; }
    }
    int x = 0;
    if (eligible && g_passStat) {
        ++g_passStat->cur;
        // a pass pays for its merge only when it has many draws that card B could take
        if (g_passStat->prev >= g_minPassDraws) {
            if (any && miss[0] != miss[1]) x = miss[1] < miss[0] ? 1 : 0;
            else x = g_load[1] < g_load[0] ? 1 : 0;
        } else ++g_whyNo[4];
    }
    if (x == 1) g_passFunc = fn;
    g_load[x] += weight; ++g_drawsOn[x];
    if (x == 1) g_passB = true;
    bindPs(x); bindVs(x);
    return x;
}
void STDMETHODCALLTYPE hDrawIdx(ID3D11DeviceContext* c, UINT n, UINT s, INT b) { if (bypass(c)) { CF(12, void, ID3D11DeviceContext*, UINT, UINT, INT)(c, n, s, b); return; } if (chooseCard(n) == 1) gCtx[1]->DrawIndexed(n, s, b); else CF(12, void, ID3D11DeviceContext*, UINT, UINT, INT)(c, n, s, b); }
void STDMETHODCALLTYPE hDraw(ID3D11DeviceContext* c, UINT n, UINT s) { if (bypass(c)) { CF(13, void, ID3D11DeviceContext*, UINT, UINT)(c, n, s); return; } if (chooseCard(n) == 1) gCtx[1]->Draw(n, s); else CF(13, void, ID3D11DeviceContext*, UINT, UINT)(c, n, s); }
void STDMETHODCALLTYPE hDrawIdxInst(ID3D11DeviceContext* c, UINT a, UINT i, UINT s, INT b, UINT si) { if (bypass(c)) { CF(20, void, ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT)(c, a, i, s, b, si); return; } if (chooseCard(a * i) == 1) gCtx[1]->DrawIndexedInstanced(a, i, s, b, si); else CF(20, void, ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT)(c, a, i, s, b, si); }
void STDMETHODCALLTYPE hDrawInst(ID3D11DeviceContext* c, UINT a, UINT i, UINT s, UINT si) { if (bypass(c)) { CF(21, void, ID3D11DeviceContext*, UINT, UINT, UINT, UINT)(c, a, i, s, si); return; } if (chooseCard(a * i) == 1) gCtx[1]->DrawInstanced(a, i, s, si); else CF(21, void, ID3D11DeviceContext*, UINT, UINT, UINT, UINT)(c, a, i, s, si); }
// indirect / auto draws and compute: card A only (its pixel shader views must be current)
void STDMETHODCALLTYPE hDrawAuto(ID3D11DeviceContext* c) { if (!bypass(c)) { bindPs(0); bindVs(0); } CF(38, void, ID3D11DeviceContext*)(c); }
void STDMETHODCALLTYPE hDrawIdxInstInd(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) { if (!bypass(c)) { bindPs(0); bindVs(0); } CF(39, void, ID3D11DeviceContext*, ID3D11Buffer*, UINT)(c, b, o); }
void STDMETHODCALLTYPE hDrawInstInd(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) { if (!bypass(c)) { bindPs(0); bindVs(0); } CF(40, void, ID3D11DeviceContext*, ID3D11Buffer*, UINT)(c, b, o); }
void STDMETHODCALLTYPE hDispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) { ++g_dispatches; CF(41, void, ID3D11DeviceContext*, UINT, UINT, UINT)(c, x, y, z); }

// ---- swap chain ---------------------------------------------------------------------------------------------------------
std::unordered_map<void**, void*> g_scPresent, g_scPresent1, g_scResize, g_scQi;
void setupSwapchain(IDXGISwapChain* sc);
void setMain(IUnknown* devUnk, IDXGISwapChain* sc);
void refreshBackbuffer(IDXGISwapChain* sc) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) || !bb) return;
    bb->Release();   // the swap chain keeps it alive
    { Lk l; if (g_tex.count(bb)) { gBackbuffer = bb; return; } }
    D3D11_TEXTURE2D_DESC td{}; bb->GetDesc(&td);
    TexInfo ti{}; ti.desc = td; ti.bytes = texBytes(td); ti.real[0] = bb;
    D3D11_TEXTURE2D_DESC md = td; md.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; md.MiscFlags = 0; md.CPUAccessFlags = 0; md.Usage = D3D11_USAGE_DEFAULT; md.SampleDesc.Count = 1; md.SampleDesc.Quality = 0;
    ti.real[1] = makeTex(1, md, nullptr);
    { Lk l; g_tex[bb] = ti; }
    gBackbuffer = bb;
    logf("back buffer %p (%ux%u fmt %u) mirrored on card B: %s", static_cast<void*>(bb), td.Width, td.Height, td.Format, ti.real[1] ? "yes" : "NO");
}
void reportLine(const char* tag);
void frameEnd(IDXGISwapChain* sc) {
    ++g_present;
    timingFrameEnd();
    { static double last = 0; const double now = nowMs(); if (last > 0) { const double dt = now - last; if (dt > g_ftMax) g_ftMax = dt; if (dt > 40.0) ++g_ftSlow; if (dt > 100.0) ++g_ftHitch; } last = now; }
    refreshBackbuffer(sc);
    mergePass();
    g_load[0] = g_load[1] = 0;
    passStatsRoll();
    if (g_present % 120 == 0) readLiveConfig();
    if (g_present == 30 || g_present % 300 == 0) reportLine("present");
    if (g_timing && g_present % 1800 == 0) dumpTiming();
}
HRESULT STDMETHODCALLTYPE hPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    frameEnd(sc);
    void* o; { Lk l; o = g_scPresent[*reinterpret_cast<void***>(sc)]; }
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT)>(o)(sc, sync, flags);
}
HRESULT STDMETHODCALLTYPE hPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    frameEnd(sc);
    void* o; { Lk l; o = g_scPresent1[*reinterpret_cast<void***>(sc)]; }
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*)>(o)(sc, sync, flags, p);
}
HRESULT STDMETHODCALLTYPE hResize(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    void* o; { Lk l; o = g_scResize[*reinterpret_cast<void***>(sc)]; }
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT)>(o)(sc, n, w, h, f, fl);
    if (SUCCEEDED(hr)) { gBackbuffer = nullptr; refreshBackbuffer(sc); }
    return hr;
}
HRESULT STDMETHODCALLTYPE hScQi(IDXGISwapChain* sc, REFIID riid, void** out) {
    void* o; { Lk l; o = g_scQi[*reinterpret_cast<void***>(sc)]; }
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, REFIID, void**)>(o)(sc, riid, out);
    if (SUCCEEDED(hr) && out && *out && *out != static_cast<void*>(sc)) setupSwapchain(static_cast<IDXGISwapChain*>(*out));
    return hr;
}
void setupSwapchain(IDXGISwapChain* sc) {
    void** old = *reinterpret_cast<void***>(sc);
    if (old[8] == reinterpret_cast<void*>(&hPresent)) return;   // already one of ours
    void** nv = new void*[48];
    std::memcpy(nv, old, 48 * sizeof(void*));
    { Lk l; g_scPresent[nv] = old[8]; g_scPresent1[nv] = old[22]; g_scResize[nv] = old[13]; g_scQi[nv] = old[0]; }
    nv[8] = reinterpret_cast<void*>(&hPresent); nv[22] = reinterpret_cast<void*>(&hPresent1); nv[13] = reinterpret_cast<void*>(&hResize); nv[0] = reinterpret_cast<void*>(&hScQi);
    *reinterpret_cast<void***>(sc) = nv;
    refreshBackbuffer(sc);
}

std::unordered_map<void**, void*> g_facSc, g_facScHwnd;
bool isOurDevice(IUnknown* dev) {
    IUnknown *a = nullptr, *b = nullptr; bool same = false;
    if (dev && gDev[0] && SUCCEEDED(dev->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&a))) && SUCCEEDED(gDev[0]->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&b)))) same = a == b;
    if (a) a->Release();
    if (b) b->Release();
    return same;
}
HRESULT STDMETHODCALLTYPE hFacCreateSc(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    void* o; { Lk l; o = g_facSc[*reinterpret_cast<void***>(f)]; }
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**)>(o)(f, dev, d, out);
    if (SUCCEEDED(hr) && out && *out) { setMain(dev, nullptr); if (isOurDevice(dev)) setupSwapchain(*out); }
    return hr;
}
HRESULT STDMETHODCALLTYPE hFacCreateScHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hw, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* ro, IDXGISwapChain1** out) {
    void* o; { Lk l; o = g_facScHwnd[*reinterpret_cast<void***>(f)]; }
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**)>(o)(f, dev, hw, d, fd, ro, out);
    if (SUCCEEDED(hr) && out && *out) { setMain(dev, nullptr); if (isOurDevice(dev)) setupSwapchain(*out); }
    return hr;
}

void reportLine(const char* tag) {
    DXGI_QUERY_VIDEO_MEMORY_INFO a{}, b{};
    if (gAd[0]) gAd[0]->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &a);
    if (gAd[1]) gAd[1]->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &b);
    long long split = 0, splitBytes = 0; { Lk l; for (auto& kv : g_tex) if (kv.second.split) { ++split; splitBytes += static_cast<long long>(kv.second.bytes); } }
    logf("%s: frame time: worst %.0f ms, frames over 40 ms: %lld, over 100 ms: %lld", tag, g_ftMax, g_ftSlow, g_ftHitch); g_ftMax = 0; g_ftSlow = g_ftHitch = 0;
    logf("%s: biggest pass had %lld B-eligible draws last frame (max ever %lld), threshold %lld | per frame so far: merge %.2f ms, texture duplicates %.2f ms (total), resource copies %.2f ms (total), dynamic map copies %.2f ms, draw routing %.2f ms (incl. copies), view binding %.2f ms",
         tag, g_maxElig, g_maxEligAny, g_minPassDraws, g_present ? g_phMerge / static_cast<double>(g_present) : 0.0, g_phDup, g_syncMs, g_present ? g_phMap / static_cast<double>(g_present) : 0.0, g_present ? g_phChoose / static_cast<double>(g_present) : 0.0, g_present ? g_phBind / static_cast<double>(g_present) : 0.0);
    logf("%s: usage A %.0f / B %.0f MB (budget %.0f / %.0f) | tracked A %.0f B %.0f MB, %lld split textures %.0f MB, %lld duplicates %.0f MB | draws A %lld B %lld | passes merged %lld skipped %lld | draws kept on A for GPU-written inputs %lld | %lld resources copied to B (%.0f MB, %.0f ms) | not given to card B (no depth %lld, depth not mirrored %lld, MSAA/format %lld, read-only %lld) | dynamic maps mirrored %lld (%.1f MB) | unmirrored %lld UAV %lld dispatch %lld deferred ctx %lld",
         tag, a.CurrentUsage / 1048576.0, b.CurrentUsage / 1048576.0, a.Budget / 1048576.0, b.Budget / 1048576.0, g_bytes[0] / 1048576.0, g_bytes[1] / 1048576.0, split, splitBytes / 1048576.0, g_dupCount, g_dupBytes / 1048576.0,
         g_drawsOn[0], g_drawsOn[1], g_merged, g_mergeSkip, g_drawsGpuInput, g_syncCount, g_syncBytes / 1048576.0, g_syncMs, g_whyNo[0], g_whyNo[1], g_whyNo[2], g_whyNo[3], g_mapMirror, g_mapBytes / 1048576.0, g_unmirrored, g_uavCreates, g_dispatches, g_defCtx);
}

// ---- installation -----------------------------------------------------------------------------------------------------
void installFactory() {
    IDXGIFactory1* fac = nullptr; CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac));
    if (!fac) return;
    void** vt = *reinterpret_cast<void***>(fac);
    void* o = nullptr;
    if (patchSlot(&vt[10], reinterpret_cast<void*>(&hFacCreateSc), &o)) { Lk l; g_facSc[vt] = o; }
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(fac->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2))) && f2) {
        void** v2 = *reinterpret_cast<void***>(f2);
        if (v2 != vt) { void* o1 = nullptr; if (patchSlot(&v2[10], reinterpret_cast<void*>(&hFacCreateSc), &o1)) { Lk l; g_facSc[v2] = o1; } }
        void* o2 = nullptr; if (patchSlot(&v2[15], reinterpret_cast<void*>(&hFacCreateScHwnd), &o2)) { Lk l; g_facScHwnd[v2] = o2; }
        f2->Release();
    }
    fac->Release();
}
void installCtx(ID3D11DeviceContext* ctx);
void setMain(IUnknown* devUnk, IDXGISwapChain* sc);
HRESULT STDMETHODCALLTYPE hCtxQI(ID3D11DeviceContext* c, REFIID riid, void** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, REFIID, void**)>(ctxOrig(c, 0))(c, riid, out);
    if (SUCCEEDED(hr) && out && *out && *out != static_cast<void*>(c)) installCtx(static_cast<ID3D11DeviceContext*>(*out));
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateDeferred(ID3D11Device* d, UINT f, ID3D11DeviceContext** out) { if (d == gDev[0]) ++g_defCtx; return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, ID3D11DeviceContext**)>(g_oDev[27])(d, f, out); }
void installCtx(ID3D11DeviceContext* ctx) {
    void** old = *reinterpret_cast<void***>(ctx);
    { Lk l; if (g_vt.count(old)) return; }   // already one of ours
    struct S { int i; void* h; };
    const S cs[] = {{0, (void*)&hCtxQI}, {7, (void*)&hVsCb}, {8, (void*)&hPsSrv}, {9, (void*)&hPsSet}, {10, (void*)&hPsSmp}, {11, (void*)&hVsSet}, {12, (void*)&hDrawIdx}, {13, (void*)&hDraw}, {14, (void*)&hMap}, {15, (void*)&hUnmap}, {16, (void*)&hPsCb},
                    {17, (void*)&hIaLayout}, {18, (void*)&hIaVb}, {19, (void*)&hIaIb}, {20, (void*)&hDrawIdxInst}, {21, (void*)&hDrawInst}, {24, (void*)&hIaTopo}, {25, (void*)&hVsSrv}, {26, (void*)&hVsSmp}, {33, (void*)&hOmRt}, {34, (void*)&hOmRtUav},
                    {35, (void*)&hOmBlend}, {36, (void*)&hOmDss}, {38, (void*)&hDrawAuto}, {39, (void*)&hDrawIdxInstInd}, {40, (void*)&hDrawInstInd}, {41, (void*)&hDispatch}, {43, (void*)&hRsState}, {44, (void*)&hRsVp}, {45, (void*)&hRsSc},
                    {54, (void*)&hGenMips}, {68, (void*)&hCsUav}, {46, (void*)&hCopySub}, {47, (void*)&hCopyRes}, {48, (void*)&hUpdate}, {50, (void*)&hClearRtv}, {53, (void*)&hClearDsv}, {110, (void*)&hClearState}};
    void** nv = new void*[200];
    std::memcpy(nv, old, 200 * sizeof(void*));
    { Lk l; VtOrig& vo = g_vt[nv]; for (int i = 0; i < 200; ++i) vo.f[i] = old[i]; }
    for (const S& s : cs) nv[s.i] = s.h;
    *reinterpret_cast<void***>(ctx) = nv;
}

using CreateDevFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using CreateSwFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
CreateDevFn g_oCreateDev = nullptr; CreateSwFn g_oCreateSw = nullptr;

void prepare(ID3D11Device* dev, ID3D11DeviceContext* ctx) {   // hooks that stay inert until the layer is activated
    static bool patched = false;
    if (!patched) {
        patched = true;
        void** dv = *reinterpret_cast<void***>(dev);
        struct S { int i; void* h; };
        const S ds[] = {{3, (void*)&hCreateBuffer}, {4, (void*)&hCreateTex1D}, {5, (void*)&hCreateTex2D}, {6, (void*)&hCreateTex3D}, {7, (void*)&hCreateSrv}, {8, (void*)&hCreateUav}, {9, (void*)&hCreateRtv}, {10, (void*)&hCreateDsv},
                        {11, (void*)&hCreateLayout}, {12, (void*)&hCreateVs}, {15, (void*)&hCreatePs}, {16, (void*)&hCreateHs}, {17, (void*)&hCreateDs}, {18, (void*)&hCreateCs}, {20, (void*)&hCreateBlend}, {21, (void*)&hCreateDss},
                        {22, (void*)&hCreateRaster}, {23, (void*)&hCreateSampler}, {27, (void*)&hCreateDeferred}};
        for (const S& s : ds) patchSlot(&dv[s.i], s.h, &g_oDev[s.i]);
    }
    static bool fac = false; if (!fac) { fac = true; installFactory(); }
    if (ctx) installCtx(ctx);
}
// The device that creates the swap chain becomes the main one: its context drives the layer from now on.
void setMain(IUnknown* devUnk, IDXGISwapChain* sc) {
    ID3D11Device* d = nullptr;
    if (!devUnk || FAILED(devUnk->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d))) || !d) return;
    d->Release();
    if (gDev[0]) { if (gDev[0] == d && sc) setupSwapchain(sc); return; }
    ID3D11Device* tw = twinOf(d);
    if (!tw) { logf("no second hardware adapter for device %p: layer inactive", static_cast<void*>(d)); return; }
    ID3D11DeviceContext* ctx = nullptr; d->GetImmediateContext(&ctx);
    if (!ctx) return;
    ctx->Release();
    gDev[0] = d; gCtx[0] = ctx; gDev[1] = tw; { Lk l; gCtx[1] = g_twinCtx[tw]; }
    IDXGIDevice* dd = nullptr; IDXGIAdapter* adA = nullptr;
    if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dd))) && dd) { dd->GetAdapter(&adA); dd->Release(); if (adA) { adA->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&gAd[0])); adA->Release(); } }
    IDXGIDevice* dd1 = nullptr; IDXGIAdapter* adB = nullptr;
    if (SUCCEEDED(tw->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dd1))) && dd1) { dd1->GetAdapter(&adB); dd1->Release(); if (adB) { adB->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&gAd[1])); adB->Release(); } }
    char e[32];
    if (GetEnvironmentVariableA("CFR_DX11_MIN_SPLIT_MB", e, sizeof(e))) g_minSplitBytes = static_cast<uint64_t>(std::atof(e) * 1048576.0);
    if (GetEnvironmentVariableA("CFR_DX11_PASSTHRU", e, sizeof(e)) && e[0] == '1') g_passthru = true;
    if (GetEnvironmentVariableA("CFR_DX11_TIMING", e, sizeof(e)) && e[0] == '1') g_timing = true;
    if (GetEnvironmentVariableA("CFR_DX11_MIN_PASS_DRAWS", e, sizeof(e))) g_minPassDraws = std::atoll(e);
    if (GetEnvironmentVariableA("CFR_DX11_MIN_PASS_PIXELS", e, sizeof(e))) g_minPassPixels = static_cast<uint64_t>(std::atoll(e));
    installCtx(ctx);
    { Lk l; g_vt[*reinterpret_cast<void***>(ctx)].main = true; }
    if (sc) setupSwapchain(sc);
    logf("layer active: main program device %p, twin %p (min split %.1f MB, min pass %llu pixels)", static_cast<void*>(d), static_cast<void*>(tw), g_minSplitBytes / 1048576.0, static_cast<unsigned long long>(g_minPassPixels));
}

HRESULT WINAPI hCreateDeviceSw(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE m, UINT f, const D3D_FEATURE_LEVEL* fl, UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc, ID3D11Device** dev, D3D_FEATURE_LEVEL* ofl, ID3D11DeviceContext** ctx) {
    ID3D11Device* ld = nullptr; ID3D11DeviceContext* lc = nullptr;
    HRESULT hr = g_oCreateSw(a, t, m, f, fl, nfl, sdk, sd, sc, dev ? dev : &ld, ofl, ctx ? ctx : &lc);
    logf("program called D3D11CreateDeviceAndSwapChain: hr 0x%08lx", static_cast<unsigned long>(hr));
    ID3D11Device* d = dev ? *dev : ld; ID3D11DeviceContext* c = ctx ? *ctx : lc;
    if (SUCCEEDED(hr) && d && c) { prepare(d, c); setMain(d, sc ? *sc : nullptr); }
    return hr;
}
HRESULT WINAPI hCreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE m, UINT f, const D3D_FEATURE_LEVEL* fl, UINT nfl, UINT sdk, ID3D11Device** dev, D3D_FEATURE_LEVEL* ofl, ID3D11DeviceContext** ctx) {
    ID3D11Device* ld = nullptr; ID3D11DeviceContext* lc = nullptr;
    HRESULT hr = g_oCreateDev(a, t, m, f, fl, nfl, sdk, dev ? dev : &ld, ofl, ctx ? ctx : &lc);
    logf("program called D3D11CreateDevice: hr 0x%08lx", static_cast<unsigned long>(hr));
    ID3D11Device* d = dev ? *dev : ld; ID3D11DeviceContext* c = ctx ? *ctx : lc;
    if (SUCCEEDED(hr) && d && c) prepare(d, c);
    return hr;
}

bool patchImport(HMODULE mod, const char* dllName, const char* funcName, void* hook, void** orig) {
    auto base = reinterpret_cast<BYTE*>(mod);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), dllName) != 0) continue;
        auto oft = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto ft = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; ++oft, ++ft) {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            auto ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + oft->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), funcName) != 0) continue;
            return patchSlot(reinterpret_cast<void**>(&ft->u1.Function), hook, orig);
        }
    }
    return false;
}

// Unity does not import Direct3D 11: it loads d3d11.dll at run time and asks GetProcAddress for the entry points
FARPROC(WINAPI* g_oGetProc)(HMODULE, LPCSTR) = nullptr;
FARPROC WINAPI hGetProcAddress(HMODULE m, LPCSTR name) {
    FARPROC r = g_oGetProc(m, name);
    if (r && reinterpret_cast<uintptr_t>(name) > 0xFFFF) {
        if (!std::strcmp(name, "D3D11CreateDevice") && r != reinterpret_cast<FARPROC>(&hCreateDevice)) { g_oCreateDev = reinterpret_cast<decltype(g_oCreateDev)>(r); logf("GetProcAddress(D3D11CreateDevice) redirected"); return reinterpret_cast<FARPROC>(&hCreateDevice); }
        if (!std::strcmp(name, "D3D11CreateDeviceAndSwapChain") && r != reinterpret_cast<FARPROC>(&hCreateDeviceSw)) { g_oCreateSw = reinterpret_cast<decltype(g_oCreateSw)>(r); logf("GetProcAddress(D3D11CreateDeviceAndSwapChain) redirected"); return reinterpret_cast<FARPROC>(&hCreateDeviceSw); }
    }
    return r;
}
DWORD WINAPI unityThread(LPVOID) {
    for (int i = 0; i < 6000; ++i) {
        HMODULE u = GetModuleHandleW(L"UnityPlayer.dll");
        if (u) {
            logf("UnityPlayer.dll found");
            for (int t = 0; t < 50; ++t) {
                Sleep(100);   // let the loader finish binding the imports of UnityPlayer.dll first
                void* o = nullptr;
                if (patchImport(u, "KERNEL32.dll", "GetProcAddress", reinterpret_cast<void*>(&hGetProcAddress), &o) && o) { g_oGetProc = reinterpret_cast<decltype(g_oGetProc)>(o); logf("UnityPlayer.dll: GetProcAddress import redirected"); return 0; }
            }
            logf("UnityPlayer.dll: GetProcAddress import not found");
            return 0;
        }
        Sleep(5);
    }
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_cs);
        wchar_t base[MAX_PATH]{};
        GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        std::wstring dir = std::wstring(base) + L"\\CrossFireReborn";
        CreateDirectoryW(dir.c_str(), nullptr);
        g_log = _wfopen((dir + L"\\dx11_mgpu.log").c_str(), L"w");
        g_cfgPath = dir + L"\\dx11_min_pass_draws.txt";
        HMODULE exe = GetModuleHandleW(nullptr);
        const bool ok1 = patchImport(exe, "d3d11.dll", "D3D11CreateDeviceAndSwapChain", reinterpret_cast<void*>(&hCreateDeviceSw), reinterpret_cast<void**>(&g_oCreateSw));
        const bool ok2 = patchImport(exe, "d3d11.dll", "D3D11CreateDevice", reinterpret_cast<void*>(&hCreateDevice), reinterpret_cast<void**>(&g_oCreateDev));
        if (HANDLE ut = CreateThread(nullptr, 0, unityThread, nullptr, 0, nullptr)) CloseHandle(ut);
        logf("layer loaded; imports redirected: D3D11CreateDeviceAndSwapChain %s, D3D11CreateDevice %s", ok1 ? "yes" : "no", ok2 ? "yes" : "no");
    } else if (reason == DLL_PROCESS_DETACH && gDev[1]) {
        reportLine("exit");
        dumpTiming();
        logf("summary: %lld frames; per frame: merge %.2f ms (%lld merged passes), duplicating textures %.0f ms total, binding views %.2f ms", g_present, g_present ? g_phMerge / static_cast<double>(g_present) : 0.0, g_merged, g_phDup, g_present ? g_phBind / static_cast<double>(g_present) : 0.0);
    }
    return TRUE;
}
