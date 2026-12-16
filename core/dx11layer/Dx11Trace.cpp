// CrossFire Reborn: Direct3D 11 frame trace (observation only, nothing is changed).
// Purpose: find out whether a D3D11 game can be split between two GPUs by resource ownership. D3D11 binds resources
// explicitly, so for every draw we can see which textures and buffers it reads. This DLL records one frame:
//   * the passes (runs of draws into the same render targets), their sizes, draw / dispatch counts
//   * for every pass the distinct "materials" (identical sets of sampled textures) and the bytes behind them
//   * how much texture memory belongs to one material only (could live on one card) and how much is shared
//   * an estimate of the duplication a simple 2-way split of the largest pass would cause
// It is loaded into our own chosen single-player test programs with CrossFireLayerRun (early injection).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <unordered_map>
#include <algorithm>

namespace {

CRITICAL_SECTION g_cs;
volatile LONG g_hits[80] = {};
#define HIT(i) InterlockedIncrement(&g_hits[i])
FILE* g_log = nullptr;
void logf(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    std::fprintf(g_log, "[%02u:%02u:%02u.%03u] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); std::vfprintf(g_log, fmt, ap); va_end(ap);
    std::fputc('\n', g_log); std::fflush(g_log);
}

struct Res { uint8_t kind = 0; uint64_t bytes = 0; uint32_t w = 0, h = 0, fmt = 0, usage = 0, bind = 0; };   // kind 1 buffer, 2 tex1d, 3 tex2d, 4 tex3d
struct View { void* res = nullptr; uint8_t type = 0; };   // 1 srv, 2 uav, 3 rtv, 4 dsv
std::unordered_map<void*, Res> g_res;
std::unordered_map<void*, View> g_view;
uint64_t g_createdBuf = 0, g_createdTex = 0, g_nBuf = 0, g_nTex = 0;

uint32_t bpp(uint32_t f) {
    switch (f) {
        case 1: case 2: case 3: case 4: return 128;            // R32G32B32A32
        case 5: case 6: case 7: case 8: return 96;
        case 9: case 10: case 11: case 12: case 13: case 14: case 15: return 64;
        case 16: case 17: case 18: case 19: case 20: case 21: return 64;
        case 22: case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31: case 32: case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 40: case 41: case 42: case 43: case 44: case 45: case 46: case 47: return 32;
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 56: return 16;
        case 57: case 58: case 59: case 60: case 61: case 62: case 63: case 64: case 65: return 8;
        case 70: case 71: case 72: return 4;                   // BC1
        case 73: case 74: case 75: case 76: case 77: case 78: return 8;   // BC2 BC3
        case 79: case 80: case 81: return 4;                   // BC4
        case 82: case 83: case 84: return 8;                   // BC5
        case 85: case 86: case 87: case 88: case 89: case 90: case 91: return 32;
        case 94: case 95: case 96: return 8;                   // BC6H
        case 97: case 98: case 99: return 8;                   // BC7
        default: return 32;
    }
}
uint64_t texBytes(uint32_t w, uint32_t h, uint32_t d, uint32_t mips, uint32_t arr, uint32_t fmt) {
    if (!mips) { uint32_t m = std::max(w, std::max(h, d)); mips = 1; while (m > 1) { m >>= 1; ++mips; } }
    uint64_t sum = 0;
    for (uint32_t m = 0; m < mips; ++m) {
        const uint64_t mw = std::max<uint32_t>(w >> m, 1), mh = std::max<uint32_t>(h >> m, 1), md = std::max<uint32_t>(d >> m, 1);
        sum += mw * mh * md * bpp(fmt) / 8;
    }
    return sum * std::max<uint32_t>(arr, 1);
}

// ---- one traced frame -------------------------------------------------------------------------------------------------
volatile LONG g_active = 0;
struct Mat { uint64_t draws = 0; std::set<void*> tex; };
struct Pass {
    std::string name;
    uint32_t rtW = 0, rtH = 0, rtFmt = 0, nrt = 0;
    uint64_t draws = 0, disp = 0, instances = 0;
    std::map<uint64_t, Mat> mats;    // hash of sampled texture set -> draws and textures
    std::set<void*> bufs;            // vertex / index buffers touched
    std::set<void*> rtvRes;          // render target / depth resources written
};
struct CtxState {
    void* rt[8] = {};
    void* ds = nullptr;
    void* srv[3][128] = {};          // stage 0 VS, 1 PS, 2 CS
    void* vb[16] = {};
    void* ib = nullptr;
    int cur = -1;
};
std::vector<Pass> g_passes;
std::unordered_map<void*, CtxState> g_ctx;
uint64_t g_fDraws = 0, g_fDisp = 0, g_fCopies = 0, g_fUpdates = 0, g_fCopyBytes = 0, g_fUpdBytes = 0;

void* resOfView(void* v) { auto it = g_view.find(v); return it == g_view.end() ? nullptr : it->second.res; }

int beginPass(CtxState& c) {
    Pass p;
    p.nrt = 0;
    void* first = nullptr;
    for (int i = 0; i < 8; ++i) if (c.rt[i]) { ++p.nrt; if (!first) first = c.rt[i]; p.rtvRes.insert(c.rt[i]); }
    if (c.ds) p.rtvRes.insert(c.ds);
    if (!first) first = c.ds;
    auto it = g_res.find(first);
    if (it != g_res.end()) { p.rtW = it->second.w; p.rtH = it->second.h; p.rtFmt = it->second.fmt; }
    g_passes.push_back(std::move(p));
    return static_cast<int>(g_passes.size()) - 1;
}
Pass& curPass(CtxState& c) {
    if (c.cur < 0 || c.cur >= static_cast<int>(g_passes.size())) c.cur = beginPass(c);
    return g_passes[c.cur];
}

void pollWindow();
void noteDraw(void* ctx, uint64_t instances) {
    { static volatile LONG first = 0; if (!first && InterlockedExchange(&first, 1) == 0) logf("first draw call seen by the hook (context %p)", ctx); }
    pollWindow();
    if (!g_active) return;
    EnterCriticalSection(&g_cs);
    CtxState& c = g_ctx[ctx];
    Pass& p = curPass(c);
    ++p.draws; p.instances += instances; ++g_fDraws;
    std::vector<void*> tex;
    for (int stage = 0; stage < 2; ++stage)
        for (int s = 0; s < 128; ++s) {
            void* r = c.srv[stage][s];
            if (!r) continue;
            auto it = g_res.find(r);
            if (it != g_res.end() && it->second.kind != 1) tex.push_back(r);
        }
    std::sort(tex.begin(), tex.end());
    tex.erase(std::unique(tex.begin(), tex.end()), tex.end());
    uint64_t h = 1469598103934665603ull;
    for (void* t : tex) { h ^= reinterpret_cast<uintptr_t>(t); h *= 1099511628211ull; }
    Mat& m = p.mats[h];
    ++m.draws;
    if (m.tex.empty()) for (void* t : tex) m.tex.insert(t);
    for (int i = 0; i < 16; ++i) if (c.vb[i]) p.bufs.insert(c.vb[i]);
    if (c.ib) p.bufs.insert(c.ib);
    LeaveCriticalSection(&g_cs);
}

// ---- vtable hooks ------------------------------------------------------------------------------------------------------
struct VtOrig { void* f[80]; };
std::unordered_map<void**, VtOrig> g_vtOrig;    // original entries of every patched context vtable (each interface pointer has its own)
SRWLOCK g_vtLock = SRWLOCK_INIT;
void* ctxOrig(void* c, int idx) {
    void** vt = *reinterpret_cast<void***>(c);
    AcquireSRWLockShared(&g_vtLock);
    auto it = g_vtOrig.find(vt);
    void* r = it == g_vtOrig.end() ? nullptr : it->second.f[idx];
    ReleaseSRWLockShared(&g_vtLock);
    return r;
}
void* g_oDev[16] = {};
void* g_oSc[40] = {};

bool patch(void** slot, void* hook, void** orig) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *orig = *slot; *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

#define CTXFN(idx, ret, ...) reinterpret_cast<ret(STDMETHODCALLTYPE*)(__VA_ARGS__)>(ctxOrig(c, idx))

void STDMETHODCALLTYPE hDrawIndexed(ID3D11DeviceContext* c, UINT n, UINT s, INT b) { HIT(12); noteDraw(c, 1); CTXFN(12, void, ID3D11DeviceContext*, UINT, UINT, INT)(c, n, s, b); }
void STDMETHODCALLTYPE hDraw(ID3D11DeviceContext* c, UINT n, UINT s) { HIT(13); noteDraw(c, 1); CTXFN(13, void, ID3D11DeviceContext*, UINT, UINT)(c, n, s); }
void STDMETHODCALLTYPE hDrawIdxInst(ID3D11DeviceContext* c, UINT a, UINT i, UINT s, INT b, UINT si) { HIT(20); noteDraw(c, i); CTXFN(20, void, ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT)(c, a, i, s, b, si); }
void STDMETHODCALLTYPE hDrawInst(ID3D11DeviceContext* c, UINT a, UINT i, UINT s, UINT si) { HIT(21); noteDraw(c, i); CTXFN(21, void, ID3D11DeviceContext*, UINT, UINT, UINT, UINT)(c, a, i, s, si); }
void STDMETHODCALLTYPE hDrawIdxInstInd(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) { noteDraw(c, 1); CTXFN(39, void, ID3D11DeviceContext*, ID3D11Buffer*, UINT)(c, b, o); }
void STDMETHODCALLTYPE hDrawInstInd(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) { noteDraw(c, 1); CTXFN(40, void, ID3D11DeviceContext*, ID3D11Buffer*, UINT)(c, b, o); }

void noteDispatch(void* ctx) {
    pollWindow();
    if (!g_active) return;
    EnterCriticalSection(&g_cs);
    CtxState& c = g_ctx[ctx];
    Pass& p = curPass(c);
    ++p.disp; ++g_fDisp;
    LeaveCriticalSection(&g_cs);
}
void STDMETHODCALLTYPE hDispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) { HIT(41); noteDispatch(c); CTXFN(41, void, ID3D11DeviceContext*, UINT, UINT, UINT)(c, x, y, z); }
void STDMETHODCALLTYPE hDispatchInd(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) { noteDispatch(c); CTXFN(42, void, ID3D11DeviceContext*, ID3D11Buffer*, UINT)(c, b, o); }

void noteSrv(void* ctx, int stage, UINT start, UINT n, ID3D11ShaderResourceView* const* v) {
    if (!g_active || !v) return;
    EnterCriticalSection(&g_cs);
    CtxState& c = g_ctx[ctx];
    for (UINT i = 0; i < n && start + i < 128; ++i) c.srv[stage][start + i] = v[i] ? resOfView(v[i]) : nullptr;
    LeaveCriticalSection(&g_cs);
}
void STDMETHODCALLTYPE hPsSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) { HIT(8); noteSrv(c, 1, s, n, v); CTXFN(8, void, ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)(c, s, n, v); }
void STDMETHODCALLTYPE hVsSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) { HIT(25); noteSrv(c, 0, s, n, v); CTXFN(25, void, ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)(c, s, n, v); }
void STDMETHODCALLTYPE hCsSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) { noteSrv(c, 2, s, n, v); CTXFN(67, void, ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)(c, s, n, v); }

