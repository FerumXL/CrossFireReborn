// CrossFire Reborn: Direct3D 11 layer for two cards (CrossFire OFF: every card is its own D3D11 device).
// Loaded into our own test program with CrossFireLayerRun. The program keeps using ONE device (card A). The layer
//   * creates a second device (card B) and mirrors the program's objects on it;
//   * gives every big static texture to ONE card (alternating by bytes); the other card only gets a tiny stand-in, so the
//     texture memory is added up instead of being copied: the program receives a stand-in on card A for textures that live on B;
//   * routes each draw to the card that owns the textures it samples; state setting calls go to both cards;
//   * at Present, card B's colour and depth are moved to card A (through system memory) and merged by depth into the back buffer.
// Prototype for the scene tests/dx11_scene.cpp (explicit bindings, no deferred contexts, no mapped dynamic buffers).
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
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace {

FILE* g_log = nullptr;
CRITICAL_SECTION g_cs;
void logf(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    std::fprintf(g_log, "[%02u:%02u:%02u.%03u] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); std::vfprintf(g_log, fmt, ap); va_end(ap);
    std::fputc('\n', g_log); std::fflush(g_log);
}

// ---- state ------------------------------------------------------------------------------------------------------------
ID3D11Device *gA = nullptr, *gB = nullptr;
ID3D11DeviceContext *gCA = nullptr, *gCB = nullptr;
IDXGISwapChain* gSc = nullptr;
IDXGIAdapter3 *gAdA = nullptr, *gAdB = nullptr;
std::unordered_map<void*, void*> g_pair;        // A object -> B object (resources, views, shaders, states, layouts)
std::unordered_map<void*, int> g_owner;         // A-side texture pointer -> 1 if the real texture lives on B (A holds a stand-in)
std::unordered_map<void*, void*> g_viewRes;     // A view -> A resource
std::unordered_map<void*, uint64_t> g_resBytes;
uint64_t g_bytesA = 0, g_bytesB = 0, g_standIn = 0, g_texOnB = 0, g_texOnA = 0, g_texBoth = 0;
long long g_drawsA = 0, g_drawsB = 0, g_present = 0, g_unmirrored = 0, g_mapCalls = 0;
double g_compMs = 0, g_phB = 0, g_phWait = 0, g_phUp = 0, g_phDraw = 0;
void* gBackbuffer = nullptr;
void* gDepthRes = nullptr;                      // A depth texture bound together with the back buffer
void* gBackRtv = nullptr;

void* B(void* a) { if (!a) return nullptr; auto it = g_pair.find(a); return it == g_pair.end() ? nullptr : it->second; }

// ---- originals --------------------------------------------------------------------------------------------------------
void* g_oDev[48] = {};
void* g_oSc[40] = {};
struct VtOrig { void* f[200]; };
std::unordered_map<void**, VtOrig> g_vt;
void* ctxOrig(void* c, int i) { return g_vt[*reinterpret_cast<void***>(c)].f[i]; }
#define CF(i, ret, ...) reinterpret_cast<ret(STDMETHODCALLTYPE*)(__VA_ARGS__)>(ctxOrig(c, i))
#define DF(i, ret, ...) reinterpret_cast<ret(STDMETHODCALLTYPE*)(__VA_ARGS__)>(g_oDev[i])

bool patchSlot(void** slot, void* hook, void** orig) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *orig = *slot; *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

uint32_t bits(uint32_t f) {
    switch (f) {
        case 2: case 3: case 4: case 1: return 128;
        case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17: case 18: case 19: case 20: case 21: return 64;
        case 28: case 29: case 30: case 31: case 24: case 25: case 26: case 27: case 87: case 88: case 91: case 41: case 40: case 34: case 35: case 37: case 38: case 39: return 32;
        case 71: case 72: case 79: case 80: return 4;
        case 74: case 75: case 77: case 78: case 82: case 83: case 98: case 99: case 95: case 96: return 8;
        case 61: case 62: return 8;
        case 54: case 55: case 56: return 16;
        default: return 32;
    }
}
uint64_t texBytes(const D3D11_TEXTURE2D_DESC& d) {
    UINT mips = d.MipLevels;
    if (!mips) { UINT m = d.Width > d.Height ? d.Width : d.Height; mips = 1; while (m > 1) { m >>= 1; ++mips; } }
    uint64_t sum = 0;
    for (UINT m = 0; m < mips; ++m) { uint64_t w = d.Width >> m, h = d.Height >> m; if (!w) w = 1; if (!h) h = 1; sum += w * h * bits(d.Format) / 8; }
    return sum * (d.ArraySize ? d.ArraySize : 1);
}

// ---- device hooks -----------------------------------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE hCreateBuffer(ID3D11Device* d, const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
    HRESULT hr = DF(3, HRESULT, ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**)(d, desc, init, out);
    if (d != gA || FAILED(hr) || !out || !*out) return hr;
    ID3D11Buffer* b = nullptr;
    if (SUCCEEDED(DF(3, HRESULT, ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**)(gB, desc, init, &b)) && b) { g_pair[*out] = b; g_bytesA += desc->ByteWidth; g_bytesB += desc->ByteWidth; }
    else ++g_unmirrored;
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateTex2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
    Fn real = reinterpret_cast<Fn>(g_oDev[5]);
    if (d != gA || !desc || !out) return real(d, desc, init, out);
    const uint64_t bytes = texBytes(*desc);
    const bool bigStatic = init && desc->Usage == D3D11_USAGE_IMMUTABLE && desc->BindFlags == D3D11_BIND_SHADER_RESOURCE && bytes >= (1u << 20) && desc->SampleDesc.Count == 1;
    if (bigStatic) {
        // one card gets the real texture, the other a stand-in of 4x4 texels without data
        static const int mode = [] { char e[8]; return GetEnvironmentVariableA("CFR_DX11_PLACE", e, sizeof(e)) ? e[0] : 0; }();   // 0 = alternate, A = all on card A, B = all on card B
        const bool onB = mode == 'B' ? true : mode == 'A' ? false : g_bytesB < g_bytesA;
        D3D11_TEXTURE2D_DESC sd = *desc;
        sd.Width = 4; sd.Height = 4; sd.MipLevels = 1; sd.Usage = D3D11_USAGE_DEFAULT;
        ID3D11Texture2D *realTex = nullptr, *stand = nullptr;
        ID3D11Device* realDev = onB ? gB : gA; ID3D11Device* standDev = onB ? gA : gB;
        HRESULT hr = real(realDev, desc, init, &realTex);
        if (FAILED(hr)) { logf("big texture failed on %s: 0x%08lx", onB ? "B" : "A", static_cast<unsigned long>(hr)); return real(d, desc, init, out); }
        if (FAILED(real(standDev, &sd, nullptr, &stand)) || !stand) { realTex->Release(); return real(d, desc, init, out); }
        if (onB) { *out = stand; g_pair[stand] = realTex; g_owner[stand] = 1; g_bytesB += bytes; g_texOnB += bytes; }
        else { *out = realTex; g_pair[realTex] = stand; g_bytesA += bytes; g_texOnA += bytes; }
        g_standIn += 64 * (desc->ArraySize ? desc->ArraySize : 1);
        return S_OK;
    }
    HRESULT hr = real(d, desc, init, out);
    if (FAILED(hr) || !*out) return hr;
    ID3D11Texture2D* t = nullptr;
    if (SUCCEEDED(real(gB, desc, init, &t)) && t) { g_pair[*out] = t; g_bytesA += bytes; g_bytesB += bytes; g_texBoth += bytes; }
    else ++g_unmirrored;
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateSrv(ID3D11Device* d, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ID3D11ShaderResourceView** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
    Fn real = reinterpret_cast<Fn>(g_oDev[7]);
    HRESULT hr = real(d, r, desc, out);
    if (d != gA) return hr;
    if (FAILED(hr) && desc) hr = real(d, r, nullptr, out);   // stand-ins have fewer mip levels than the program's view asks for
    if (FAILED(hr) || !out || !*out) return hr;
    g_viewRes[*out] = r;
    if (void* rb = B(r)) {
        ID3D11ShaderResourceView* v = nullptr;
        HRESULT h2 = real(gB, static_cast<ID3D11Resource*>(rb), desc, &v);
        if (FAILED(h2) && desc) h2 = real(gB, static_cast<ID3D11Resource*>(rb), nullptr, &v);
        if (SUCCEEDED(h2) && v) g_pair[*out] = v; else ++g_unmirrored;
    } else ++g_unmirrored;
    return hr;
}
void ensureBackbufferMirror(ID3D11Resource* r) {
    if (B(r)) return;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t) return;
    D3D11_TEXTURE2D_DESC td{}; t->GetDesc(&td); t->Release();
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; td.MiscFlags = 0; td.CPUAccessFlags = 0; td.Usage = D3D11_USAGE_DEFAULT;
    ID3D11Texture2D* m = nullptr;
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
    if (SUCCEEDED(reinterpret_cast<Fn>(g_oDev[5])(gB, &td, nullptr, &m)) && m) { g_pair[r] = m; gBackbuffer = r; logf("back buffer %p mirrored on card B (%ux%u fmt %u)", static_cast<void*>(r), td.Width, td.Height, td.Format); }
}
HRESULT STDMETHODCALLTYPE hCreateRtv(ID3D11Device* d, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* desc, ID3D11RenderTargetView** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
    Fn real = reinterpret_cast<Fn>(g_oDev[9]);
    HRESULT hr = real(d, r, desc, out);
    if (d != gA || FAILED(hr) || !out || !*out) return hr;
    ensureBackbufferMirror(r);
    g_viewRes[*out] = r;
    if (void* rb = B(r)) { ID3D11RenderTargetView* v = nullptr; if (SUCCEEDED(real(gB, static_cast<ID3D11Resource*>(rb), desc, &v)) && v) g_pair[*out] = v; }
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateDsv(ID3D11Device* d, ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**);
    Fn real = reinterpret_cast<Fn>(g_oDev[10]);
    HRESULT hr = real(d, r, desc, out);
    if (d != gA || FAILED(hr) || !out || !*out) return hr;
    g_viewRes[*out] = r;
    if (void* rb = B(r)) { ID3D11DepthStencilView* v = nullptr; if (SUCCEEDED(real(gB, static_cast<ID3D11Resource*>(rb), desc, &v)) && v) g_pair[*out] = v; }
    return hr;
}
// objects without data dependencies on resources: create the same on card B
#define MIRROR_CREATE(NAME, IDX, DESCT, OUTT)                                                                                           \
    HRESULT STDMETHODCALLTYPE NAME(ID3D11Device* d, const DESCT* desc, OUTT** out) {                                                     \
        using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const DESCT*, OUTT**);                                                       \
        Fn real = reinterpret_cast<Fn>(g_oDev[IDX]);                                                                                       \
        HRESULT hr = real(d, desc, out);                                                                                                   \
        if (d != gA || FAILED(hr) || !out || !*out) return hr;                                                                             \
        OUTT* o = nullptr; if (SUCCEEDED(real(gB, desc, &o)) && o) g_pair[*out] = o; else ++g_unmirrored;                                  \
        return hr;                                                                                                                         \
    }
