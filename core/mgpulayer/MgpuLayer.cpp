// CrossFire Reborn - multi-GPU layer, step 2: lock-step replay on the second node.
//
// A DLL injected into an UNCHANGED single-GPU DX12 program (early-bird APC from CrossFireLayerRun.exe). It redirects
// D3D12CreateDevice through the main module's import table, then patches the shared device / queue / allocator / list /
// resource vtables once the first 2-node device exists. The program keeps working with its own (node 0) objects; every
// call is forwarded to them first and unchanged. In addition the layer keeps a "shadow" of every object on node 1 and
// replays the program's calls into the shadows, translating every object, GPU address and descriptor handle:
//   resources, heaps, root signatures, pipeline states, descriptor heaps (+ every view written / copied into them),
//   query heaps, fences, command allocators, command lists, queues.
// CPU-written (upload) data is copied into the shadow when the program unmaps it. A queue Signal is mirrored on the
// shadow queue and the real queue waits for it, so the program's own fence wait also covers node 1.
// Check: whenever the program maps a readback buffer, the layer maps the shadow readback buffer too and compares the
// bytes (node 1 rendered the same frame, so they must match).
//
// Not covered (listed in docs/MGPU_LAYER_DESIGN.md): placed/reserved resources and heaps, bundles, ExecuteIndirect,
// UAV clears, copy/compute-only queues' cross-queue waits, swap chain on node 1, resource release, anything that is
// not used by CrossFireDx12SceneM3. Report: %LOCALAPPDATA%\CrossFireReborn\mgpu_layer.log
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <vector>

namespace {

CRITICAL_SECTION g_cs;
bool g_csInit = false;
LARGE_INTEGER g_qpcFreq;
double nowMs() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return 1000.0 * static_cast<double>(t.QuadPart) / static_cast<double>(g_qpcFreq.QuadPart);
}

void logLine(const char* fmt, ...) {
    wchar_t path[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (!n || n > MAX_PATH - 40) return;
    std::wstring dir = std::wstring(path) + L"\\CrossFireReborn";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring file = dir + L"\\mgpu_layer.log";
    FILE* f = _wfopen(file.c_str(), L"ab");
    if (!f) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::fprintf(f, "[%02d:%02d:%02d.%03d] [PID %lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fclose(f);
}

// ------------------------------------------------------------------ state
struct Stat { long long n = 0, mirrored = 0, failed = 0; double ms = 0; };
Stat g_sQueue, g_sAlloc, g_sList, g_sRes, g_sResUp, g_sResRb, g_sHeap, g_sPso, g_sRs, g_sFence, g_sQh;
long long g_views = 0, g_copyDesc = 0, g_listCalls = 0, g_execCalls = 0, g_execShadowLists = 0, g_signals = 0;
long long g_vaMiss = 0, g_handleMiss = 0, g_resLazy = 0, g_resLazyFail = 0, g_noShadowList = 0;
unsigned long long g_upBytes = 0, g_upSyncs = 0, g_persistSyncs = 0, g_persistBytes = 0;
long long g_cmpCount = 0, g_cmpBig = 0;
unsigned long long g_cmpBytes = 0, g_cmpDiff = 0, g_cmpDiffBig = 0;
int g_cmpMax = 0;
long long g_devices = 0;
bool g_twoNode = false;
bool g_vtablesPatched = false;
UINT g_nodeCount = 1;
ID3D12Device* g_dev = nullptr;   // the first device with two nodes (not AddRef'd; the program keeps it alive)
IDXGIAdapter3* g_adapter3 = nullptr;
DXGI_QUERY_VIDEO_MEMORY_INFO g_vmem0{}, g_vmem1{};
bool g_vmemOk = false;

// ---- step 3: split-frame rendering (CFR_SFR=1). Screen-sized passes: node 0 draws the rows above g_splitY, node 1 the
// rows from g_splitY down (scissor rectangles), everything else is replayed in full on both nodes. After the frame node 1
// copies its rows of the swap chain buffer through a copy queue into a buffer node 0 can see, and node 0 copies them
// into the real swap chain buffer before the program presents.
bool g_sfr = false, g_sfrVerify = false;
double g_splitFrac = 0.5;
UINT g_scrW = 0, g_scrH = 0, g_scrFmt = 0, g_splitY = 0;
std::unordered_set<void*> g_backbuffers;            // real swap chain buffers (found when their shadow is made)
ID3D12Resource* volatile g_frameBb = nullptr;       // the buffer the program just moved from render target to present / copy source
volatile bool g_captureFlag = false;                // the program copies a back buffer into a readback buffer this frame
ID3D12CommandQueue* g_realQ = nullptr;              // the first direct queue (the program's) and its node-1 shadow
ID3D12CommandQueue* g_shadowQ = nullptr;
struct XSlot {
    ID3D12CommandAllocator *xal = nullptr, *mal = nullptr;
    ID3D12GraphicsCommandList *xl = nullptr, *ml = nullptr;
    ID3D12Resource *remote = nullptr, *verify = nullptr;
    UINT64 fence = 0;
    bool capture = false;
    // step 3b: GPU timing of this frame on each node (timestamps before / after the program's lists)
    ID3D12CommandAllocator *tal0 = nullptr, *tal1 = nullptr;
    ID3D12GraphicsCommandList *tb0 = nullptr, *te0 = nullptr, *tb1 = nullptr, *te1 = nullptr;
    bool timed = false;
    UINT splitY = 0;   // the split row this frame was recorded with
};
constexpr int kXSlots = 3;
XSlot g_xs[kXSlots];
ID3D12CommandQueue* g_xq = nullptr;                 // node 1 copy queue
ID3D12Fence *g_sfF = nullptr, *g_xfF = nullptr;
UINT64 g_sfV = 0;
int g_lastCaptureSlot = -1;
bool g_sfrReady = false, g_sfrFailed = false;
long long g_sfrFrames = 0;
double g_sfrSetupMs = 0;
UINT g_xPitch = 0;
// step 3b: dynamic balancing of the split row from the nodes' measured GPU time
bool g_dyn = true;
ID3D12QueryHeap *g_qh0 = nullptr, *g_qh1 = nullptr;
ID3D12Resource *g_rb0 = nullptr, *g_rb1 = nullptr;
const UINT64 *g_rb0p = nullptr, *g_rb1p = nullptr;
UINT64 g_freq0 = 0, g_freq1 = 0;
double g_ema0 = 0, g_ema1 = 0, g_sumT0 = 0, g_sumT1 = 0;
long long g_timedFrames = 0, g_balMoves = 0, g_balLog = 0;
UINT g_splitMinY = 0, g_splitMaxY = 0;
thread_local bool tl_vpScreen = false, tl_haveScissor = false;
thread_local D3D12_RECT tl_scissor{};

struct HeapRec { UINT64 cpu, gpu, scpu, sgpu; UINT n, inc; };
struct VaRec { UINT64 size, shadow; };
struct ResInfo { D3D12_HEAP_TYPE type; UINT64 width; void* mapped; bool unmapped; void* smapped; };

std::unordered_map<void*, void*> g_pair;           // real object -> shadow object (one reference kept)
std::vector<HeapRec> g_heaps;                       // descriptor heaps, newest last
std::map<UINT64, VaRec> g_va;                       // real buffer VA -> shadow
std::unordered_map<void*, ResInfo> g_info;          // real resource -> info

struct Lock { Lock() { EnterCriticalSection(&g_cs); } ~Lock() { LeaveCriticalSection(&g_cs); } };

void* findPair(void* real) {
    if (!real) return nullptr;
    Lock l;
    auto it = g_pair.find(real);
    return it == g_pair.end() ? nullptr : it->second;
}
void setPair(void* real, void* shadow) {
    Lock l;
    if (shadow) g_pair[real] = shadow; else g_pair.erase(real);
}

// ------------------------------------------------------------------ original function pointers
using CreateQueueFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using CreateAllocFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateGpsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using CreateCpsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CreateListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using CreateDescHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using CreateRsFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateCbvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateSrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateUavFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateDsvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateSamplerFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDescSimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using CreateQueryHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_QUERY_HEAP_DESC*, REFIID, void**);
using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using QSignalFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
using QWaitFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
using AllocResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandAllocator*);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*);

CreateQueueFn g_oQueue; CreateAllocFn g_oAlloc; CreateGpsoFn g_oGpso; CreateCpsoFn g_oCpso; CreateListFn g_oList;
CreateDescHeapFn g_oDescHeap; CreateRsFn g_oRs; CreateCbvFn g_oCbv; CreateSrvFn g_oSrv; CreateUavFn g_oUav; CreateRtvFn g_oRtv;
CreateDsvFn g_oDsv; CreateSamplerFn g_oSampler; CopyDescFn g_oCopyDesc; CopyDescSimpleFn g_oCopySimple;
CreateCommittedFn g_oCommitted; CreateFenceFn g_oFence; CreateQueryHeapFn g_oQh; CreateDeviceFn g_oCreateDevice;
ExecFn g_oExec; QSignalFn g_oSignal; QWaitFn g_oWait; AllocResetFn g_oAllocReset; MapFn g_oMap; UnmapFn g_oUnmap;

bool patchSlot(void** slot, void* hook, void** orig) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *orig = *slot;
    *slot = hook;
    DWORD tmp = 0;
    VirtualProtect(slot, sizeof(void*), old, &tmp);
    return true;
}

bool active() { return g_twoNode && g_dev; }