void noteRt(void* ctx, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (!g_active) return;
    EnterCriticalSection(&g_cs);
    CtxState& c = g_ctx[ctx];
    for (int i = 0; i < 8; ++i) c.rt[i] = (i < static_cast<int>(n) && rtv && rtv[i]) ? resOfView(rtv[i]) : nullptr;
    c.ds = dsv ? resOfView(dsv) : nullptr;
    c.cur = -1;   // new pass on the next draw
    LeaveCriticalSection(&g_cs);
}
void STDMETHODCALLTYPE hOmRt(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d) { HIT(33); noteRt(c, n, r, d); CTXFN(33, void, ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*)(c, n, r, d); }
void STDMETHODCALLTYPE hOmRtUav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d, UINT a, UINT b, ID3D11UnorderedAccessView* const* u, const UINT* i) {
    if (n != 0xFFFFFFFFu) noteRt(c, n, r, d);
    CTXFN(34, void, ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*)(c, n, r, d, a, b, u, i);
}
void STDMETHODCALLTYPE hVb(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b, const UINT* st, const UINT* of) { HIT(18);
    if (g_active && b) { EnterCriticalSection(&g_cs); CtxState& x = g_ctx[c]; for (UINT i = 0; i < n && s + i < 16; ++i) x.vb[s + i] = b[i]; LeaveCriticalSection(&g_cs); }
    CTXFN(18, void, ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*)(c, s, n, b, st, of);
}
void STDMETHODCALLTYPE hIb(ID3D11DeviceContext* c, ID3D11Buffer* b, DXGI_FORMAT f, UINT o) { HIT(19);
    if (g_active) { EnterCriticalSection(&g_cs); g_ctx[c].ib = b; LeaveCriticalSection(&g_cs); }
    CTXFN(19, void, ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT)(c, b, f, o);
}
void STDMETHODCALLTYPE hCopyRes(ID3D11DeviceContext* c, ID3D11Resource* d, ID3D11Resource* s) { HIT(47);
    if (g_active) { EnterCriticalSection(&g_cs); ++g_fCopies; auto it = g_res.find(s); if (it != g_res.end()) g_fCopyBytes += it->second.bytes; LeaveCriticalSection(&g_cs); }
    CTXFN(47, void, ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)(c, d, s);
}
void STDMETHODCALLTYPE hCopySub(ID3D11DeviceContext* c, ID3D11Resource* d, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource* s, UINT ss, const D3D11_BOX* b) {
    if (g_active) { EnterCriticalSection(&g_cs); ++g_fCopies; LeaveCriticalSection(&g_cs); }
    CTXFN(46, void, ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*)(c, d, ds, x, y, z, s, ss, b);
}
void STDMETHODCALLTYPE hUpdate(ID3D11DeviceContext* c, ID3D11Resource* d, UINT sub, const D3D11_BOX* b, const void* data, UINT rp, UINT dp) { HIT(48);
    if (g_active) { EnterCriticalSection(&g_cs); ++g_fUpdates; auto it = g_res.find(d); if (it != g_res.end()) g_fUpdBytes += it->second.bytes; LeaveCriticalSection(&g_cs); }
    CTXFN(48, void, ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT)(c, d, sub, b, data, rp, dp);
}