MIRROR_CREATE(hCreateSampler, 23, D3D11_SAMPLER_DESC, ID3D11SamplerState)
MIRROR_CREATE(hCreateRaster, 22, D3D11_RASTERIZER_DESC, ID3D11RasterizerState)
MIRROR_CREATE(hCreateDss, 21, D3D11_DEPTH_STENCIL_DESC, ID3D11DepthStencilState)
MIRROR_CREATE(hCreateBlend, 20, D3D11_BLEND_DESC, ID3D11BlendState)
HRESULT STDMETHODCALLTYPE hCreateLayout(ID3D11Device* d, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* code, SIZE_T len, ID3D11InputLayout** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**);
    Fn real = reinterpret_cast<Fn>(g_oDev[11]);
    HRESULT hr = real(d, e, n, code, len, out);
    if (d != gA || FAILED(hr) || !out || !*out) return hr;
    ID3D11InputLayout* o = nullptr; if (SUCCEEDED(real(gB, e, n, code, len, &o)) && o) g_pair[*out] = o; else ++g_unmirrored;
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateVs(ID3D11Device* d, const void* code, SIZE_T len, ID3D11ClassLinkage* cl, ID3D11VertexShader** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
    Fn real = reinterpret_cast<Fn>(g_oDev[12]);
    HRESULT hr = real(d, code, len, cl, out);
    if (d != gA || FAILED(hr) || !out || !*out) return hr;
    ID3D11VertexShader* o = nullptr; if (SUCCEEDED(real(gB, code, len, nullptr, &o)) && o) g_pair[*out] = o; else ++g_unmirrored;
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreatePs(ID3D11Device* d, const void* code, SIZE_T len, ID3D11ClassLinkage* cl, ID3D11PixelShader** out) {
    using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
    Fn real = reinterpret_cast<Fn>(g_oDev[15]);
    HRESULT hr = real(d, code, len, cl, out);
    if (d != gA || FAILED(hr) || !out || !*out) return hr;
    ID3D11PixelShader* o = nullptr; if (SUCCEEDED(real(gB, code, len, nullptr, &o)) && o) g_pair[*out] = o; else ++g_unmirrored;
    return hr;
}

// ---- context hooks: everything goes to card A as the program wrote it, state also to card B --------------------------
void* g_psSrv[128] = {};   // A views currently bound to the pixel shader (to find the draw's owner)
bool drawOnB() {
    for (int i = 0; i < 128; ++i) {
        if (!g_psSrv[i]) continue;
        auto vr = g_viewRes.find(g_psSrv[i]);
        if (vr == g_viewRes.end()) continue;
        auto o = g_owner.find(vr->second);
        if (o != g_owner.end() && o->second == 1) return true;
    }
    return false;
}
template <typename T> void translate(UINT n, T* const* in, T** out) { for (UINT i = 0; i < n; ++i) out[i] = in && in[i] ? static_cast<T*>(B(in[i])) : nullptr; }

void STDMETHODCALLTYPE hVsCb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) { CF(7, void, ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*)(c, s, n, b); ID3D11Buffer* t[16] = {}; if (n <= 16) { translate(n, b, t); gCB->VSSetConstantBuffers(s, n, t); } }
void STDMETHODCALLTYPE hPsCb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) { CF(16, void, ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*)(c, s, n, b); ID3D11Buffer* t[16] = {}; if (n <= 16) { translate(n, b, t); gCB->PSSetConstantBuffers(s, n, t); } }
void STDMETHODCALLTYPE hPsSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    CF(8, void, ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)(c, s, n, v);
    ID3D11ShaderResourceView* t[128] = {};
    if (n <= 128) { translate(n, v, t); gCB->PSSetShaderResources(s, n, t); for (UINT i = 0; i < n && s + i < 128; ++i) g_psSrv[s + i] = v ? v[i] : nullptr; }
}
void STDMETHODCALLTYPE hPsSet(ID3D11DeviceContext* c, ID3D11PixelShader* p, ID3D11ClassInstance* const* ci, UINT n) { CF(9, void, ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT)(c, p, ci, n); gCB->PSSetShader(static_cast<ID3D11PixelShader*>(B(p)), nullptr, 0); }
void STDMETHODCALLTYPE hVsSet(ID3D11DeviceContext* c, ID3D11VertexShader* p, ID3D11ClassInstance* const* ci, UINT n) { CF(11, void, ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT)(c, p, ci, n); gCB->VSSetShader(static_cast<ID3D11VertexShader*>(B(p)), nullptr, 0); }
void STDMETHODCALLTYPE hPsSmp(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11SamplerState* const* v) { CF(10, void, ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*)(c, s, n, v); ID3D11SamplerState* t[16] = {}; if (n <= 16) { translate(n, v, t); gCB->PSSetSamplers(s, n, t); } }
void STDMETHODCALLTYPE hIaLayout(ID3D11DeviceContext* c, ID3D11InputLayout* l) { CF(17, void, ID3D11DeviceContext*, ID3D11InputLayout*)(c, l); gCB->IASetInputLayout(static_cast<ID3D11InputLayout*>(B(l))); }
void STDMETHODCALLTYPE hIaVb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b, const UINT* st, const UINT* of) { CF(18, void, ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*)(c, s, n, b, st, of); ID3D11Buffer* t[16] = {}; if (n <= 16) { translate(n, b, t); gCB->IASetVertexBuffers(s, n, t, st, of); } }
void STDMETHODCALLTYPE hIaIb(ID3D11DeviceContext* c, ID3D11Buffer* b, DXGI_FORMAT f, UINT o) { CF(19, void, ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT)(c, b, f, o); gCB->IASetIndexBuffer(static_cast<ID3D11Buffer*>(B(b)), f, o); }
void STDMETHODCALLTYPE hIaTopo(ID3D11DeviceContext* c, D3D11_PRIMITIVE_TOPOLOGY t) { CF(24, void, ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY)(c, t); gCB->IASetPrimitiveTopology(t); }
void STDMETHODCALLTYPE hOmRt(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d) {
    CF(33, void, ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*)(c, n, r, d);
    ID3D11RenderTargetView* t[8] = {}; if (n <= 8) translate(n, r, t);
    gCB->OMSetRenderTargets(n, t, static_cast<ID3D11DepthStencilView*>(B(d)));
    if (n >= 1 && r && r[0]) { auto vr = g_viewRes.find(r[0]); if (vr != g_viewRes.end() && vr->second == gBackbuffer) { gBackRtv = r[0]; auto dr = d ? g_viewRes.find(d) : g_viewRes.end(); gDepthRes = (dr != g_viewRes.end()) ? dr->second : nullptr; } }
}
void STDMETHODCALLTYPE hOmBlend(ID3D11DeviceContext* c, ID3D11BlendState* s, const FLOAT f[4], UINT m) { CF(35, void, ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT)(c, s, f, m); gCB->OMSetBlendState(static_cast<ID3D11BlendState*>(B(s)), f, m); }
void STDMETHODCALLTYPE hOmDss(ID3D11DeviceContext* c, ID3D11DepthStencilState* s, UINT r) { CF(36, void, ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT)(c, s, r); gCB->OMSetDepthStencilState(static_cast<ID3D11DepthStencilState*>(B(s)), r); }
void STDMETHODCALLTYPE hRsState(ID3D11DeviceContext* c, ID3D11RasterizerState* s) { CF(43, void, ID3D11DeviceContext*, ID3D11RasterizerState*)(c, s); gCB->RSSetState(static_cast<ID3D11RasterizerState*>(B(s))); }
void STDMETHODCALLTYPE hRsVp(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v) { CF(44, void, ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*)(c, n, v); gCB->RSSetViewports(n, v); }
void STDMETHODCALLTYPE hRsSc(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* v) { CF(45, void, ID3D11DeviceContext*, UINT, const D3D11_RECT*)(c, n, v); gCB->RSSetScissorRects(n, v); }
void STDMETHODCALLTYPE hClearRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) { CF(50, void, ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT*)(c, v, col); if (void* b = B(v)) gCB->ClearRenderTargetView(static_cast<ID3D11RenderTargetView*>(b), col); }
void STDMETHODCALLTYPE hClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT f, FLOAT d, UINT8 s) { CF(53, void, ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8)(c, v, f, d, s); if (void* b = B(v)) gCB->ClearDepthStencilView(static_cast<ID3D11DepthStencilView*>(b), f, d, s); }
void STDMETHODCALLTYPE hUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box, const void* data, UINT rp, UINT dp) {
    auto o = g_owner.find(dst);
    const bool onlyB = o != g_owner.end() && o->second == 1;
    if (!onlyB) CF(48, void, ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT)(c, dst, sub, box, data, rp, dp);
    if (void* b = B(dst)) gCB->UpdateSubresource(static_cast<ID3D11Resource*>(b), sub, box, data, rp, dp);
}
void composite();
bool g_composedThisFrame = false;
void STDMETHODCALLTYPE hCopyRes(ID3D11DeviceContext* c, ID3D11Resource* d, ID3D11Resource* s) { if (s == gBackbuffer && !g_composedThisFrame) { composite(); g_composedThisFrame = true; } CF(47, void, ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)(c, d, s); void* bd = B(d); void* bs = B(s); if (bd && bs) gCB->CopyResource(static_cast<ID3D11Resource*>(bd), static_cast<ID3D11Resource*>(bs)); }
HRESULT STDMETHODCALLTYPE hMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP t, UINT f, D3D11_MAPPED_SUBRESOURCE* m) { ++g_mapCalls; return CF(14, HRESULT, ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*)(c, r, sub, t, f, m); }