// ------------------------------------------------------------------ translation helpers
ID3D12Resource* shadowOfResource(ID3D12Resource* r);

UINT64 tVa(UINT64 va) {
    if (!va) return 0;
    Lock l;
    auto it = g_va.upper_bound(va);
    if (it != g_va.begin()) {
        --it;
        if (va < it->first + it->second.size) return it->second.shadow + (va - it->first);
    }
    g_vaMiss++;
    return va;
}

D3D12_CPU_DESCRIPTOR_HANDLE tCpu(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    Lock l;
    for (size_t i = g_heaps.size(); i-- > 0;) {
        const HeapRec& r = g_heaps[i];
        if (h.ptr >= r.cpu && h.ptr < r.cpu + static_cast<UINT64>(r.n) * r.inc) return {static_cast<SIZE_T>(r.scpu + (h.ptr - r.cpu))};
    }
    g_handleMiss++;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE tGpu(D3D12_GPU_DESCRIPTOR_HANDLE h) {
    Lock l;
    for (size_t i = g_heaps.size(); i-- > 0;) {
        const HeapRec& r = g_heaps[i];
        if (r.gpu && h.ptr >= r.gpu && h.ptr < r.gpu + static_cast<UINT64>(r.n) * r.inc) return {r.sgpu + (h.ptr - r.gpu)};
    }
    g_handleMiss++;
    return h;
}

ID3D12Resource* tRes(ID3D12Resource* r) {
    if (!r) return nullptr;
    void* s = findPair(r);
    if (s) return static_cast<ID3D12Resource*>(s);
    return shadowOfResource(r);
}

void recordBufferVa(ID3D12Resource* real, ID3D12Resource* shadow, UINT64 width) {
    Lock l;
    g_va[real->GetGPUVirtualAddress()] = {width, shadow->GetGPUVirtualAddress()};
}

// A resource the program did not create through CreateCommittedResource (a swap chain buffer, ...): build its shadow now.
ID3D12Resource* shadowOfResource(ID3D12Resource* r) {
    if (!active()) return nullptr;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS fl = D3D12_HEAP_FLAG_NONE;
    if (FAILED(r->GetHeapProperties(&hp, &fl))) {
        hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        fl = D3D12_HEAP_FLAG_NONE;
    }
    hp.CreationNodeMask = 2;
    hp.VisibleNodeMask = 2;
    fl = D3D12_HEAP_FLAG_NONE;   // swap chain buffers report display/shared flags that a plain shadow must not carry
    void* s = nullptr;
    D3D12_RESOURCE_STATES st = hp.Type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : (hp.Type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON);
    HRESULT hr = g_oCommitted(g_dev, &hp, fl, &d, st, nullptr, __uuidof(ID3D12Resource), &s);
    if (FAILED(hr) || !s) {
        g_resLazyFail++;
        if (g_resLazyFail <= 6) logLine("lazy shadow failed hr=0x%08lx: dim %d %llux%u fmt %d flags 0x%x heap type %d", static_cast<unsigned long>(hr), static_cast<int>(d.Dimension), static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format), static_cast<unsigned>(d.Flags), static_cast<int>(hp.Type));
        return nullptr;
    }
    g_resLazy++;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && !g_scrW) {
        g_scrW = static_cast<UINT>(d.Width);
        g_scrH = d.Height;
        g_scrFmt = static_cast<UINT>(d.Format);
        g_splitY = static_cast<UINT>(static_cast<double>(g_scrH) * g_splitFrac);
    }
    { Lock l; g_backbuffers.insert(r); }
    setPair(r, s);
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) recordBufferVa(r, static_cast<ID3D12Resource*>(s), d.Width);
    return static_cast<ID3D12Resource*>(s);
}

bool twoNodes(ID3D12Device* d) { return d->GetNodeCount() >= 2; }

// ------------------------------------------------------------------ device hooks
void patchQueueVtable(ID3D12CommandQueue* q);
void patchListVtable(ID3D12GraphicsCommandList* l);
void patchAllocVtable(ID3D12CommandAllocator* a);
void patchResourceVtable(ID3D12Resource* r);