// device
HRESULT STDMETHODCALLTYPE hCreateBuffer(ID3D11Device* d, const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**)>(g_oDev[3])(d, desc, init, out);
    if (SUCCEEDED(hr) && out && *out && desc) {
        EnterCriticalSection(&g_cs);
        Res r; r.kind = 1; r.bytes = desc->ByteWidth; r.usage = desc->Usage; r.bind = desc->BindFlags;
        g_res[*out] = r; g_createdBuf += r.bytes; ++g_nBuf;
        LeaveCriticalSection(&g_cs);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateTex2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**)>(g_oDev[5])(d, desc, init, out);
    if (SUCCEEDED(hr) && out && *out && desc) {
        EnterCriticalSection(&g_cs);
        Res r; r.kind = 3; r.w = desc->Width; r.h = desc->Height; r.fmt = desc->Format; r.usage = desc->Usage; r.bind = desc->BindFlags;
        r.bytes = texBytes(desc->Width, desc->Height, 1, desc->MipLevels, desc->ArraySize, desc->Format) * std::max<UINT>(desc->SampleDesc.Count, 1);
        g_res[*out] = r; g_createdTex += r.bytes; ++g_nTex;
        LeaveCriticalSection(&g_cs);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE hCreateTex3D(ID3D11Device* d, const D3D11_TEXTURE3D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture3D** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture3D**)>(g_oDev[6])(d, desc, init, out);
    if (SUCCEEDED(hr) && out && *out && desc) {
        EnterCriticalSection(&g_cs);
        Res r; r.kind = 4; r.w = desc->Width; r.h = desc->Height; r.fmt = desc->Format; r.usage = desc->Usage; r.bind = desc->BindFlags;
        r.bytes = texBytes(desc->Width, desc->Height, desc->Depth, desc->MipLevels, 1, desc->Format);
        g_res[*out] = r; g_createdTex += r.bytes; ++g_nTex;
        LeaveCriticalSection(&g_cs);
    }
    return hr;
}
template <int IDX, int TYPE, typename DESC, typename VT>
HRESULT STDMETHODCALLTYPE hCreateView(ID3D11Device* d, ID3D11Resource* r, const DESC* desc, VT** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const DESC*, VT**)>(g_oDev[IDX])(d, r, desc, out);
    if (SUCCEEDED(hr) && out && *out && r) { EnterCriticalSection(&g_cs); g_view[*out] = {r, static_cast<uint8_t>(TYPE)}; LeaveCriticalSection(&g_cs); }
    return hr;
}