void STDMETHODCALLTYPE hDrawIdx(ID3D11DeviceContext* c, UINT n, UINT s, INT b) { if (drawOnB()) { ++g_drawsB; gCB->DrawIndexed(n, s, b); } else { ++g_drawsA; CF(12, void, ID3D11DeviceContext*, UINT, UINT, INT)(c, n, s, b); } }
void STDMETHODCALLTYPE hDraw(ID3D11DeviceContext* c, UINT n, UINT s) { if (drawOnB()) { ++g_drawsB; gCB->Draw(n, s); } else { ++g_drawsA; CF(13, void, ID3D11DeviceContext*, UINT, UINT)(c, n, s); } }
void STDMETHODCALLTYPE hDrawIdxInst(ID3D11DeviceContext* c, UINT a, UINT i, UINT s, INT b, UINT si) { if (drawOnB()) { ++g_drawsB; gCB->DrawIndexedInstanced(a, i, s, b, si); } else { ++g_drawsA; CF(20, void, ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT)(c, a, i, s, b, si); } }
void STDMETHODCALLTYPE hDrawInst(ID3D11DeviceContext* c, UINT a, UINT i, UINT s, UINT si) { if (drawOnB()) { ++g_drawsB; gCB->DrawInstanced(a, i, s, si); } else { ++g_drawsA; CF(21, void, ID3D11DeviceContext*, UINT, UINT, UINT, UINT)(c, a, i, s, si); } }