HRESULT STDMETHODCALLTYPE hookQueue(ID3D12Device* d, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = g_oQueue(d, desc, riid, out);
    g_sQueue.n++;
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12CommandQueue* q = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q))) && q) { patchQueueVtable(q); q->Release(); }
        if (desc && twoNodes(d) && (desc->NodeMask == 0 || desc->NodeMask == 1)) {
            D3D12_COMMAND_QUEUE_DESC sd = *desc;
            sd.NodeMask = 2;
            void* s = nullptr;
            double t0 = nowMs();
            HRESULT h2 = g_oQueue(d, &sd, riid, &s);
            g_sQueue.ms += nowMs() - t0;
            if (SUCCEEDED(h2) && s) {
                setPair(*out, s);
                g_sQueue.mirrored++;
                if (!g_realQ && desc->Type == D3D12_COMMAND_LIST_TYPE_DIRECT) { g_realQ = static_cast<ID3D12CommandQueue*>(*out); g_shadowQ = static_cast<ID3D12CommandQueue*>(s); }
            } else {
                g_sQueue.failed++;
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookAlloc(ID3D12Device* d, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** out) {
    HRESULT hr = g_oAlloc(d, type, riid, out);
    g_sAlloc.n++;
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12CommandAllocator* a = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&a))) && a) { patchAllocVtable(a); a->Release(); }
        if (twoNodes(d)) {
            void* s = nullptr;
            double t0 = nowMs();
            HRESULT h2 = g_oAlloc(d, type, riid, &s);
            g_sAlloc.ms += nowMs() - t0;
            if (SUCCEEDED(h2) && s) { setPair(*out, s); g_sAlloc.mirrored++; } else g_sAlloc.failed++;
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookRs(ID3D12Device* d, UINT nodeMask, const void* blob, SIZE_T len, REFIID riid, void** out) {
    HRESULT hr = g_oRs(d, nodeMask, blob, len, riid, out);
    g_sRs.n++;
    if (SUCCEEDED(hr) && out && *out && twoNodes(d) && (nodeMask == 0 || nodeMask == 1)) {
        void* s = nullptr;
        if (SUCCEEDED(g_oRs(d, 2, blob, len, riid, &s)) && s) { setPair(*out, s); g_sRs.mirrored++; } else { setPair(*out, nullptr); g_sRs.failed++; }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookGpso(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = g_oGpso(d, desc, riid, out);
    g_sPso.n++;
    if (SUCCEEDED(hr) && out && *out && desc && twoNodes(d)) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC sd = *desc;
        sd.pRootSignature = static_cast<ID3D12RootSignature*>(findPair(desc->pRootSignature));
        sd.NodeMask = 2;
        void* s = nullptr;
        double t0 = nowMs();
        HRESULT h2 = sd.pRootSignature ? g_oGpso(d, &sd, riid, &s) : E_FAIL;
        g_sPso.ms += nowMs() - t0;
        if (SUCCEEDED(h2) && s) { setPair(*out, s); g_sPso.mirrored++; } else { setPair(*out, nullptr); g_sPso.failed++; }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookCpso(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = g_oCpso(d, desc, riid, out);
    g_sPso.n++;
    if (SUCCEEDED(hr) && out && *out && desc && twoNodes(d)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC sd = *desc;
        sd.pRootSignature = static_cast<ID3D12RootSignature*>(findPair(desc->pRootSignature));
        sd.NodeMask = 2;
        void* s = nullptr;
        double t0 = nowMs();
        HRESULT h2 = sd.pRootSignature ? g_oCpso(d, &sd, riid, &s) : E_FAIL;
        g_sPso.ms += nowMs() - t0;
        if (SUCCEEDED(h2) && s) { setPair(*out, s); g_sPso.mirrored++; } else { setPair(*out, nullptr); g_sPso.failed++; }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookList(ID3D12Device* d, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* al, ID3D12PipelineState* pso, REFIID riid, void** out) {
    HRESULT hr = g_oList(d, nodeMask, type, al, pso, riid, out);
    g_sList.n++;
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12GraphicsCommandList* gl = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&gl))) && gl) { patchListVtable(gl); gl->Release(); }
        if (twoNodes(d) && (nodeMask == 0 || nodeMask == 1)) {
            ID3D12CommandAllocator* sal = static_cast<ID3D12CommandAllocator*>(findPair(al));
            ID3D12PipelineState* spso = static_cast<ID3D12PipelineState*>(findPair(pso));
            void* s = nullptr;
            double t0 = nowMs();
            HRESULT h2 = sal ? g_oList(d, 2, type, sal, spso, riid, &s) : E_FAIL;
            g_sList.ms += nowMs() - t0;
            if (SUCCEEDED(h2) && s) { setPair(*out, s); g_sList.mirrored++; } else g_sList.failed++;
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookDescHeap(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = g_oDescHeap(d, desc, riid, out);
    g_sHeap.n++;
    if (SUCCEEDED(hr) && out && *out && desc && twoNodes(d) && (desc->NodeMask == 0 || desc->NodeMask == 1)) {
        D3D12_DESCRIPTOR_HEAP_DESC sd = *desc;
        sd.NodeMask = 2;
        void* s = nullptr;
        double t0 = nowMs();
        HRESULT h2 = g_oDescHeap(d, &sd, riid, &s);
        g_sHeap.ms += nowMs() - t0;
        if (SUCCEEDED(h2) && s) {
            ID3D12DescriptorHeap* rh = static_cast<ID3D12DescriptorHeap*>(*out);
            ID3D12DescriptorHeap* sh = static_cast<ID3D12DescriptorHeap*>(s);
            HeapRec r{};
            r.cpu = rh->GetCPUDescriptorHandleForHeapStart().ptr;
            r.scpu = sh->GetCPUDescriptorHandleForHeapStart().ptr;
            if (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
                r.gpu = rh->GetGPUDescriptorHandleForHeapStart().ptr;
                r.sgpu = sh->GetGPUDescriptorHandleForHeapStart().ptr;
            }
            r.n = desc->NumDescriptors;
            r.inc = d->GetDescriptorHandleIncrementSize(desc->Type);
            Lock l;
            g_heaps.push_back(r);
            g_pair[*out] = s;
            g_sHeap.mirrored++;
        } else {
            g_sHeap.failed++;
        }
    }
    return hr;
}

void STDMETHODCALLTYPE hookCbv(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_oCbv(d, desc, h);
    if (!active() || !desc) return;
    D3D12_CONSTANT_BUFFER_VIEW_DESC sd = *desc;
    sd.BufferLocation = tVa(desc->BufferLocation);
    g_oCbv(d, &sd, tCpu(h));
    g_views++;
}
void STDMETHODCALLTYPE hookSrv(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_oSrv(d, r, desc, h);
    if (!active()) return;
    g_oSrv(d, tRes(r), desc, tCpu(h));
    g_views++;
}
void STDMETHODCALLTYPE hookUav(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* c, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_oUav(d, r, c, desc, h);
    if (!active()) return;
    g_oUav(d, tRes(r), tRes(c), desc, tCpu(h));
    g_views++;
}
void STDMETHODCALLTYPE hookRtv(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_oRtv(d, r, desc, h);
    if (!active()) return;
    g_oRtv(d, tRes(r), desc, tCpu(h));
    g_views++;
}
void STDMETHODCALLTYPE hookDsv(ID3D12Device* d, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_oDsv(d, r, desc, h);
    if (!active()) return;
    g_oDsv(d, tRes(r), desc, tCpu(h));
    g_views++;
}
void STDMETHODCALLTYPE hookSampler(ID3D12Device* d, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_oSampler(d, desc, h);
    if (!active()) return;
    g_oSampler(d, desc, tCpu(h));
    g_views++;
}
void STDMETHODCALLTYPE hookCopyDescSimple(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    g_oCopySimple(d, n, dst, src, t);
    if (!active()) return;
    g_oCopySimple(d, n, tCpu(dst), tCpu(src), t);
    g_copyDesc++;
}
void STDMETHODCALLTYPE hookCopyDesc(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    g_oCopyDesc(d, nd, ds, dsz, ns, ss, ssz, t);
    if (!active()) return;
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> td(nd), ts(ns);
    for (UINT i = 0; i < nd; ++i) td[i] = tCpu(ds[i]);
    for (UINT i = 0; i < ns; ++i) ts[i] = tCpu(ss[i]);
    g_oCopyDesc(d, nd, td.data(), dsz, ns, ts.data(), ssz, t);
    g_copyDesc++;
}

HRESULT STDMETHODCALLTYPE hookCommitted(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS fl, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    HRESULT hr = g_oCommitted(d, hp, fl, rd, st, cv, riid, out);
    g_sRes.n++;
    if (FAILED(hr)) logLine("program's CreateCommittedResource failed hr=0x%08lx: dim %d %llux%u fmt %d flags 0x%x state 0x%x heap type %d", static_cast<unsigned long>(hr), rd ? static_cast<int>(rd->Dimension) : -1, rd ? static_cast<unsigned long long>(rd->Width) : 0ULL, rd ? rd->Height : 0, rd ? static_cast<int>(rd->Format) : 0, rd ? static_cast<unsigned>(rd->Flags) : 0, static_cast<unsigned>(st), hp ? static_cast<int>(hp->Type) : -1);
    if (SUCCEEDED(hr) && out && *out && hp && rd) {
        ID3D12Resource* rr = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(ID3D12Resource), reinterpret_cast<void**>(&rr))) && rr) { patchResourceVtable(rr); rr->Release(); }
        {
            Lock l;
            g_info[*out] = {hp->Type, rd->Width, nullptr, false, nullptr};
        }
        if (twoNodes(d) && (hp->CreationNodeMask == 0 || hp->CreationNodeMask == 1) && !(fl & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER))) {
            D3D12_HEAP_PROPERTIES sp = *hp;
            sp.CreationNodeMask = 2;
            sp.VisibleNodeMask = 2;
            void* s = nullptr;
            double t0 = nowMs();
            HRESULT h2 = g_oCommitted(d, &sp, fl, rd, st, cv, riid, &s);
            g_sRes.ms += nowMs() - t0;
            Stat& cls = hp->Type == D3D12_HEAP_TYPE_UPLOAD ? g_sResUp : (hp->Type == D3D12_HEAP_TYPE_READBACK ? g_sResRb : g_sRes);
            if (&cls != &g_sRes) cls.n++;
            if (FAILED(h2) && cls.failed < 3) logLine("shadow resource failed hr=0x%08lx: dim %d %llux%u fmt %d flags 0x%x heap type %d", static_cast<unsigned long>(h2), static_cast<int>(rd->Dimension), static_cast<unsigned long long>(rd->Width), rd->Height, static_cast<int>(rd->Format), static_cast<unsigned>(rd->Flags), static_cast<int>(hp->Type));
            if (SUCCEEDED(h2) && s) {
                setPair(*out, s);
                cls.mirrored++;
                if (rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) recordBufferVa(static_cast<ID3D12Resource*>(*out), static_cast<ID3D12Resource*>(s), rd->Width);
            } else {
                setPair(*out, nullptr);
                cls.failed++;
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookFence(ID3D12Device* d, UINT64 init, D3D12_FENCE_FLAGS fl, REFIID riid, void** out) {
    HRESULT hr = g_oFence(d, init, fl, riid, out);
    g_sFence.n++;
    if (SUCCEEDED(hr) && out && *out && twoNodes(d)) {
        void* s = nullptr;
        if (SUCCEEDED(g_oFence(d, init, fl, riid, &s)) && s) { setPair(*out, s); g_sFence.mirrored++; } else g_sFence.failed++;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookQueryHeap(ID3D12Device* d, const D3D12_QUERY_HEAP_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = g_oQh(d, desc, riid, out);
    g_sQh.n++;
    if (SUCCEEDED(hr) && out && *out && desc && twoNodes(d)) {
        D3D12_QUERY_HEAP_DESC sd = *desc;
        sd.NodeMask = 2;
        void* s = nullptr;
        if (SUCCEEDED(g_oQh(d, &sd, riid, &s)) && s) { setPair(*out, s); g_sQh.mirrored++; } else g_sQh.failed++;
    }
    return hr;
}

// ------------------------------------------------------------------ queue / allocator / resource hooks
// Upload buffers the program keeps mapped (per-frame constants): their bytes are copied to node 1 before each submit.
// (A buffer that is mapped and unmapped is copied in hookUnmap instead.) Large buffers are skipped.
void syncPersistentUploads() {
    Lock l;
    for (auto& kv : g_info) {
        ResInfo& ri = kv.second;
        if (ri.type != D3D12_HEAP_TYPE_UPLOAD || !ri.mapped || ri.width > (8u << 20)) continue;
        auto pit = g_pair.find(kv.first);
        if (pit == g_pair.end()) continue;
        ID3D12Resource* sres = static_cast<ID3D12Resource*>(pit->second);
        if (!ri.smapped) {
            D3D12_RANGE none{0, 0};
            if (FAILED(g_oMap(sres, 0, &none, &ri.smapped))) { ri.smapped = nullptr; continue; }
        }
        std::memcpy(ri.smapped, ri.mapped, static_cast<size_t>(ri.width));
        g_persistSyncs++;
        g_persistBytes += ri.width;
    }
}

// ---- split-frame: set up once (first frame end), then per frame: node 1 exports its rows, node 0 imports them
bool sfrSetup() {
    if (g_sfrReady) return true;
    if (g_sfrFailed || !g_scrW || !g_realQ) return false;
    double t0 = nowMs();
    auto fail = [&](const char* what, HRESULT hr) { g_sfrFailed = true; logLine("split-frame setup failed at %s (hr=0x%08lx)", what, static_cast<unsigned long>(hr)); return false; };
    HRESULT hr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    qd.NodeMask = 2;
    void* o = nullptr;
    if (FAILED(hr = g_oQueue(g_dev, &qd, __uuidof(ID3D12CommandQueue), &o))) return fail("copy queue on node 1", hr);
    g_xq = static_cast<ID3D12CommandQueue*>(o);
    if (FAILED(hr = g_oFence(g_dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &o))) return fail("fence 1", hr);
    g_sfF = static_cast<ID3D12Fence*>(o);
    if (FAILED(hr = g_oFence(g_dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &o))) return fail("fence 2", hr);
    g_xfF = static_cast<ID3D12Fence*>(o);
    g_xPitch = ((g_scrW * 4u) + 255u) & ~255u;
    g_splitMinY = g_scrH * 15 / 100;
    g_splitMaxY = g_scrH * 85 / 100;
    const UINT rowsB = g_scrH - g_splitMinY;   // largest share node 1 can get
    if (g_dyn) {
        D3D12_QUERY_HEAP_DESC qd0{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, static_cast<UINT>(kXSlots * 2), 1};
        D3D12_QUERY_HEAP_DESC qd1{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, static_cast<UINT>(kXSlots * 2), 2};
        if (FAILED(hr = g_oQh(g_dev, &qd0, __uuidof(ID3D12QueryHeap), &o))) return fail("query heap node 0", hr);
        g_qh0 = static_cast<ID3D12QueryHeap*>(o);
        if (FAILED(hr = g_oQh(g_dev, &qd1, __uuidof(ID3D12QueryHeap), &o))) return fail("query heap node 1", hr);
        g_qh1 = static_cast<ID3D12QueryHeap*>(o);
        for (int nd = 0; nd < 2; ++nd) {
            D3D12_HEAP_PROPERTIES rp{};
            rp.Type = D3D12_HEAP_TYPE_READBACK;
            rp.CreationNodeMask = nd ? 2 : 1;
            rp.VisibleNodeMask = nd ? 2 : 1;
            D3D12_RESOURCE_DESC rd2{};
            rd2.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd2.Width = 256; rd2.Height = 1; rd2.DepthOrArraySize = 1; rd2.MipLevels = 1;
            rd2.Format = DXGI_FORMAT_UNKNOWN; rd2.SampleDesc.Count = 1; rd2.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(hr = g_oCommitted(g_dev, &rp, D3D12_HEAP_FLAG_NONE, &rd2, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &o))) return fail("timing readback", hr);
            void* mp = nullptr;
            if (FAILED(hr = static_cast<ID3D12Resource*>(o)->Map(0, nullptr, &mp))) return fail("timing readback map", hr);
            if (nd) { g_rb1 = static_cast<ID3D12Resource*>(o); g_rb1p = static_cast<const UINT64*>(mp); } else { g_rb0 = static_cast<ID3D12Resource*>(o); g_rb0p = static_cast<const UINT64*>(mp); }
        }
        g_realQ->GetTimestampFrequency(&g_freq0);
        g_shadowQ->GetTimestampFrequency(&g_freq1);
        if (!g_freq0 || !g_freq1) return fail("timestamp frequency", E_FAIL);
    }
    for (int i = 0; i < kXSlots; ++i) {
        XSlot& x = g_xs[i];
        if (FAILED(hr = g_oAlloc(g_dev, D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator), &o))) return fail("copy allocator", hr);
        x.xal = static_cast<ID3D12CommandAllocator*>(o);
        if (FAILED(hr = g_oList(g_dev, 2, D3D12_COMMAND_LIST_TYPE_COPY, x.xal, nullptr, __uuidof(ID3D12GraphicsCommandList), &o))) return fail("copy list", hr);
        x.xl = static_cast<ID3D12GraphicsCommandList*>(o);
        x.xl->Close();
        if (FAILED(hr = g_oAlloc(g_dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &o))) return fail("merge allocator", hr);
        x.mal = static_cast<ID3D12CommandAllocator*>(o);
        if (FAILED(hr = g_oList(g_dev, 1, D3D12_COMMAND_LIST_TYPE_DIRECT, x.mal, nullptr, __uuidof(ID3D12GraphicsCommandList), &o))) return fail("merge list", hr);
        x.ml = static_cast<ID3D12GraphicsCommandList*>(o);
        x.ml->Close();
        if (g_dyn) {
            for (int nd = 0; nd < 2; ++nd) {
                ID3D12CommandAllocator*& al = nd ? x.tal1 : x.tal0;
                if (FAILED(hr = g_oAlloc(g_dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &o))) return fail("timing allocator", hr);
                al = static_cast<ID3D12CommandAllocator*>(o);
                for (int k = 0; k < 2; ++k) {
                    if (FAILED(hr = g_oList(g_dev, nd ? 2 : 1, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), &o))) return fail("timing list", hr);
                    ID3D12GraphicsCommandList* tl = static_cast<ID3D12GraphicsCommandList*>(o);
                    tl->Close();
                    (nd ? (k ? x.te1 : x.tb1) : (k ? x.te0 : x.tb0)) = tl;
                }
            }
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1;
        hp.VisibleNodeMask = 3;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(g_xPitch) * rowsB;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(hr = g_oCommitted(g_dev, &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &o))) return fail("transfer buffer (node 0, visible to both)", hr);
        x.remote = static_cast<ID3D12Resource*>(o);
        if (g_sfrVerify) {
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            hp.CreationNodeMask = 1;
            hp.VisibleNodeMask = 1;
            bd.Width = static_cast<UINT64>(g_xPitch) * g_scrH;
            if (FAILED(hr = g_oCommitted(g_dev, &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &o))) return fail("verify readback", hr);
            x.verify = static_cast<ID3D12Resource*>(o);
        }
    }
    g_sfrReady = true;
    g_sfrSetupMs = nowMs() - t0;
    logLine("split-frame ready: screen %ux%u, node 0 rows 0..%u, node 1 rows %u..%u, transfer buffer %u KB per frame, setup %.1f ms", g_scrW, g_scrH, g_splitY, g_splitY, g_scrH, static_cast<unsigned>((static_cast<UINT64>(g_xPitch) * rowsB) >> 10), g_sfrSetupMs);
    return true;
}

void waitFence(ID3D12Fence* f, UINT64 v) {
    if (f->GetCompletedValue() >= v) return;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    f->SetEventOnCompletion(v, ev);
    WaitForSingleObject(ev, 10000);
    CloseHandle(ev);
}

// After the shadow lists ran on node 1: node 1's rows go to node 0's swap chain buffer. Queue order only, no CPU wait
// except to reuse a slot whose previous transfer may still be in flight.
// Called when the exec of the frame's list is about to be submitted: the slot is free, the timing of the frame that used
// it before is read, the split row for the NEXT frame is chosen, the four timestamp lists are recorded.
XSlot* sfrBegin(UINT64& v) {
    if (!sfrSetup()) return nullptr;
    v = ++g_sfV;
    XSlot& x = g_xs[v % kXSlots];
    waitFence(g_xfF, x.fence);
    x.splitY = g_splitY;   // this frame was recorded with the current split row
    if (g_dyn && x.timed) {
        const unsigned si = static_cast<unsigned>((v % kXSlots)) * 2;
        const double t0 = static_cast<double>(g_rb0p[si + 1] - g_rb0p[si]) * 1000.0 / static_cast<double>(g_freq0);
        const double t1 = static_cast<double>(g_rb1p[si + 1] - g_rb1p[si]) * 1000.0 / static_cast<double>(g_freq1);
        if (t0 > 0 && t0 < 200 && t1 > 0 && t1 < 200) {
            g_ema0 = g_timedFrames ? g_ema0 * 0.7 + t0 * 0.3 : t0;
            g_ema1 = g_timedFrames ? g_ema1 * 0.7 + t1 * 0.3 : t1;
            g_sumT0 += t0; g_sumT1 += t1;
            g_timedFrames++;
            // node 0 also waits for node 1's rows to arrive: the share node 1 draws costs a transfer on top of its time
            const double xferMs = static_cast<double>(g_scrH - g_splitY) * g_xPitch / 3.1e9 * 1000.0;
            const double d = (g_ema0 - (g_ema1 + xferMs)) / (g_ema0 + g_ema1 + xferMs);
            if (std::fabs(d) > 0.02) {
                int step = static_cast<int>(std::lround(-d * static_cast<double>(g_scrH) * 0.15));
                step = std::max(-12, std::min(12, step));
                const int ny = std::max(static_cast<int>(g_splitMinY), std::min(static_cast<int>(g_splitMaxY), static_cast<int>(g_splitY) + step));
                if (ny != static_cast<int>(g_splitY)) { g_splitY = static_cast<UINT>(ny); g_balMoves++; }
            }
            if (g_timedFrames % 120 == 1 && g_balLog++ < 24)
                logLine("balance: frame %lld split row %u (%.3f) | node 0 %.2f ms, node 1 %.2f ms, transfer %.2f ms", g_timedFrames, g_splitY, static_cast<double>(g_splitY) / g_scrH, g_ema0, g_ema1, xferMs);
        }
    }
    if (g_dyn) {
        const UINT qi = static_cast<UINT>((v % kXSlots) * 2);
        for (int nd = 0; nd < 2; ++nd) {
            ID3D12CommandAllocator* al = nd ? x.tal1 : x.tal0;
            ID3D12QueryHeap* qh = nd ? g_qh1 : g_qh0;
            ID3D12Resource* rb = nd ? g_rb1 : g_rb0;
            ID3D12GraphicsCommandList* b = nd ? x.tb1 : x.tb0;
            ID3D12GraphicsCommandList* e = nd ? x.te1 : x.te0;
            al->Reset();
            b->Reset(al, nullptr);
            b->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, qi);
            b->Close();
            e->Reset(al, nullptr);
            e->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, qi + 1);
            e->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, qi, 2, rb, static_cast<UINT64>(qi) * 8);
            e->Close();
        }
        x.timed = true;
    }
    return &x;
}