// The trace is a short time window (CFR_DX11_WINDOW_MS, default 80 ms = 1-3 frames) that starts when the file
// dx11_trace_now.txt appears. Present is NOT hooked: the Steam overlay hooks it too and the two chains recursed to a stack overflow.
volatile LONG64 g_frames = 0;
LONG64 g_traceAt = 1500;
bool g_done = false;
std::wstring g_trigger;
ULONGLONG g_endTick = 0;
DWORD g_windowMs = 80;
volatile LONG g_tick = 0;
volatile LONG g_autoGo = 0;
int g_nReports = 0;
ULONGLONG g_nextAuto = 0;
uint64_t g_bestDraws = 0;
double nowS() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart); }

std::string mb(uint64_t b) { char s[32]; std::snprintf(s, sizeof(s), "%.1f MB", static_cast<double>(b) / 1048576.0); return s; }
void writeReport();

// called from every draw / dispatch / render-target change
void pollWindow() {
    if (g_done) return;
    if (!g_active) {
        if (!g_autoGo) {
            if ((InterlockedIncrement(&g_tick) & 1023) != 0 || g_trigger.empty()) return;
            if (GetFileAttributesW(g_trigger.c_str()) == INVALID_FILE_ATTRIBUTES) return;
            DeleteFileW(g_trigger.c_str());
        }
        g_autoGo = 0;
        EnterCriticalSection(&g_cs);
        g_passes.clear(); g_ctx.clear(); g_fDraws = g_fDisp = g_fCopies = g_fUpdates = g_fCopyBytes = g_fUpdBytes = 0;
        LeaveCriticalSection(&g_cs);
        g_endTick = GetTickCount64() + g_windowMs;
        InterlockedExchange(&g_active, 1);
        logf("trace window started (%lu ms)", static_cast<unsigned long>(g_windowMs));
    } else if (GetTickCount64() >= g_endTick) {
        if (InterlockedExchange(&g_active, 0)) {
            EnterCriticalSection(&g_cs);
            writeReport();
            LeaveCriticalSection(&g_cs);
            logf("trace written (%llu draws, %zu passes)", (unsigned long long)g_fDraws, g_passes.size());
            if (++g_nReports >= 30) g_done = true;
            g_nextAuto = GetTickCount64() + 8000;
        }
    }
}