// ---- composite at Present ---------------------------------------------------------------------------------------------
ID3D11VertexShader* gCompVs = nullptr; ID3D11PixelShader* gCompPs = nullptr;
ID3D11DepthStencilState* gCompDss = nullptr; ID3D11RasterizerState* gCompRs = nullptr;
ID3D11Texture2D *gColB = nullptr, *gDepB = nullptr, *gStgCol = nullptr, *gStgDep = nullptr;
ID3D11ShaderResourceView *gColBSrv = nullptr, *gDepBSrv = nullptr, *gDepASrv = nullptr;
ID3D11RenderTargetView* gBackRtvReal = nullptr;
UINT gW = 0, gH = 0;
bool gCompReady = false, gCompFailed = false;

const char* kComp = R"(
Texture2D colB : register(t0); Texture2D<float> depB : register(t1); Texture2D<float> depA : register(t2);
float4 vs_main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }
float4 ps_main(float4 pos : SV_Position) : SV_Target {
    int3 c = int3(pos.xy, 0);
    if (depB.Load(c) >= depA.Load(c)) discard;
    return colB.Load(c);
}
)";

bool setupComposite() {
    if (gCompReady) return true;
    if (gCompFailed || !gBackbuffer || !gDepthRes) return false;
    gCompFailed = true;
    ID3D11Texture2D *bb = static_cast<ID3D11Texture2D*>(gBackbuffer), *dp = static_cast<ID3D11Texture2D*>(gDepthRes);
    D3D11_TEXTURE2D_DESC bd{}, dd{}; bb->GetDesc(&bd); dp->GetDesc(&dd);
    gW = bd.Width; gH = bd.Height;
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!m) { logf("composite: d3dcompiler_47.dll missing"); return false; }
    auto comp = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(m, "D3DCompile"));
    ID3DBlob *vb = nullptr, *pb = nullptr, *er = nullptr;
    if (FAILED(comp(kComp, std::strlen(kComp), "comp", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vb, &er)) || FAILED(comp(kComp, std::strlen(kComp), "comp", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &pb, &er))) { logf("composite: shader compile failed: %s", er ? static_cast<char*>(er->GetBufferPointer()) : "?"); return false; }
    gA->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &gCompVs);
    gA->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &gCompPs);
    D3D11_DEPTH_STENCIL_DESC ds{}; gA->CreateDepthStencilState(&ds, &gCompDss);
    D3D11_RASTERIZER_DESC rs{}; rs.FillMode = D3D11_FILL_SOLID; rs.CullMode = D3D11_CULL_NONE; gA->CreateRasterizerState(&rs, &gCompRs);
    D3D11_TEXTURE2D_DESC t{}; t.Width = gW; t.Height = gH; t.MipLevels = 1; t.ArraySize = 1; t.SampleDesc.Count = 1; t.Usage = D3D11_USAGE_DEFAULT; t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    t.Format = bd.Format; gA->CreateTexture2D(&t, nullptr, &gColB);
    t.Format = DXGI_FORMAT_R32_FLOAT; gA->CreateTexture2D(&t, nullptr, &gDepB);
    D3D11_TEXTURE2D_DESC s = t; s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s.Format = bd.Format; gB->CreateTexture2D(&s, nullptr, &gStgCol);
    s.Format = dd.Format; gB->CreateTexture2D(&s, nullptr, &gStgDep);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{}; sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
    sv.Format = bd.Format; gA->CreateShaderResourceView(gColB, &sv, &gColBSrv);
    sv.Format = DXGI_FORMAT_R32_FLOAT; gA->CreateShaderResourceView(gDepB, &sv, &gDepBSrv);
    gA->CreateShaderResourceView(dp, &sv, &gDepASrv);
    gA->CreateRenderTargetView(bb, nullptr, &gBackRtvReal);
    gCompReady = gCompVs && gCompPs && gColB && gDepB && gStgCol && gStgDep && gColBSrv && gDepBSrv && gDepASrv && gBackRtvReal;
    logf("composite %s (%ux%u, back buffer fmt %u, depth fmt %u)", gCompReady ? "ready" : "FAILED", gW, gH, bd.Format, dd.Format);
    return gCompReady;
}