void sfrFrameEnd(ID3D12CommandQueue* q, ID3D12CommandQueue* sq, ID3D12Resource* bb, XSlot& x, UINT64 v) {
    ID3D12Resource* sbb = tRes(bb);
    if (!sbb) return;
    const UINT splitY = x.splitY;
    x.xal->Reset();
    x.xl->Reset(x.xal, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = x.remote;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint = {static_cast<DXGI_FORMAT>(g_scrFmt), g_scrW, g_scrH - splitY, 1, g_xPitch};
    src.pResource = sbb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    D3D12_BOX box{0, splitY, 0, g_scrW, g_scrH, 1};
    x.xl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    x.xl->Close();
    x.mal->Reset();
    x.ml->Reset(x.mal, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    x.ml->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION md{}, ms{};
    md.pResource = bb;
    md.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    md.SubresourceIndex = 0;
    ms.pResource = x.remote;
    ms.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    ms.PlacedFootprint = dst.PlacedFootprint;
    x.ml->CopyTextureRegion(&md, 0, splitY, 0, &ms, nullptr);
    if (x.verify) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        x.ml->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION vd{}, vs{};
        vd.pResource = x.verify;
        vd.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        vd.PlacedFootprint.Offset = 0;
        vd.PlacedFootprint.Footprint = {static_cast<DXGI_FORMAT>(g_scrFmt), g_scrW, g_scrH, 1, g_xPitch};
        vs.pResource = bb;
        vs.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        vs.SubresourceIndex = 0;
        x.ml->CopyTextureRegion(&vd, 0, 0, 0, &vs, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    } else {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    }
    x.ml->ResourceBarrier(1, &b);
    x.ml->Close();
    x.capture = g_captureFlag;
    if (x.capture) g_lastCaptureSlot = static_cast<int>(v % kXSlots);
    g_captureFlag = false;
    x.fence = v;
    g_oSignal(sq, g_sfF, v);                       // node 1's direct queue finished the frame
    g_oWait(g_xq, g_sfF, v);
    ID3D12CommandList* xl = x.xl;
    g_oExec(g_xq, 1, &xl);                         // node 1 copy queue: its rows into the shared buffer
    g_oSignal(g_xq, g_xfF, v);
    g_oWait(q, g_xfF, v);                          // node 0's queue: wait, then put the rows into the swap chain buffer
    ID3D12CommandList* ml = x.ml;
    g_oExec(q, 1, &ml);
    g_sfrFrames++;
}

void STDMETHODCALLTYPE hookExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    ID3D12CommandQueue* sq = static_cast<ID3D12CommandQueue*>(findPair(q));
    XSlot* fx = nullptr;
    UINT64 fv = 0;
    ID3D12Resource* fbb = nullptr;
    if (sq && n && g_sfr && g_frameBb && q == g_realQ) {
        fbb = g_frameBb;
        g_frameBb = nullptr;
        fx = sfrBegin(fv);
    }
    if (fx && g_dyn) { ID3D12CommandList* t = fx->tb0; g_oExec(q, 1, &t); }
    g_oExec(q, n, lists);
    if (fx && g_dyn) { ID3D12CommandList* t = fx->te0; g_oExec(q, 1, &t); }
    g_execCalls++;
    if (!sq || !n) return;
    std::vector<ID3D12CommandList*> sl;
    for (UINT i = 0; i < n; ++i) {
        void* s = findPair(lists[i]);
        if (s) sl.push_back(static_cast<ID3D12CommandList*>(s)); else g_noShadowList++;
    }
    if (!sl.empty()) {
        syncPersistentUploads();
        if (fx && g_dyn) { ID3D12CommandList* t = fx->tb1; g_oExec(sq, 1, &t); }
        g_oExec(sq, static_cast<UINT>(sl.size()), sl.data());
        if (fx && g_dyn) { ID3D12CommandList* t = fx->te1; g_oExec(sq, 1, &t); }
        g_execShadowLists += static_cast<long long>(sl.size());
        if (fx) sfrFrameEnd(q, sq, fbb, *fx, fv);
    }
}

HRESULT STDMETHODCALLTYPE hookSignal(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v) {
    ID3D12CommandQueue* sq = static_cast<ID3D12CommandQueue*>(findPair(q));
    ID3D12Fence* sf = static_cast<ID3D12Fence*>(findPair(f));
    if (sq && sf) {
        g_oSignal(sq, sf, v);   // node 1 signals when its lists are done ...
        g_oWait(q, sf, v);      // ... and the real queue waits for that before it signals the program's fence
        g_signals++;
    }
    return g_oSignal(q, f, v);
}

HRESULT STDMETHODCALLTYPE hookAllocReset(ID3D12CommandAllocator* a) {
    HRESULT hr = g_oAllocReset(a);
    ID3D12CommandAllocator* s = static_cast<ID3D12CommandAllocator*>(findPair(a));
    if (s) g_oAllocReset(s);
    return hr;
}

HRESULT STDMETHODCALLTYPE hookMap(ID3D12Resource* r, UINT sub, const D3D12_RANGE* rd, void** data) {
    HRESULT hr = g_oMap(r, sub, rd, data);
    if (FAILED(hr) || !data || !*data || !active()) return hr;
    ResInfo info{};
    ID3D12Resource* s = nullptr;
    {
        Lock l;
        auto it = g_info.find(r);
        if (it == g_info.end()) return hr;
        if (sub == 0) { it->second.mapped = *data; it->second.unmapped = false; }
        info = it->second;
        auto pit = g_pair.find(r);
        if (pit != g_pair.end()) s = static_cast<ID3D12Resource*>(pit->second);
    }
    if (g_sfr && info.type == D3D12_HEAP_TYPE_READBACK && s && sub == 0 && info.width >= 65536 && g_scrH && g_sfrReady) {
        // Split-frame: the program's readback holds only node 0's rows. Build node 0 rows + node 1 rows and, with
        // CFR_SFR_VERIFY, the swap chain buffer as it was after node 0 imported node 1's rows, and dump them.
        void* sp = nullptr;
        D3D12_RANGE none{0, 0};
        wchar_t tp[MAX_PATH]{};
        const bool dump = GetEnvironmentVariableW(L"CFR_LAYER_DUMP", tp, MAX_PATH) > 0;
        if (dump && SUCCEEDED(g_oMap(s, 0, rd, &sp)) && sp) {
            const UINT pitch = static_cast<UINT>(info.width / g_scrH);
            std::vector<unsigned char> merged(static_cast<size_t>(info.width));
            const unsigned char* a = static_cast<const unsigned char*>(*data);
            const unsigned char* c = static_cast<const unsigned char*>(sp);
            const UINT sy = g_lastCaptureSlot >= 0 ? g_xs[g_lastCaptureSlot].splitY : g_splitY;   // the split the captured frame used
            for (UINT y = 0; y < g_scrH; ++y) std::memcpy(&merged[static_cast<size_t>(y) * pitch], (y < sy ? a : c) + static_cast<size_t>(y) * pitch, pitch);
            g_cmpBig++;
            auto put = [&](const wchar_t* nm, const void* d) {
                std::wstring fn = std::wstring(tp) + L"\\" + nm + std::to_wstring(g_cmpBig) + L".raw";
                FILE* f = _wfopen(fn.c_str(), L"wb");
                if (f) { std::fwrite(d, 1, static_cast<size_t>(info.width), f); std::fclose(f); }
            };
            put(L"merged_", merged.data());
            if (g_lastCaptureSlot >= 0 && g_xs[g_lastCaptureSlot].verify) {
                void* vp = nullptr;
                D3D12_RANGE rr{0, static_cast<SIZE_T>(info.width)};
                if (SUCCEEDED(g_oMap(g_xs[g_lastCaptureSlot].verify, 0, &rr, &vp)) && vp) {
                    put(L"final_", vp);
                    D3D12_RANGE nw{0, 0};
                    g_oUnmap(g_xs[g_lastCaptureSlot].verify, 0, &nw);
                }
            }
            g_oUnmap(s, 0, &none);
        }
        return hr;
    }
    if (info.type == D3D12_HEAP_TYPE_READBACK && s && sub == 0) {
        // The program is about to read GPU results: node 1 must have produced the same bytes.
        void* sp = nullptr;
        D3D12_RANGE none{0, 0};
        if (SUCCEEDED(g_oMap(s, 0, rd, &sp)) && sp) {
            UINT64 b = rd ? rd->Begin : 0, e = rd ? rd->End : info.width;
            if (e > info.width) e = info.width;
            const unsigned char* a = static_cast<const unsigned char*>(*data);
            const unsigned char* c = static_cast<const unsigned char*>(sp);
            unsigned long long diff = 0, diffBig = 0;
            int mx = 0;
            for (UINT64 i = b; i < e; ++i) {
                int dv = a[i] > c[i] ? a[i] - c[i] : c[i] - a[i];
                if (dv) { diff++; if (dv > 2) diffBig++; if (dv > mx) mx = dv; }
            }
            if (e - b >= 65536) {
                g_cmpBig++;
                g_cmpBytes += e - b;
                g_cmpDiff += diff;
                g_cmpDiffBig += diffBig;
                if (mx > g_cmpMax) g_cmpMax = mx;
                if (g_cmpBig <= 12) logLine("readback compare (resource %p, %llu bytes): %llu bytes differ (%llu by more than 2), max difference %d", static_cast<void*>(r), static_cast<unsigned long long>(e - b), diff, diffBig, mx);
            }
            if (e - b >= 65536 && GetEnvironmentVariableW(L"CFR_LAYER_DUMP", nullptr, 0)) {
                wchar_t tp[MAX_PATH]{};
                GetEnvironmentVariableW(L"CFR_LAYER_DUMP", tp, MAX_PATH);
                for (int k = 0; k < 2; ++k) {
                    std::wstring fn = std::wstring(tp) + (k ? L"\\shadow_" : L"\\real_") + std::to_wstring(g_cmpBig) + L".raw";
                    FILE* f = _wfopen(fn.c_str(), L"wb");
                    if (f) { std::fwrite(k ? c + b : a + b, 1, static_cast<size_t>(e - b), f); std::fclose(f); }
                }
            }
            g_cmpCount++;
            g_oUnmap(s, 0, &none);
        }
    }
    return hr;
}

void STDMETHODCALLTYPE hookUnmap(ID3D12Resource* r, UINT sub, const D3D12_RANGE* written) {
    ResInfo info{};
    ID3D12Resource* s = nullptr;
    if (active() && sub == 0) {
        Lock l;
        auto it = g_info.find(r);
        if (it != g_info.end()) {
            info = it->second;
            it->second.mapped = nullptr;
            it->second.unmapped = true;
        }
        auto pit = g_pair.find(r);
        if (pit != g_pair.end()) s = static_cast<ID3D12Resource*>(pit->second);
    }
    if (s && info.mapped && info.type == D3D12_HEAP_TYPE_UPLOAD) {
        UINT64 b = written ? written->Begin : 0, e = written ? written->End : info.width;
        if (e > info.width) e = info.width;
        void* sp = nullptr;
        D3D12_RANGE none{0, 0};
        if (e > b && SUCCEEDED(g_oMap(s, 0, &none, &sp)) && sp) {
            std::memcpy(static_cast<char*>(sp) + b, static_cast<char*>(info.mapped) + b, static_cast<size_t>(e - b));
            D3D12_RANGE w{static_cast<SIZE_T>(b), static_cast<SIZE_T>(e)};
            g_oUnmap(s, 0, &w);
            g_upBytes += e - b;
            g_upSyncs++;
        }
    }
    g_oUnmap(r, sub, written);
}

// ------------------------------------------------------------------ command list hooks (real call first, then the translated copy)
using L = ID3D12GraphicsCommandList;
#define SHADOW_LIST(l) L* s = static_cast<L*>(findPair(l)); if (s) g_listCalls++;

void* g_oList_[64];
#define ORIG(idx, type) reinterpret_cast<type>(g_oList_[idx])

HRESULT STDMETHODCALLTYPE hCloseL(L* l) {
    HRESULT hr = ORIG(9, HRESULT(STDMETHODCALLTYPE*)(L*))(l);
    SHADOW_LIST(l)
    if (s) ORIG(9, HRESULT(STDMETHODCALLTYPE*)(L*))(s);
    return hr;
}
HRESULT STDMETHODCALLTYPE hResetL(L* l, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    HRESULT hr = ORIG(10, HRESULT(STDMETHODCALLTYPE*)(L*, ID3D12CommandAllocator*, ID3D12PipelineState*))(l, a, p);
    SHADOW_LIST(l)
    if (s) ORIG(10, HRESULT(STDMETHODCALLTYPE*)(L*, ID3D12CommandAllocator*, ID3D12PipelineState*))(s, static_cast<ID3D12CommandAllocator*>(findPair(a)), static_cast<ID3D12PipelineState*>(findPair(p)));
    return hr;
}
void STDMETHODCALLTYPE hDrawInst(L* l, UINT a, UINT b, UINT c, UINT d) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, UINT, UINT);
    ORIG(12, F)(l, a, b, c, d);
    SHADOW_LIST(l)
    if (s) ORIG(12, F)(s, a, b, c, d);
}
void STDMETHODCALLTYPE hDrawIdx(L* l, UINT a, UINT b, UINT c, INT d, UINT e) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, UINT, INT, UINT);
    ORIG(13, F)(l, a, b, c, d, e);
    SHADOW_LIST(l)
    if (s) ORIG(13, F)(s, a, b, c, d, e);
}
void STDMETHODCALLTYPE hDispatch(L* l, UINT x, UINT y, UINT z) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, UINT);
    ORIG(14, F)(l, x, y, z);
    SHADOW_LIST(l)
    if (s) ORIG(14, F)(s, x, y, z);
}
void STDMETHODCALLTYPE hCopyBuf(L* l, ID3D12Resource* dst, UINT64 dof, ID3D12Resource* src, UINT64 sof, UINT64 n) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
    ORIG(15, F)(l, dst, dof, src, sof, n);
    SHADOW_LIST(l)
    if (s) ORIG(15, F)(s, tRes(dst), dof, tRes(src), sof, n);
}
void STDMETHODCALLTYPE hCopyTex(L* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    using F = void(STDMETHODCALLTYPE*)(L*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
    ORIG(16, F)(l, dst, x, y, z, src, box);
    if (g_sfr && dst && src && dst->pResource && src->pResource) {
        Lock lk;
        auto it = g_info.find(dst->pResource);
        if (it != g_info.end() && it->second.type == D3D12_HEAP_TYPE_READBACK && g_backbuffers.count(src->pResource)) g_captureFlag = true;
    }
    SHADOW_LIST(l)
    if (s) {
        D3D12_TEXTURE_COPY_LOCATION d2 = *dst, s2 = *src;
        d2.pResource = tRes(dst->pResource);
        s2.pResource = tRes(src->pResource);
        ORIG(16, F)(s, &d2, x, y, z, &s2, box);
    }
}
void STDMETHODCALLTYPE hCopyRes(L* l, ID3D12Resource* dst, ID3D12Resource* src) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12Resource*, ID3D12Resource*);
    ORIG(17, F)(l, dst, src);
    SHADOW_LIST(l)
    if (s) ORIG(17, F)(s, tRes(dst), tRes(src));
}
void STDMETHODCALLTYPE hTopology(L* l, D3D12_PRIMITIVE_TOPOLOGY t) {
    using F = void(STDMETHODCALLTYPE*)(L*, D3D12_PRIMITIVE_TOPOLOGY);
    ORIG(20, F)(l, t);
    SHADOW_LIST(l)
    if (s) ORIG(20, F)(s, t);
}
static void reapplyScissor(L* l, L* s) {
    if (!g_sfr || !tl_vpScreen || !tl_haveScissor) return;
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, const D3D12_RECT*);
    D3D12_RECT r0 = tl_scissor, r1 = tl_scissor;
    r0.bottom = std::min<LONG>(r0.bottom, static_cast<LONG>(g_splitY));
    r1.top = std::max<LONG>(r1.top, static_cast<LONG>(g_splitY));
    ORIG(22, F)(l, 1, &r0);
    if (s) ORIG(22, F)(s, 1, &r1);
}
void STDMETHODCALLTYPE hViewports(L* l, UINT n, const D3D12_VIEWPORT* v) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, const D3D12_VIEWPORT*);
    ORIG(21, F)(l, n, v);
    SHADOW_LIST(l)
    if (s) ORIG(21, F)(s, n, v);
    if (g_sfr) {
        tl_vpScreen = n >= 1 && g_scrW && static_cast<UINT>(v[0].Width) == g_scrW && static_cast<UINT>(v[0].Height) == g_scrH;
        reapplyScissor(l, s);
    }
}
void STDMETHODCALLTYPE hScissors(L* l, UINT n, const D3D12_RECT* r) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, const D3D12_RECT*);
    ORIG(22, F)(l, n, r);
    SHADOW_LIST(l)
    if (s) ORIG(22, F)(s, n, r);
    if (g_sfr && n >= 1) {
        tl_scissor = r[0];
        tl_haveScissor = true;
        reapplyScissor(l, s);
    }
}
void STDMETHODCALLTYPE hBlendFactor(L* l, const FLOAT* c) {
    using F = void(STDMETHODCALLTYPE*)(L*, const FLOAT*);
    ORIG(23, F)(l, c);
    SHADOW_LIST(l)
    if (s) ORIG(23, F)(s, c);
}
void STDMETHODCALLTYPE hStencilRef(L* l, UINT v) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT);
    ORIG(24, F)(l, v);
    SHADOW_LIST(l)
    if (s) ORIG(24, F)(s, v);
}
void STDMETHODCALLTYPE hSetPso(L* l, ID3D12PipelineState* p) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12PipelineState*);
    ORIG(25, F)(l, p);
    SHADOW_LIST(l)
    if (s) ORIG(25, F)(s, static_cast<ID3D12PipelineState*>(findPair(p)));
}
void STDMETHODCALLTYPE hBarrier(L* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, const D3D12_RESOURCE_BARRIER*);
    ORIG(26, F)(l, n, b);
    SHADOW_LIST(l)
    if (g_sfr) {
        for (UINT i = 0; i < n; ++i)
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.StateBefore == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                (b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_PRESENT || b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_COPY_SOURCE)) {
                Lock lk;
                if (g_backbuffers.count(b[i].Transition.pResource)) g_frameBb = b[i].Transition.pResource;
            }
    }
    if (s && n) {
        std::vector<D3D12_RESOURCE_BARRIER> t(b, b + n);
        for (auto& x : t) {
            if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) x.Transition.pResource = tRes(x.Transition.pResource);
            else if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) x.UAV.pResource = tRes(x.UAV.pResource);
            else { x.Aliasing.pResourceBefore = tRes(x.Aliasing.pResourceBefore); x.Aliasing.pResourceAfter = tRes(x.Aliasing.pResourceAfter); }
        }
        ORIG(26, F)(s, n, t.data());
    }
}
void STDMETHODCALLTYPE hSetHeaps(L* l, UINT n, ID3D12DescriptorHeap* const* h) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, ID3D12DescriptorHeap* const*);
    ORIG(28, F)(l, n, h);
    SHADOW_LIST(l)
    if (s && n) {
        std::vector<ID3D12DescriptorHeap*> t(n);
        for (UINT i = 0; i < n; ++i) t[i] = static_cast<ID3D12DescriptorHeap*>(findPair(h[i]));
        ORIG(28, F)(s, n, t.data());
    }
}
void STDMETHODCALLTYPE hSetCRs(L* l, ID3D12RootSignature* r) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12RootSignature*);
    ORIG(29, F)(l, r);
    SHADOW_LIST(l)
    if (s) ORIG(29, F)(s, static_cast<ID3D12RootSignature*>(findPair(r)));
}
void STDMETHODCALLTYPE hSetGRs(L* l, ID3D12RootSignature* r) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12RootSignature*);
    ORIG(30, F)(l, r);
    SHADOW_LIST(l)
    if (s) ORIG(30, F)(s, static_cast<ID3D12RootSignature*>(findPair(r)));
}
void STDMETHODCALLTYPE hCTable(L* l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
    ORIG(31, F)(l, i, h);
    SHADOW_LIST(l)
    if (s) ORIG(31, F)(s, i, tGpu(h));
}
void STDMETHODCALLTYPE hGTable(L* l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
    ORIG(32, F)(l, i, h);
    SHADOW_LIST(l)
    if (s) ORIG(32, F)(s, i, tGpu(h));
}
void STDMETHODCALLTYPE hC32(L* l, UINT i, UINT v, UINT o) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, UINT);
    ORIG(33, F)(l, i, v, o);
    SHADOW_LIST(l)
    if (s) ORIG(33, F)(s, i, v, o);
}
void STDMETHODCALLTYPE hG32(L* l, UINT i, UINT v, UINT o) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, UINT);
    ORIG(34, F)(l, i, v, o);
    SHADOW_LIST(l)
    if (s) ORIG(34, F)(s, i, v, o);
}
void STDMETHODCALLTYPE hC32s(L* l, UINT i, UINT n, const void* d, UINT o) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, const void*, UINT);
    ORIG(35, F)(l, i, n, d, o);
    SHADOW_LIST(l)
    if (s) ORIG(35, F)(s, i, n, d, o);
}
void STDMETHODCALLTYPE hG32s(L* l, UINT i, UINT n, const void* d, UINT o) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, const void*, UINT);
    ORIG(36, F)(l, i, n, d, o);
    SHADOW_LIST(l)
    if (s) ORIG(36, F)(s, i, n, d, o);
}
#define ROOT_VA_HOOK(NAME, IDX) \
    void STDMETHODCALLTYPE NAME(L* l, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { \
        using F = void(STDMETHODCALLTYPE*)(L*, UINT, D3D12_GPU_VIRTUAL_ADDRESS); \
        ORIG(IDX, F)(l, i, va); \
        SHADOW_LIST(l) \
        if (s) ORIG(IDX, F)(s, i, tVa(va)); \
    }
ROOT_VA_HOOK(hCCbv, 37)
ROOT_VA_HOOK(hGCbv, 38)
ROOT_VA_HOOK(hCSrv, 39)
ROOT_VA_HOOK(hGSrv, 40)
ROOT_VA_HOOK(hCUav, 41)
ROOT_VA_HOOK(hGUav, 42)
void STDMETHODCALLTYPE hIbv(L* l, const D3D12_INDEX_BUFFER_VIEW* v) {
    using F = void(STDMETHODCALLTYPE*)(L*, const D3D12_INDEX_BUFFER_VIEW*);
    ORIG(43, F)(l, v);
    SHADOW_LIST(l)
    if (s) {
        if (v) { D3D12_INDEX_BUFFER_VIEW t = *v; t.BufferLocation = tVa(v->BufferLocation); ORIG(43, F)(s, &t); }
        else ORIG(43, F)(s, nullptr);
    }
}
void STDMETHODCALLTYPE hVbv(L* l, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
    ORIG(44, F)(l, start, n, v);
    SHADOW_LIST(l)
    if (s) {
        if (v && n) {
            std::vector<D3D12_VERTEX_BUFFER_VIEW> t(v, v + n);
            for (auto& x : t) x.BufferLocation = tVa(x.BufferLocation);
            ORIG(44, F)(s, start, n, t.data());
        } else {
            ORIG(44, F)(s, start, n, v);
        }
    }
}
void STDMETHODCALLTYPE hSetRts(L* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtv, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    using F = void(STDMETHODCALLTYPE*)(L*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
    ORIG(46, F)(l, n, rtv, single, dsv);
    SHADOW_LIST(l)
    if (s) {
        std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> t;
        if (rtv && n) {
            UINT cnt = single ? 1 : n;
            for (UINT i = 0; i < cnt; ++i) t.push_back(tCpu(rtv[i]));
        }
        D3D12_CPU_DESCRIPTOR_HANDLE d2{};
        if (dsv) d2 = tCpu(*dsv);
        ORIG(46, F)(s, n, t.empty() ? nullptr : t.data(), single, dsv ? &d2 : nullptr);
    }
}
void STDMETHODCALLTYPE hClearDsv(L* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 st, UINT nr, const D3D12_RECT* r) {
    using F = void(STDMETHODCALLTYPE*)(L*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
    ORIG(47, F)(l, h, f, d, st, nr, r);
    SHADOW_LIST(l)
    if (s) ORIG(47, F)(s, tCpu(h), f, d, st, nr, r);
}
void STDMETHODCALLTYPE hClearRtv(L* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c, UINT nr, const D3D12_RECT* r) {
    using F = void(STDMETHODCALLTYPE*)(L*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
    ORIG(48, F)(l, h, c, nr, r);
    SHADOW_LIST(l)
    if (s) ORIG(48, F)(s, tCpu(h), c, nr, r);
}
void STDMETHODCALLTYPE hBeginQuery(L* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT);
    ORIG(52, F)(l, h, t, i);
    SHADOW_LIST(l)
    if (s) ORIG(52, F)(s, static_cast<ID3D12QueryHeap*>(findPair(h)), t, i);
}
void STDMETHODCALLTYPE hEndQuery(L* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT);
    ORIG(53, F)(l, h, t, i);
    SHADOW_LIST(l)
    if (s) ORIG(53, F)(s, static_cast<ID3D12QueryHeap*>(findPair(h)), t, i);
}
void STDMETHODCALLTYPE hResolveQuery(L* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT st, UINT n, ID3D12Resource* dst, UINT64 off) {
    using F = void(STDMETHODCALLTYPE*)(L*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource*, UINT64);
    ORIG(54, F)(l, h, t, st, n, dst, off);
    SHADOW_LIST(l)
    if (s) ORIG(54, F)(s, static_cast<ID3D12QueryHeap*>(findPair(h)), t, st, n, tRes(dst), off);
}

// ------------------------------------------------------------------ vtable patching
void patchListVtable(ID3D12GraphicsCommandList* l) {
    static bool done = false;
    if (done) return;
    done = true;
    void** v = *reinterpret_cast<void***>(l);
    struct E { int idx; void* hook; };
    const E table[] = {
        {9, reinterpret_cast<void*>(&hCloseL)}, {10, reinterpret_cast<void*>(&hResetL)}, {12, reinterpret_cast<void*>(&hDrawInst)},
        {13, reinterpret_cast<void*>(&hDrawIdx)}, {14, reinterpret_cast<void*>(&hDispatch)}, {15, reinterpret_cast<void*>(&hCopyBuf)},
        {16, reinterpret_cast<void*>(&hCopyTex)}, {17, reinterpret_cast<void*>(&hCopyRes)}, {20, reinterpret_cast<void*>(&hTopology)},
        {21, reinterpret_cast<void*>(&hViewports)}, {22, reinterpret_cast<void*>(&hScissors)}, {23, reinterpret_cast<void*>(&hBlendFactor)},
        {24, reinterpret_cast<void*>(&hStencilRef)}, {25, reinterpret_cast<void*>(&hSetPso)}, {26, reinterpret_cast<void*>(&hBarrier)},
        {28, reinterpret_cast<void*>(&hSetHeaps)}, {29, reinterpret_cast<void*>(&hSetCRs)}, {30, reinterpret_cast<void*>(&hSetGRs)},
        {31, reinterpret_cast<void*>(&hCTable)}, {32, reinterpret_cast<void*>(&hGTable)}, {33, reinterpret_cast<void*>(&hC32)},
        {34, reinterpret_cast<void*>(&hG32)}, {35, reinterpret_cast<void*>(&hC32s)}, {36, reinterpret_cast<void*>(&hG32s)},
        {37, reinterpret_cast<void*>(&hCCbv)}, {38, reinterpret_cast<void*>(&hGCbv)}, {39, reinterpret_cast<void*>(&hCSrv)},
        {40, reinterpret_cast<void*>(&hGSrv)}, {41, reinterpret_cast<void*>(&hCUav)}, {42, reinterpret_cast<void*>(&hGUav)},
        {43, reinterpret_cast<void*>(&hIbv)}, {44, reinterpret_cast<void*>(&hVbv)}, {46, reinterpret_cast<void*>(&hSetRts)},
        {47, reinterpret_cast<void*>(&hClearDsv)}, {48, reinterpret_cast<void*>(&hClearRtv)}, {52, reinterpret_cast<void*>(&hBeginQuery)},
        {53, reinterpret_cast<void*>(&hEndQuery)}, {54, reinterpret_cast<void*>(&hResolveQuery)},
    };
    int ok = 0, total = 0;
    for (const E& e : table) {
        void* o = nullptr;
        total++;
        if (patchSlot(&v[e.idx], e.hook, &o)) { g_oList_[e.idx] = o; ok++; }
    }
    logLine("command list vtable patched: %d of %d methods", ok, total);
}

void patchQueueVtable(ID3D12CommandQueue* q) {
    static bool done = false;
    if (done) return;
    done = true;
    void** qv = *reinterpret_cast<void***>(q);
    void* o = nullptr;
    int ok = 0;
    if (patchSlot(&qv[10], reinterpret_cast<void*>(&hookExec), &o)) { g_oExec = reinterpret_cast<ExecFn>(o); ok++; }
    if (patchSlot(&qv[14], reinterpret_cast<void*>(&hookSignal), &o)) { g_oSignal = reinterpret_cast<QSignalFn>(o); ok++; }
    g_oWait = reinterpret_cast<QWaitFn>(qv[15]);
    logLine("command queue vtable patched: %d of 2 methods (ExecuteCommandLists, Signal)", ok);
}

void patchAllocVtable(ID3D12CommandAllocator* a) {
    static bool done = false;
    if (done) return;
    done = true;
    void** av = *reinterpret_cast<void***>(a);
    void* o = nullptr;
    if (patchSlot(&av[8], reinterpret_cast<void*>(&hookAllocReset), &o)) g_oAllocReset = reinterpret_cast<AllocResetFn>(o);
}

void patchResourceVtable(ID3D12Resource* r) {
    static bool done = false;
    if (done) return;
    done = true;
    void** rv = *reinterpret_cast<void***>(r);
    void* o = nullptr;
    if (patchSlot(&rv[8], reinterpret_cast<void*>(&hookMap), &o)) g_oMap = reinterpret_cast<MapFn>(o);
    if (patchSlot(&rv[9], reinterpret_cast<void*>(&hookUnmap), &o)) g_oUnmap = reinterpret_cast<UnmapFn>(o);
}

void patchDeviceVtable(ID3D12Device* d) {
    if (g_vtablesPatched) return;
    g_vtablesPatched = true;
    void** dv = *reinterpret_cast<void***>(d);
    struct E { int idx; void* hook; void** orig; };
    const E table[] = {
        {8, reinterpret_cast<void*>(&hookQueue), reinterpret_cast<void**>(&g_oQueue)},
        {9, reinterpret_cast<void*>(&hookAlloc), reinterpret_cast<void**>(&g_oAlloc)},
        {10, reinterpret_cast<void*>(&hookGpso), reinterpret_cast<void**>(&g_oGpso)},
        {11, reinterpret_cast<void*>(&hookCpso), reinterpret_cast<void**>(&g_oCpso)},
        {12, reinterpret_cast<void*>(&hookList), reinterpret_cast<void**>(&g_oList)},
        {14, reinterpret_cast<void*>(&hookDescHeap), reinterpret_cast<void**>(&g_oDescHeap)},
        {16, reinterpret_cast<void*>(&hookRs), reinterpret_cast<void**>(&g_oRs)},
        {17, reinterpret_cast<void*>(&hookCbv), reinterpret_cast<void**>(&g_oCbv)},
        {18, reinterpret_cast<void*>(&hookSrv), reinterpret_cast<void**>(&g_oSrv)},
        {19, reinterpret_cast<void*>(&hookUav), reinterpret_cast<void**>(&g_oUav)},
        {20, reinterpret_cast<void*>(&hookRtv), reinterpret_cast<void**>(&g_oRtv)},
        {21, reinterpret_cast<void*>(&hookDsv), reinterpret_cast<void**>(&g_oDsv)},
        {22, reinterpret_cast<void*>(&hookSampler), reinterpret_cast<void**>(&g_oSampler)},
        {23, reinterpret_cast<void*>(&hookCopyDesc), reinterpret_cast<void**>(&g_oCopyDesc)},
        {24, reinterpret_cast<void*>(&hookCopyDescSimple), reinterpret_cast<void**>(&g_oCopySimple)},
        {27, reinterpret_cast<void*>(&hookCommitted), reinterpret_cast<void**>(&g_oCommitted)},
        {36, reinterpret_cast<void*>(&hookFence), reinterpret_cast<void**>(&g_oFence)},
        {39, reinterpret_cast<void*>(&hookQueryHeap), reinterpret_cast<void**>(&g_oQh)},
    };
    int ok = 0, total = 0;
    for (const E& e : table) {
        total++;
        void* o = nullptr;
        if (patchSlot(&dv[e.idx], e.hook, &o)) { *e.orig = o; ok++; }
    }
    logLine("device vtable patched: %d of %d methods", ok, total);
}

HRESULT WINAPI hookCreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** out) {
    HRESULT hr = g_oCreateDevice(adapter, fl, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&d))) && d) {
            g_devices++;
            if (d->GetNodeCount() >= 2 && !g_dev) {
                g_nodeCount = d->GetNodeCount();
                g_dev = d;
                if (!g_adapter3 && adapter) adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&g_adapter3));
                patchDeviceVtable(d);
                g_twoNode = true;
            }
            logLine("D3D12CreateDevice: device %p, node count %u%s", static_cast<void*>(d), d->GetNodeCount(), g_dev == d ? " (mirrored on node 1)" : "");
            d->Release();
        }
    }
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