void writeReport() {
    wchar_t base[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::wstring fn = std::wstring(base) + L"\\CrossFireReborn\\dx11_trace_" + std::to_wstring(g_nReports) + L".txt";
    FILE* f = _wfopen(fn.c_str(), L"w");
    if (!f) return;
    std::map<std::pair<uint32_t, uint32_t>, uint64_t> sizeDraws;
    for (const Pass& p : g_passes) if (p.nrt >= 1 && p.draws) sizeDraws[{p.rtW, p.rtH}] += p.draws;
    std::pair<uint32_t, uint32_t> mainSize{0, 0};
    uint64_t best = 0;
    for (auto& kv : sizeDraws) if (kv.second > best) { best = kv.second; mainSize = kv.first; }
    auto isMain = [&](const Pass& p) { return p.nrt >= 1 && p.draws && p.rtW == mainSize.first && p.rtH == mainSize.second; };
    std::fprintf(f, "main view size (colour passes with the most draws): %ux%u, %llu draws\n", mainSize.first, mainSize.second, (unsigned long long)best);
    std::fprintf(f, "D3D11 trace window of %lu ms (about 1-3 frames)\n", static_cast<unsigned long>(g_windowMs));
    std::fprintf(f, "frame: %llu draws, %llu dispatches, %zu passes, copies %llu (%s read), UpdateSubresource %llu (%s)\n",
                 (unsigned long long)g_fDraws, (unsigned long long)g_fDisp, g_passes.size(), (unsigned long long)g_fCopies, mb(g_fCopyBytes).c_str(), (unsigned long long)g_fUpdates, mb(g_fUpdBytes).c_str());
    std::fprintf(f, "resources created since the hook (cumulative, releases not tracked): buffers %llu (%s), textures %llu (%s)\n",
                 (unsigned long long)g_nBuf, mb(g_createdBuf).c_str(), (unsigned long long)g_nTex, mb(g_createdTex).c_str());
    // textures used by passes and by how many (pass, material) pairs
    std::unordered_map<void*, int> users;
    std::set<void*> allTex, allBuf;
    for (const Pass& p : g_passes) {
        for (const auto& kv : p.mats) for (void* t : kv.second.tex) { users[t]++; allTex.insert(t); }
        for (void* b : p.bufs) allBuf.insert(b);
    }
    uint64_t texTotal = 0, texExcl = 0, bufTotal = 0;
    for (void* t : allTex) { const uint64_t b = g_res[t].bytes; texTotal += b; if (users[t] == 1) texExcl += b; }
    for (void* b : allBuf) bufTotal += g_res[b].bytes;
    std::fprintf(f, "sampled textures: %zu, %s; used by exactly one (pass, material) pair: %s (%.0f%%); geometry buffers touched: %zu, %s\n",
                 allTex.size(), mb(texTotal).c_str(), mb(texExcl).c_str(), texTotal ? 100.0 * static_cast<double>(texExcl) / static_cast<double>(texTotal) : 0.0, allBuf.size(), mb(bufTotal).c_str());
    std::fprintf(f, "\npasses (render target size/format, draws, dispatches, distinct materials, texture bytes sampled, geometry bytes):\n");
    int idx = 0;
    for (const Pass& p : g_passes) {
        std::set<void*> t;
        for (const auto& kv : p.mats) for (void* x : kv.second.tex) t.insert(x);
        uint64_t tb = 0, gb = 0;
        for (void* x : t) tb += g_res[x].bytes;
        for (void* x : p.bufs) gb += g_res[x].bytes;
        std::fprintf(f, "  #%d %ux%u fmt%u nrt%u: %llu draws, %llu disp, %zu materials, %zu textures %s, geometry %s%s\n", idx++, p.rtW, p.rtH, p.rtFmt, p.nrt,
                     (unsigned long long)p.draws, (unsigned long long)p.disp, p.mats.size(), t.size(), mb(tb).c_str(), mb(gb).c_str(),
                     isMain(p) ? "   <- main view" : "");
    }
    // split estimate for the screen-size passes: materials of all of them, assigned greedily by draw count to two halves
    std::map<uint64_t, std::pair<uint64_t, std::set<void*>>> mats;   // hash -> draws, textures (merged over screen-size passes)
    for (const Pass& p : g_passes)
        if (isMain(p))
            for (const auto& kv : p.mats) { auto& m = mats[kv.first]; m.first += kv.second.draws; for (void* t : kv.second.tex) m.second.insert(t); }
    {
        std::unordered_map<void*, int> mu;
        for (auto& kv : mats) for (void* t : kv.second.second) mu[t]++;
        uint64_t tot = 0, ex = 0;
        for (auto& kv : mu) { const uint64_t b = g_res[kv.first].bytes; tot += b; if (kv.second == 1) ex += b; }
        std::fprintf(f, "\nmain view: %zu materials, %zu textures %s; textures used by exactly one material: %s (%.0f%%); used by 2-4 materials: ", mats.size(), mu.size(), mb(tot).c_str(), mb(ex).c_str(), tot ? 100.0 * static_cast<double>(ex) / static_cast<double>(tot) : 0.0);
        uint64_t mid = 0, many = 0;
        for (auto& kv : mu) { const uint64_t b = g_res[kv.first].bytes; if (kv.second >= 2 && kv.second <= 4) mid += b; else if (kv.second > 4) many += b; }
        std::fprintf(f, "%s; used by more than 4: %s\n", mb(mid).c_str(), mb(many).c_str());
    }
    std::vector<std::pair<uint64_t, uint64_t>> order;
    for (auto& kv : mats) order.emplace_back(kv.second.first, kv.first);
    std::sort(order.rbegin(), order.rend());
    std::set<void*> a, b, un;
    uint64_t da = 0, db = 0;
    for (auto& o : order) {
        auto& m = mats[o.second];
        for (void* t : m.second) un.insert(t);
        // put the material where it adds fewer new texture bytes, keeping the draw counts within 60/40
        uint64_t addA = 0, addB = 0;
        for (void* t : m.second) { if (!a.count(t)) addA += g_res[t].bytes; if (!b.count(t)) addB += g_res[t].bytes; }
        const bool toA = (da + o.first) * 10 <= (da + db + o.first) * 6 && (addA <= addB || (db + o.first) * 10 > (da + db + o.first) * 6);
        if (toA) { da += o.first; a.insert(m.second.begin(), m.second.end()); } else { db += o.first; b.insert(m.second.begin(), m.second.end()); }
    }
    uint64_t ba = 0, bb = 0, bu = 0;
    for (void* t : a) ba += g_res[t].bytes;
    for (void* t : b) bb += g_res[t].bytes;
    for (void* t : un) bu += g_res[t].bytes;
    std::fprintf(f, "\n2-way split of the screen-size passes by material (greedy): %zu materials, draws %llu / %llu, textures needed by card A %s, card B %s, together %s, union %s -> duplication factor %.2f\n",
                 order.size(), (unsigned long long)da, (unsigned long long)db, mb(ba).c_str(), mb(bb).c_str(), mb(ba + bb).c_str(), mb(bu).c_str(), bu ? static_cast<double>(ba + bb) / static_cast<double>(bu) : 0.0);
    std::fclose(f);
}

void installCtx(ID3D11DeviceContext* ctx);
HRESULT STDMETHODCALLTYPE hCtxQI(ID3D11DeviceContext* c, REFIID riid, void** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, REFIID, void**)>(ctxOrig(c, 0))(c, riid, out);
    HIT(0);
    if (SUCCEEDED(hr) && out && *out && *out != static_cast<void*>(c)) installCtx(static_cast<ID3D11DeviceContext*>(*out));
    return hr;
}
void STDMETHODCALLTYPE hGetImm(ID3D11Device* d, ID3D11DeviceContext** out) {
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11DeviceContext**)>(g_oDev[40])(d, out);
    HIT(40);
    if (out && *out) installCtx(*out);
}
HRESULT STDMETHODCALLTYPE hCreateDeferred(ID3D11Device* d, UINT f, ID3D11DeviceContext** out) {
    HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, ID3D11DeviceContext**)>(g_oDev[27])(d, f, out);
    HIT(27);
    if (SUCCEEDED(hr) && out && *out) installCtx(*out);
    return hr;
}
std::set<void*> g_patchedVt;
int g_hitDraw = 0;
// The game's context object gets its OWN copy of the vtable (taken now, so it already contains whatever other hookers put there)
// and its vtable pointer is switched to the copy. Entries other hookers write later into the old table are no longer used by this
// object, so there is no fight over the same memory; their existing hooks stay in the chain because the copy keeps them as "originals".
std::vector<std::pair<void*, void**>> g_ctxObjs;   // object -> our vtable copy
int installCtxSlots(void* ctxObj) {
    int ok = 0;
    struct S { int i; void* h; };
    const S cs[] = {{0, (void*)&hCtxQI}, {8, (void*)&hPsSrv}, {12, (void*)&hDrawIndexed}, {13, (void*)&hDraw}, {18, (void*)&hVb}, {19, (void*)&hIb}, {20, (void*)&hDrawIdxInst}, {21, (void*)&hDrawInst},
                    {25, (void*)&hVsSrv}, {33, (void*)&hOmRt}, {34, (void*)&hOmRtUav}, {39, (void*)&hDrawIdxInstInd}, {40, (void*)&hDrawInstInd}, {41, (void*)&hDispatch}, {42, (void*)&hDispatchInd},
                    {46, (void*)&hCopySub}, {47, (void*)&hCopyRes}, {48, (void*)&hUpdate}, {67, (void*)&hCsSrv}};
    void** old = *reinterpret_cast<void***>(ctxObj);
    void** nv = new void*[200];
    std::memcpy(nv, old, 200 * sizeof(void*));   // the real tables are at least this large (ID3D11DeviceContext4 has about 150 entries)
    AcquireSRWLockExclusive(&g_vtLock);
    VtOrig& vo = g_vtOrig[nv];
    for (const S& s : cs) { vo.f[s.i] = nv[s.i]; nv[s.i] = s.h; ++ok; }
    ReleaseSRWLockExclusive(&g_vtLock);
    *reinterpret_cast<void***>(ctxObj) = nv;
    EnterCriticalSection(&g_cs);
    g_ctxObjs.emplace_back(ctxObj, nv);
    LeaveCriticalSection(&g_cs);
    return ok;
}
void installCtx(ID3D11DeviceContext* ctx) {
    EnterCriticalSection(&g_cs);
    const bool isNew = g_patchedVt.insert(static_cast<void*>(ctx)).second;
    LeaveCriticalSection(&g_cs);
    if (!isNew) return;
    const int ok = installCtxSlots(ctx);
    logf("context interface %p: own vtable copy, %d hooks", static_cast<void*>(ctx), ok);
}
void installFor(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    EnterCriticalSection(&g_cs);
    void** cvt = *reinterpret_cast<void***>(ctx);
    void** dvt = *reinterpret_cast<void***>(dev);
    const bool newCtx = g_patchedVt.insert(static_cast<void*>(ctx)).second, newDev = g_patchedVt.insert(dvt).second;
    LeaveCriticalSection(&g_cs);
    logf("device %p vtable %p (%s), context %p vtable %p (%s)", static_cast<void*>(dev), static_cast<void*>(dvt), newDev ? "new" : "known", static_cast<void*>(ctx), static_cast<void*>(cvt), newCtx ? "new" : "known");
    int ok = 0;
    struct S { int i; void* h; };
    if (newCtx) ok += installCtxSlots(ctx);
    if (newDev) {
        void** dv = dvt;
        const S ds[] = {{27, (void*)&hCreateDeferred}, {40, (void*)&hGetImm}, {3, (void*)&hCreateBuffer}, {5, (void*)&hCreateTex2D}, {6, (void*)&hCreateTex3D},
                        {7, (void*)&hCreateView<7, 1, D3D11_SHADER_RESOURCE_VIEW_DESC, ID3D11ShaderResourceView>},
                        {8, (void*)&hCreateView<8, 2, D3D11_UNORDERED_ACCESS_VIEW_DESC, ID3D11UnorderedAccessView>},
                        {9, (void*)&hCreateView<9, 3, D3D11_RENDER_TARGET_VIEW_DESC, ID3D11RenderTargetView>},
                        {10, (void*)&hCreateView<10, 4, D3D11_DEPTH_STENCIL_VIEW_DESC, ID3D11DepthStencilView>}};
        for (const S& s : ds) if (patch(&dv[s.i], s.h, &g_oDev[s.i])) ++ok;
    }
    logf("hooks installed: %d", ok);
}