double nowMs() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart); }

void composite() {
    if (!setupComposite()) return;
    const double t0 = nowMs();
    ID3D11Texture2D* mirrorCol = static_cast<ID3D11Texture2D*>(B(gBackbuffer));
    ID3D11Texture2D* mirrorDep = static_cast<ID3D11Texture2D*>(B(gDepthRes));
    if (!mirrorCol || !mirrorDep) return;
    double pB = 0;
    {   // how long card B still needs for its own drawing (event query), separate from the transfer
        static ID3D11Query* q = nullptr;
        if (!q) { D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0}; gB->CreateQuery(&qd, &q); }
        const double a0 = nowMs();
        if (q) { gCB->End(q); gCB->Flush(); BOOL done = FALSE; while (gCB->GetData(q, &done, sizeof(done), 0) == S_FALSE || !done) { if (nowMs() - a0 > 2000) break; Sleep(0); } }
        pB = nowMs() - a0; g_phB += pB;
    }
    const double p0 = nowMs();
    gCB->CopyResource(gStgCol, mirrorCol);
    gCB->CopyResource(gStgDep, mirrorDep);
    D3D11_MAPPED_SUBRESOURCE mc{}, md{};
    if (FAILED(gCB->Map(gStgCol, 0, D3D11_MAP_READ, 0, &mc)) || FAILED(gCB->Map(gStgDep, 0, D3D11_MAP_READ, 0, &md))) return;
    const double p1 = nowMs();
    gCA->UpdateSubresource(gColB, 0, nullptr, mc.pData, mc.RowPitch, 0);
    gCA->UpdateSubresource(gDepB, 0, nullptr, md.pData, md.RowPitch, 0);
    gCB->Unmap(gStgCol, 0); gCB->Unmap(gStgDep, 0);
    const double p2 = nowMs();
    // draw the merge on card A (the contexts' own functions, not our hooks)
    auto fn = [&](int i) { return ctxOrig(gCA, i); };
    ID3D11ShaderResourceView* srv[3] = {gColBSrv, gDepBSrv, gDepASrv};
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*)>(fn(33))(gCA, 1, &gBackRtvReal, nullptr);
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(gW), static_cast<float>(gH), 0, 1};
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*)>(fn(44))(gCA, 1, &vp);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT)>(fn(36))(gCA, gCompDss, 0);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RasterizerState*)>(fn(43))(gCA, gCompRs);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT)>(fn(35))(gCA, nullptr, nullptr, 0xffffffff);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11InputLayout*)>(fn(17))(gCA, nullptr);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY)>(fn(24))(gCA, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT)>(fn(11))(gCA, gCompVs, nullptr, 0);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT)>(fn(9))(gCA, gCompPs, nullptr, 0);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)>(fn(8))(gCA, 0, 3, srv);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT)>(fn(13))(gCA, 3, 0);
    ID3D11ShaderResourceView* none[3] = {};
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)>(fn(8))(gCA, 0, 3, none);
    const double p3 = nowMs();
    g_phWait += p1 - p0; g_phUp += p2 - p1; g_phDraw += p3 - p2;
    g_compMs += p3 - t0;
}