void report() {
    if (g_adapter3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO a{}, b{};
        if (SUCCEEDED(g_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &a)) && SUCCEEDED(g_adapter3->QueryVideoMemoryInfo(1, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &b))) { g_vmem0 = a; g_vmem1 = b; g_vmemOk = true; }
    }
    logLine("---- summary (step 2) ----");
    logLine("devices created %lld, mirrored device with %u nodes: %s", g_devices, g_nodeCount, g_dev ? "yes" : "no");
    auto line = [](const char* name, const Stat& s) {
        logLine("%-22s calls %6lld  mirrored %6lld  failed %lld  time %.1f ms", name, s.n, s.mirrored, s.failed, s.ms);
    };
    line("command queues", g_sQueue); line("command allocators", g_sAlloc); line("command lists", g_sList);
    line("descriptor heaps", g_sHeap); line("root signatures", g_sRs); line("pipeline states", g_sPso);
    line("fences", g_sFence); line("query heaps", g_sQh);
    line("resources default", g_sRes); line("resources upload", g_sResUp); line("resources readback", g_sResRb);
    logLine("views written %lld, descriptor copy calls %lld, command list calls replayed %lld", g_views, g_copyDesc, g_listCalls);
    logLine("ExecuteCommandLists %lld (shadow lists executed %lld, lists without a shadow %lld), signals mirrored %lld", g_execCalls, g_execShadowLists, g_noShadowList, g_signals);
    logLine("translation misses: GPU addresses %lld, descriptor handles %lld; resources created lazily %lld (failed %lld)", g_vaMiss, g_handleMiss, g_resLazy, g_resLazyFail);
    if (g_sfr) {
        logLine("split-frame: %lld frames merged, final split row %u of %u (%.3f), start %.2f, setup %.1f ms", g_sfrFrames, g_splitY, g_scrH, g_scrH ? static_cast<double>(g_splitY) / g_scrH : 0.0, g_splitFrac, g_sfrSetupMs);
        if (g_dyn && g_timedFrames) logLine("balancing: %lld timed frames, %lld split moves, mean GPU time node 0 %.2f ms, node 1 %.2f ms", g_timedFrames, g_balMoves, g_sumT0 / g_timedFrames, g_sumT1 / g_timedFrames);
    }
    logLine("upload data copied to node 1: %llu MB in %llu unmaps; persistently mapped buffers: %llu copies, %llu KB", g_upBytes >> 20, g_upSyncs, g_persistSyncs, g_persistBytes >> 10);
    logLine("readback compares: %lld total, %lld of 64 KB or more: %llu bytes checked, %llu differ (%llu by more than 2), max difference %d",
            g_cmpCount, g_cmpBig, g_cmpBytes, g_cmpDiff, g_cmpDiffBig, g_cmpMax);
    if (g_vmemOk)
        logLine("video memory: node 0 usage %llu MB, node 1 usage %llu MB (budget %llu MB each)", g_vmem0.CurrentUsage >> 20, g_vmem1.CurrentUsage >> 20, g_vmem0.Budget >> 20);
}

}  // namespace

extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_cs);
        g_csInit = true;
        QueryPerformanceFrequency(&g_qpcFreq);
        char e[32];
        if (GetEnvironmentVariableA("CFR_SFR", e, sizeof(e)) && e[0] == '1') g_sfr = true;
        if (GetEnvironmentVariableA("CFR_SFR_VERIFY", e, sizeof(e)) && e[0] == '1') g_sfrVerify = true;
        if (GetEnvironmentVariableA("CFR_SFR_DYN", e, sizeof(e)) && e[0] == '0') g_dyn = false;
        if (GetEnvironmentVariableA("CFR_SFR_SPLIT", e, sizeof(e))) { double f = std::atof(e); if (f > 0.05 && f < 0.95) g_splitFrac = f; }
        // Only memory writes here (no library loads under the loader lock): redirect the main module's D3D12CreateDevice.
        void* o = nullptr;
        bool ok = patchImport(GetModuleHandleW(nullptr), "d3d12.dll", "D3D12CreateDevice", reinterpret_cast<void*>(&hookCreateDevice), &o);
        if (ok) g_oCreateDevice = reinterpret_cast<CreateDeviceFn>(o);
        logLine("layer loaded (step 2), D3D12CreateDevice import %s", ok ? "redirected" : "NOT FOUND (the program does not import it by name)");
    } else if (reason == DLL_PROCESS_DETACH && g_csInit) {
        report();
    }
    return TRUE;
}