// the game's own device: redirect its D3D11CreateDevice / D3D11CreateDeviceAndSwapChain imports
using CreateDevFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using CreateDevSwFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
CreateDevFn g_oCreateDev = nullptr;
CreateDevSwFn g_oCreateDevSw = nullptr;
HRESULT WINAPI hCreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE m, UINT f, const D3D_FEATURE_LEVEL* fl, UINT nfl, UINT sdk, ID3D11Device** dev, D3D_FEATURE_LEVEL* ofl, ID3D11DeviceContext** ctx) {
    HRESULT hr = g_oCreateDev(a, t, m, f, fl, nfl, sdk, dev, ofl, ctx);
    logf("game called D3D11CreateDevice: flags 0x%x hr 0x%08lx", f, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr) && dev && *dev && ctx && *ctx) installFor(*dev, *ctx);
    return hr;
}
HRESULT WINAPI hCreateDeviceSw(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE m, UINT f, const D3D_FEATURE_LEVEL* fl, UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc, ID3D11Device** dev, D3D_FEATURE_LEVEL* ofl, ID3D11DeviceContext** ctx) {
    HRESULT hr = g_oCreateDevSw(a, t, m, f, fl, nfl, sdk, sd, sc, dev, ofl, ctx);
    logf("game called D3D11CreateDeviceAndSwapChain: flags 0x%x hr 0x%08lx", f, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr) && dev && *dev && ctx && *ctx) installFor(*dev, *ctx);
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
            return patch(reinterpret_cast<void**>(&ft->u1.Function), hook, orig);
        }
    }
    return false;
}