void memoryLine(const char* tag) {
    DXGI_QUERY_VIDEO_MEMORY_INFO a{}, b{};
    if (gAdA) gAdA->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &a);
    if (gAdB) gAdB->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &b);
    logf("%s: card A usage %.0f MB (budget %.0f), card B usage %.0f MB (budget %.0f) | textures: real on A %.0f MB, real on B %.0f MB, on both %.0f MB, stand-ins %.2f MB | draws A %lld B %lld | unmirrored %lld",
         tag, a.CurrentUsage / 1048576.0, a.Budget / 1048576.0, b.CurrentUsage / 1048576.0, b.Budget / 1048576.0, g_texOnA / 1048576.0, g_texOnB / 1048576.0, g_texBoth / 1048576.0, g_standIn / 1048576.0, g_drawsA, g_drawsB, g_unmirrored);
}

HRESULT STDMETHODCALLTYPE hPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    ++g_present;
    if (!g_composedThisFrame) composite();
    g_composedThisFrame = false;
    if (g_present == 30 || g_present % 300 == 0) memoryLine("present");
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT)>(g_oSc[8])(sc, sync, flags);
}

// ---- installation -----------------------------------------------------------------------------------------------------
using CreateSwFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
CreateSwFn g_oCreateSw = nullptr;

void install(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* sc) {
    gA = dev; gCA = ctx; gSc = sc;
    // card B: the other hardware adapter
    IDXGIDevice* dd = nullptr; IDXGIAdapter* adA = nullptr;
    dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dd)); dd->GetAdapter(&adA);
    DXGI_ADAPTER_DESC ad{}; adA->GetDesc(&ad);
    adA->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&gAdA));
    IDXGIFactory1* fac = nullptr; CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac));
    IDXGIAdapter1* adB = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{}; a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && std::memcmp(&d.AdapterLuid, &ad.AdapterLuid, sizeof(LUID)) != 0 && !adB) adB = a;
    }
    if (!adB) { logf("no second hardware adapter: layer inactive"); return; }
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(adB, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &gB, &fl, &gCB);
    if (FAILED(hr)) { logf("device on card B failed 0x%08lx", static_cast<unsigned long>(hr)); gB = nullptr; return; }
    adB->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&gAdB));
    logf("card B device created; program device is on '%ls'", ad.Description);
    // device vtable (shared by both devices: our hooks only act when `this` is card A)
    void** dv = *reinterpret_cast<void***>(dev);
    struct S { int i; void* h; };
    const S ds[] = {{3, (void*)&hCreateBuffer}, {5, (void*)&hCreateTex2D}, {7, (void*)&hCreateSrv}, {9, (void*)&hCreateRtv}, {10, (void*)&hCreateDsv}, {11, (void*)&hCreateLayout}, {12, (void*)&hCreateVs},
                    {15, (void*)&hCreatePs}, {20, (void*)&hCreateBlend}, {21, (void*)&hCreateDss}, {22, (void*)&hCreateRaster}, {23, (void*)&hCreateSampler}};
    for (const S& s : ds) patchSlot(&dv[s.i], s.h, &g_oDev[s.i]);
    // context: its own vtable copy
    void** old = *reinterpret_cast<void***>(ctx);
    void** nv = new void*[200];
    std::memcpy(nv, old, 200 * sizeof(void*));
    VtOrig& vo = g_vt[nv];
    const S cs[] = {{7, (void*)&hVsCb}, {8, (void*)&hPsSrv}, {9, (void*)&hPsSet}, {10, (void*)&hPsSmp}, {11, (void*)&hVsSet}, {12, (void*)&hDrawIdx}, {13, (void*)&hDraw}, {14, (void*)&hMap}, {16, (void*)&hPsCb},
                    {17, (void*)&hIaLayout}, {18, (void*)&hIaVb}, {19, (void*)&hIaIb}, {20, (void*)&hDrawIdxInst}, {21, (void*)&hDrawInst}, {24, (void*)&hIaTopo}, {33, (void*)&hOmRt}, {35, (void*)&hOmBlend},
                    {36, (void*)&hOmDss}, {43, (void*)&hRsState}, {44, (void*)&hRsVp}, {45, (void*)&hRsSc}, {47, (void*)&hCopyRes}, {48, (void*)&hUpdate}, {50, (void*)&hClearRtv}, {53, (void*)&hClearDsv}};
    for (int i = 0; i < 200; ++i) vo.f[i] = old[i];
    for (const S& s : cs) nv[s.i] = s.h;
    *reinterpret_cast<void***>(ctx) = nv;
    if (sc) { void** sv = *reinterpret_cast<void***>(sc); patchSlot(&sv[8], (void*)&hPresent, &g_oSc[8]); }
    logf("layer installed on the program's device");
}