int g_repatched = 0;
void repatchAll() {   // only reports: does an object still use our vtable copy?
    EnterCriticalSection(&g_cs);
    for (auto& kv : g_ctxObjs) if (*reinterpret_cast<void***>(kv.first) != kv.second) ++g_repatched;
    LeaveCriticalSection(&g_cs);
}

FARPROC(WINAPI* g_oGetProc)(HMODULE, LPCSTR) = nullptr;
FARPROC WINAPI hGetProcAddress(HMODULE m, LPCSTR name) {
    FARPROC r = g_oGetProc(m, name);
    if (r && reinterpret_cast<uintptr_t>(name) > 0xFFFF) {
        if (!std::strcmp(name, "D3D11CreateDevice") && r != reinterpret_cast<FARPROC>(&hCreateDevice)) { g_oCreateDev = reinterpret_cast<CreateDevFn>(r); logf("GetProcAddress(D3D11CreateDevice) redirected"); return reinterpret_cast<FARPROC>(&hCreateDevice); }
        if (!std::strcmp(name, "D3D11CreateDeviceAndSwapChain") && r != reinterpret_cast<FARPROC>(&hCreateDeviceSw)) { g_oCreateDevSw = reinterpret_cast<CreateDevSwFn>(r); logf("GetProcAddress(D3D11CreateDeviceAndSwapChain) redirected"); return reinterpret_cast<FARPROC>(&hCreateDeviceSw); }
    }
    return r;
}
// UnityPlayer.dll is loaded after this DLL (it imports winmm.dll): wait for it, then patch its GetProcAddress import
DWORD WINAPI unityThread(LPVOID) {
    logf("unityThread started");
    for (int i = 0; i < 6000; ++i) {
        HMODULE u = GetModuleHandleW(L"UnityPlayer.dll");
        if (u) {
            logf("UnityPlayer.dll found at %p", static_cast<void*>(u));
            Sleep(300);   // let the loader finish binding the imports of UnityPlayer.dll first
            void* o = nullptr;
            if (patchImport(u, "KERNEL32.dll", "GetProcAddress", reinterpret_cast<void*>(&hGetProcAddress), &o)) { g_oGetProc = reinterpret_cast<decltype(g_oGetProc)>(o); logf("UnityPlayer.dll: GetProcAddress import redirected"); }
            else logf("UnityPlayer.dll: GetProcAddress import not found");
            return 0;
        }
        Sleep(10);
    }
    return 0;
}