HRESULT WINAPI hCreateDeviceSw(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE m, UINT f, const D3D_FEATURE_LEVEL* fl, UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc, ID3D11Device** dev, D3D_FEATURE_LEVEL* ofl, ID3D11DeviceContext** ctx) {
    HRESULT hr = g_oCreateSw(a, t, m, f, fl, nfl, sdk, sd, sc, dev, ofl, ctx);
    logf("program called D3D11CreateDeviceAndSwapChain: hr 0x%08lx", static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr) && !gA && dev && *dev && ctx && *ctx) install(*dev, *ctx, sc ? *sc : nullptr);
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
        const bool ok = patchImport(GetModuleHandleW(nullptr), "d3d11.dll", "D3D11CreateDeviceAndSwapChain", reinterpret_cast<void*>(&hCreateDeviceSw), reinterpret_cast<void**>(&g_oCreateSw));
        logf("layer loaded; D3D11CreateDeviceAndSwapChain import %s", ok ? "redirected" : "NOT FOUND");
    } else if (reason == DLL_PROCESS_DETACH && gB) {
        memoryLine("exit");
        logf("summary: %lld frames, composite %.2f ms per frame, Map calls on card A %lld (dynamic buffers are not mirrored); per frame: card B still drawing %.2f ms, copy + read back %.2f ms, upload to card A %.2f ms, merge draw %.2f ms", g_present, g_present ? g_compMs / static_cast<double>(g_present) : 0.0, g_mapCalls, g_present ? g_phB / static_cast<double>(g_present) : 0.0, g_present ? g_phWait / static_cast<double>(g_present) : 0.0, g_present ? g_phUp / static_cast<double>(g_present) : 0.0, g_present ? g_phDraw / static_cast<double>(g_present) : 0.0);
    }
    return TRUE;
}