DWORD WINAPI initThread(LPVOID) {
    wchar_t base[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::wstring dir = std::wstring(base) + L"\\CrossFireReborn";
    CreateDirectoryW(dir.c_str(), nullptr);
    g_log = _wfopen((dir + L"\\dx11_layer.log").c_str(), L"w");
    char e[32];
    if (GetEnvironmentVariableA("CFR_DX11_WINDOW_MS", e, sizeof(e))) { long v = std::atol(e); if (v >= 5 && v <= 5000) g_windowMs = static_cast<DWORD>(v); }
    g_trigger = dir + L"\\dx11_trace_now.txt";
    if (HANDLE ut = CreateThread(nullptr, 0, unityThread, nullptr, 0, nullptr)) CloseHandle(ut);
    logf("Dx11Trace loaded, window %lu ms, trigger file %ls", static_cast<unsigned long>(g_windowMs), g_trigger.c_str());
    for (int i = 0; i < 600 && !(GetModuleHandleW(L"d3d11.dll") && GetModuleHandleW(L"dxgi.dll")); ++i) Sleep(100);
    if (!GetModuleHandleW(L"d3d11.dll")) { logf("d3d11.dll never loaded (not a D3D11 program?)"); return 0; }
    Sleep(500);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CfrDx11Dummy";
    RegisterClassW(&wc);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) { logf("dummy device failed 0x%08lx", static_cast<unsigned long>(hr)); return 0; }
    installFor(dev, ctx);
    ctx->Release(); dev->Release(); DestroyWindow(hw);
    const ULONGLONG start = GetTickCount64();
    LONG prevDraws = 0;
    for (int i = 0; i < 40000 && !g_done; ++i) {
        Sleep(1000);
        repatchAll();
        const LONG draws = g_hits[12] + g_hits[13] + g_hits[20] + g_hits[21];
        // automatic trigger: after 90 s in the program and at least 3000 draws in the last second (a scene is being drawn)
        if (!g_active && !g_autoGo && GetTickCount64() - start > 90000 && GetTickCount64() >= g_nextAuto && draws - prevDraws > 1500) { g_autoGo = 1; logf("scene detected (%ld draws in the last second): tracing", draws - prevDraws); }
        prevDraws = draws;
        if (i % 5 == 0)
            logf("hits: PSSRV %ld VSSRV %ld OMRT %ld VB %ld IB %ld Draw %ld DrawIdx %ld DrawInst %ld DrawIdxInst %ld Dispatch %ld | re-patched %d",
                 g_hits[8], g_hits[25], g_hits[33], g_hits[18], g_hits[19], g_hits[13], g_hits[12], g_hits[21], g_hits[20], g_hits[41], g_repatched);
    }
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_cs);
        patchImport(GetModuleHandleW(nullptr), "d3d11.dll", "D3D11CreateDevice", reinterpret_cast<void*>(&hCreateDevice), reinterpret_cast<void**>(&g_oCreateDev));
        patchImport(GetModuleHandleW(nullptr), "d3d11.dll", "D3D11CreateDeviceAndSwapChain", reinterpret_cast<void*>(&hCreateDeviceSw), reinterpret_cast<void**>(&g_oCreateDevSw));
        if (HANDLE t = CreateThread(nullptr, 0, initThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
