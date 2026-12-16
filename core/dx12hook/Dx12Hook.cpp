// CrossFire Reborn - DX12 measurement hook (stage 1).
//
// A proxy for version.dll: the game loads it from its own folder, it forwards every version.dll export to the real
// system library, and starts a background thread that
//   * waits until the game has loaded d3d12.dll,
//   * creates a throw-away DXGI swap chain just to read the address table (vtable) of the swap chain class,
//   * patches IDXGISwapChain::Present / Present1 in that shared table, so every swap chain of the game is measured,
//   * reports frame rate, 1% / 0.1% lows and video memory of the game's GPU to
//       - the log file  %LOCALAPPDATA%\CrossFireReborn\dx12_hook.log,
//       - the window title (appended text),
//       - the CrossFire Reborn core (named pipe, same message as the Vulkan layer).
// It never changes what the game renders. Anything that fails is logged and ignored.
//
// Environment switches: CFR_DX12_HOOK=0 (disable), CFR_DX12_TITLE=0 (no window title text),
// CFR_DX12_HOOK_DELAY_MS (wait after d3d12.dll appears, default 2000), CFR_DX12_HOOK_LOG (log path).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <tuple>
#include <iterator>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ----------------------------------------------------------------------------------------------------------------
// version.dll forwarding (17 exports). Each export is a tiny thunk: jmp *table[i].
// ----------------------------------------------------------------------------------------------------------------
extern "C" {
__attribute__((used)) void* cfr_ver_table[17];
}

#define CFR_THUNK(name, i) \
    ".globl cfr_v_" #name "\n" \
    "cfr_v_" #name ":\n" \
    "    jmp *cfr_ver_table+" #i "*8(%rip)\n"

__asm__(
    ".text\n"
    CFR_THUNK(GetFileVersionInfoA, 0)
    CFR_THUNK(GetFileVersionInfoByHandle, 1)
    CFR_THUNK(GetFileVersionInfoExA, 2)
    CFR_THUNK(GetFileVersionInfoExW, 3)
    CFR_THUNK(GetFileVersionInfoSizeA, 4)
    CFR_THUNK(GetFileVersionInfoSizeExA, 5)
    CFR_THUNK(GetFileVersionInfoSizeExW, 6)
    CFR_THUNK(GetFileVersionInfoSizeW, 7)
    CFR_THUNK(GetFileVersionInfoW, 8)
    CFR_THUNK(VerFindFileA, 9)
    CFR_THUNK(VerFindFileW, 10)
    CFR_THUNK(VerInstallFileA, 11)
    CFR_THUNK(VerInstallFileW, 12)
    CFR_THUNK(VerLanguageNameA, 13)
    CFR_THUNK(VerLanguageNameW, 14)
    CFR_THUNK(VerQueryValueA, 15)
    CFR_THUNK(VerQueryValueW, 16));

static const char* const kVerNames[17] = {
    "GetFileVersionInfoA", "GetFileVersionInfoByHandle", "GetFileVersionInfoExA", "GetFileVersionInfoExW",
    "GetFileVersionInfoSizeA", "GetFileVersionInfoSizeExA", "GetFileVersionInfoSizeExW", "GetFileVersionInfoSizeW",
    "GetFileVersionInfoW", "VerFindFileA", "VerFindFileW", "VerInstallFileA", "VerInstallFileW",
    "VerLanguageNameA", "VerLanguageNameW", "VerQueryValueA", "VerQueryValueW"};

static ULONG_PTR WINAPI cfrStubZero() { return 0; }

static void loadRealVersionDll() {
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring path = std::wstring(sysDir) + L"\\version.dll";
    HMODULE real = LoadLibraryW(path.c_str());
    for (int i = 0; i < 17; ++i) {
        FARPROC p = real ? GetProcAddress(real, kVerNames[i]) : nullptr;
        cfr_ver_table[i] = p ? reinterpret_cast<void*>(p) : reinterpret_cast<void*>(&cfrStubZero);
    }
}

// ----------------------------------------------------------------------------------------------------------------
// Log
// ----------------------------------------------------------------------------------------------------------------
namespace {

CRITICAL_SECTION g_logCs;
CRITICAL_SECTION g_statCs;
std::wstring g_logPath;
volatile LONG g_stop = 0;

std::wstring envW(const wchar_t* name) {
    wchar_t buf[1024]{};
    DWORD n = GetEnvironmentVariableW(name, buf, 1024);
    return (n > 0 && n < 1024) ? std::wstring(buf, n) : std::wstring();
}

void ensureLogPath() {
    std::wstring over = envW(L"CFR_DX12_HOOK_LOG");
    if (!over.empty()) {
        g_logPath = over;
        return;
    }
    std::wstring base = envW(L"LOCALAPPDATA");
    if (base.empty()) base = envW(L"TEMP");
    std::wstring dir = base + L"\\CrossFireReborn";
    CreateDirectoryW(dir.c_str(), nullptr);
    g_logPath = dir + L"\\dx12_hook.log";
}

void logf(const char* fmt, ...) {
    char msg[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[1000];
    int n = snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d] [PID %lu] %s\r\n", st.wHour, st.wMinute, st.wSecond,
                     st.wMilliseconds, GetCurrentProcessId(), msg);
    if (n <= 0) return;
    EnterCriticalSection(&g_logCs);
    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, line, static_cast<DWORD>(n), &w, nullptr);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_logCs);
}

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring exePath() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return buf;
}

std::wstring exeBaseName() {
    std::wstring p = exePath();
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

// ----------------------------------------------------------------------------------------------------------------
// Frame statistics (filled by the Present hook, read by the reporter thread)
// ----------------------------------------------------------------------------------------------------------------
constexpr size_t kRing = 600;
double g_ring[kRing];
size_t g_ringCount = 0;
size_t g_ringPos = 0;
LONGLONG g_lastQpc = 0;
LONGLONG g_lastPresentTick = 0;     // GetTickCount64-like (ms)
uint64_t g_frames = 0;
double g_lastDtMs = 0;
LONGLONG g_qpcFreq = 1;

IDXGISwapChain* g_primary = nullptr;
HWND g_hwnd = nullptr;
UINT g_width = 0, g_height = 0;
bool g_haveLuid = false;
LUID g_luid{};
volatile LONG g_deviceInfoDirty = 0;

struct SeenChain { IDXGISwapChain* sc; UINT64 area; };
SeenChain g_seen[8];
int g_seenCount = 0;

DWORD g_tlsDepth = TLS_OUT_OF_INDEXES;

struct Snapshot {
    uint64_t frames = 0;
    double instFps = 0, avgFps = 0, low1 = 0, low01 = 0, frameMs = 0;
    UINT width = 0, height = 0;
    DWORD lastPresentAgeMs = 0xFFFFFFFF;
};

double lowFps(std::vector<double>& sortedDesc, double fraction) {
    if (sortedDesc.empty()) return 0;
    size_t c = std::max<size_t>(1, static_cast<size_t>(std::ceil(static_cast<double>(sortedDesc.size()) * fraction)));
    double sum = 0;
    for (size_t i = 0; i < c; ++i) sum += sortedDesc[i];
    double avg = sum / static_cast<double>(c);
    return avg > 0.001 ? 1000.0 / avg : 0.0;
}

Snapshot takeSnapshot() {
    Snapshot s;
    std::vector<double> v;
    EnterCriticalSection(&g_statCs);
    s.frames = g_frames;
    s.frameMs = g_lastDtMs;
    s.instFps = g_lastDtMs > 0.001 ? 1000.0 / g_lastDtMs : 0;
    s.width = g_width;
    s.height = g_height;
    if (g_lastPresentTick != 0) s.lastPresentAgeMs = static_cast<DWORD>(GetTickCount64() - static_cast<ULONGLONG>(g_lastPresentTick));
    v.assign(g_ring, g_ring + g_ringCount);
    LeaveCriticalSection(&g_statCs);
    if (!v.empty()) {
        double sum = 0;
        for (double d : v) sum += d;
        double avgMs = sum / static_cast<double>(v.size());
        s.avgFps = avgMs > 0.001 ? 1000.0 / avgMs : 0;
        std::sort(v.begin(), v.end(), std::greater<double>());
        s.low1 = lowFps(v, 0.01);
        s.low01 = lowFps(v, 0.001);
    }
    return s;
}

// Called once for every swap chain pointer that is not the current primary one.
bool shouldBecomePrimary(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC& desc) {
    UINT64 area = static_cast<UINT64>(desc.BufferDesc.Width) * desc.BufferDesc.Height;
    for (int i = 0; i < g_seenCount; ++i) {
        if (g_seen[i].sc == sc) return false;   // already evaluated
    }
    if (g_seenCount < 8) g_seen[g_seenCount++] = {sc, area};
    if (!g_primary) return true;
    return area > static_cast<UINT64>(g_width) * g_height;
}

void captureDeviceLuid(IDXGISwapChain* sc) {
    ID3D12CommandQueue* q = nullptr;
    ID3D12Device* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q))) && q) {
        q->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dev));
        q->Release();
    }
    if (dev) {
        g_luid = dev->GetAdapterLuid();
        g_haveLuid = true;
        dev->Release();
    }
}

// Registry state shared by the Present hook and the command list hooks.
CRITICAL_SECTION g_regCs;
bool g_regInit = false;
std::vector<uintptr_t> g_frameRts;                            // render targets bound this frame (unique)
uint64_t g_frameRtBytes = 0, g_lastFrameRtCount = 0, g_lastFrameRtBytes = 0;

// Cross-frame dependency measurement (decides whether AFR over two cards can work): resources written by the GPU in
// frame N and touched again in frame N+1 would have to be copied between the cards.
std::unordered_set<uintptr_t> g_wCur, g_tCur, g_wPrev;
uint64_t g_depSumWT = 0, g_depSumWW = 0, g_depSumW = 0, g_depCntWT = 0, g_depFrames = 0, g_depMaxWT = 0;
uint64_t g_resBytesLookup(uintptr_t r);

// Frame trace (marker file cfr_dx12_trace.txt); implementation in Dx12TraceImpl.inc
volatile LONG g_trOn = 0, g_trFrameActive = 0;
void trRegister(void* res, const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* d, int kind, void* heap);
void trHeap(void* heap, const D3D12_HEAP_DESC* d);
void trQueueType(void* q, int type);
void trOnPresent();
void trDraw(void* l, bool indexed, uint32_t count, uint32_t inst);
void trDisp(void* l, uint32_t x, uint32_t y, uint32_t z);
void trInd(void* l, void* sig, uint32_t maxCount, bool withCount);
void trCopyBuf(void* l, void* dst, void* src, uint64_t n);
void trCopyOther(void* l, void* dst, void* src, bool tex);
void trBarrier(void* l, UINT n, const void* b);
void trRts(void* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtv, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv);
void trBegin(void* l, const std::string& name);
void trExec(void* q, UINT n);
void trWriteReport();
void trDescHeap(ID3D12Device* dev, const D3D12_DESCRIPTOR_HEAP_DESC* desc, void* heap);
extern volatile LONG g_trState;

void onPresent(IDXGISwapChain* sc) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    if (sc != g_primary) {
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(sc->GetDesc(&d)) && shouldBecomePrimary(sc, d)) {
            EnterCriticalSection(&g_statCs);
            g_primary = sc;
            g_hwnd = d.OutputWindow;
            g_width = d.BufferDesc.Width;
            g_height = d.BufferDesc.Height;
            g_ringCount = 0;
            g_ringPos = 0;
            g_lastQpc = 0;
            g_frames = 0;
            g_haveLuid = false;
            LeaveCriticalSection(&g_statCs);
            captureDeviceLuid(sc);
            InterlockedExchange(&g_deviceInfoDirty, 1);
        }
        if (sc != g_primary) return;
    }

    EnterCriticalSection(&g_statCs);
    if (g_lastQpc != 0) {
        double dtMs = static_cast<double>(now.QuadPart - g_lastQpc) * 1000.0 / static_cast<double>(g_qpcFreq);
        if (dtMs >= 0.05 && dtMs <= 2000.0) {
            g_ring[g_ringPos] = dtMs;
            g_ringPos = (g_ringPos + 1) % kRing;
            if (g_ringCount < kRing) g_ringCount++;
            g_lastDtMs = dtMs;
            g_frames++;
        }
    }
    g_lastQpc = now.QuadPart;
    g_lastPresentTick = static_cast<LONGLONG>(GetTickCount64());
    LeaveCriticalSection(&g_statCs);
    if (g_trOn) trOnPresent();
    if (g_regInit) {
        EnterCriticalSection(&g_regCs);
        {
            uint64_t wt = 0, ww = 0, w = 0, cwt = 0;
            for (uintptr_t r : g_wCur) {
                const uint64_t b = g_resBytesLookup(r);
                w += b;
                if (g_wPrev.count(r)) ww += b;
            }
            for (uintptr_t r : g_wPrev) if (g_tCur.count(r)) { wt += g_resBytesLookup(r); ++cwt; }
            if (!g_wPrev.empty()) {
                g_depSumWT += wt; g_depSumWW += ww; g_depSumW += w; g_depCntWT += cwt; ++g_depFrames;
                g_depMaxWT = std::max(g_depMaxWT, wt);
            }
            g_wPrev.swap(g_wCur);
            g_wCur.clear();
            g_tCur.clear();
        }
        g_lastFrameRtCount = g_frameRts.size();
        g_lastFrameRtBytes = g_frameRtBytes;
        g_frameRts.clear();
        g_frameRtBytes = 0;
        LeaveCriticalSection(&g_regCs);
    }
}

// ----------------------------------------------------------------------------------------------------------------
// Present hooks (shared swap chain vtable)
// ----------------------------------------------------------------------------------------------------------------
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
PresentFn g_origPresent = nullptr;
Present1Fn g_origPresent1 = nullptr;

HRESULT STDMETHODCALLTYPE hookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    const uintptr_t depth = reinterpret_cast<uintptr_t>(TlsGetValue(g_tlsDepth));
    TlsSetValue(g_tlsDepth, reinterpret_cast<LPVOID>(depth + 1));
    if (depth == 0 && !(flags & DXGI_PRESENT_TEST)) onPresent(sc);
    HRESULT hr = g_origPresent(sc, sync, flags);
    TlsSetValue(g_tlsDepth, reinterpret_cast<LPVOID>(depth));
    return hr;
}

HRESULT STDMETHODCALLTYPE hookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    const uintptr_t depth = reinterpret_cast<uintptr_t>(TlsGetValue(g_tlsDepth));
    TlsSetValue(g_tlsDepth, reinterpret_cast<LPVOID>(depth + 1));
    if (depth == 0 && !(flags & DXGI_PRESENT_TEST)) onPresent(sc);
    HRESULT hr = g_origPresent1(sc, sync, flags, p);
    TlsSetValue(g_tlsDepth, reinterpret_cast<LPVOID>(depth));
    return hr;
}

bool patchSlot(void** slot, void* hook, void** orig) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *orig = *slot;
    *slot = hook;
    DWORD tmp = 0;
    VirtualProtect(slot, sizeof(void*), old, &tmp);
    return true;
}

// ----------------------------------------------------------------------------------------------------------------
// Device / queue hooks: what does the game create? (counters only, nothing is changed)
// ----------------------------------------------------------------------------------------------------------------
volatile LONG64 g_bufBytes = 0, g_texBytes = 0, g_rtdsBytes = 0, g_uavTexBytes = 0, g_uploadBytes = 0, g_readbackBytes = 0;
volatile LONG64 g_heapBytes = 0, g_heapCount = 0, g_placedCount = 0, g_reservedCount = 0, g_committedCount = 0;
volatile LONG64 g_queueDirect = 0, g_queueCompute = 0, g_queueCopy = 0, g_execCalls = 0, g_execLists = 0;
volatile LONG64 g_resourceHooksOn = 0;

using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                     const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
using CreatePlacedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
                                                  D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateReservedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateQueueFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
CreateCommittedFn g_origCommitted = nullptr;
CreateHeapFn g_origHeap = nullptr;
CreatePlacedFn g_origPlaced = nullptr;
CreateReservedFn g_origReserved = nullptr;
CreateQueueFn g_origQueue = nullptr;
ExecFn g_origExec = nullptr;

unsigned bitsPerPixel(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT: return 128;
        case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT: return 96;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return 64;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT: return 16;
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_A8_UNORM: case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16: case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB: return 8;
        case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: return 4;
        default: return 32;   // 8:8:8:8, 10:10:10:2, 11:11:10, 32-bit depth/float and the rest
    }
}

uint64_t estimateBytes(const D3D12_RESOURCE_DESC& d) {
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return d.Width;
    uint64_t w = d.Width, h = d.Height, depth = 1, layers = 1;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) depth = d.DepthOrArraySize; else layers = d.DepthOrArraySize;
    uint64_t base = w * h * depth * layers * bitsPerPixel(d.Format) / 8;
    base *= std::max<UINT>(d.SampleDesc.Count, 1u);
    if (d.MipLevels != 1) base = base * 4 / 3;
    return base;
}

void countResource(const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* d) {
    if (!d) return;
    InterlockedIncrement64(&g_committedCount);
    const uint64_t bytes = estimateBytes(*d);
    const D3D12_HEAP_TYPE t = hp ? hp->Type : D3D12_HEAP_TYPE_DEFAULT;
    if (t == D3D12_HEAP_TYPE_UPLOAD) { InterlockedAdd64(&g_uploadBytes, static_cast<LONG64>(bytes)); return; }
    if (t == D3D12_HEAP_TYPE_READBACK) { InterlockedAdd64(&g_readbackBytes, static_cast<LONG64>(bytes)); return; }
    if (d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) InterlockedAdd64(&g_bufBytes, static_cast<LONG64>(bytes));
    else if (d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        InterlockedAdd64(&g_rtdsBytes, static_cast<LONG64>(bytes));
    else if (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) InterlockedAdd64(&g_uavTexBytes, static_cast<LONG64>(bytes));
    else InterlockedAdd64(&g_texBytes, static_cast<LONG64>(bytes));
}

// ----------------------------------------------------------------------------------------------------------------
// Residency priority: when video memory is over budget Windows moves resources to system memory. Render targets, depth
// buffers and UAV textures are used by every frame, so they get a higher priority and cold data is evicted first.
// ----------------------------------------------------------------------------------------------------------------
using SetPrioFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, ID3D12Pageable* const*, const D3D12_RESIDENCY_PRIORITY*);
SetPrioFn g_origSetPrio = nullptr;
volatile LONG64 g_gamePrioCalls = 0, g_ourPrioObjects = 0, g_ourPrioBytes = 0;
volatile LONG g_residencyOn = 1;

HRESULT STDMETHODCALLTYPE hookSetPrio(ID3D12Device* dev, UINT n, ID3D12Pageable* const* objs, const D3D12_RESIDENCY_PRIORITY* prios) {
    InterlockedAdd64(&g_gamePrioCalls, static_cast<LONG64>(n));
    return g_origSetPrio(dev, n, objs, prios);
}

void raisePriority(ID3D12Device* dev, void* pageable, uint64_t bytes) {
    if (!g_residencyOn || !g_origSetPrio || !pageable || !dev) return;
    ID3D12Pageable* p = static_cast<ID3D12Pageable*>(pageable);
    const D3D12_RESIDENCY_PRIORITY pr = static_cast<D3D12_RESIDENCY_PRIORITY>(0xa0010000u);   // HIGH
    if (SUCCEEDED(g_origSetPrio(dev, 1, &p, &pr))) {
        InterlockedIncrement64(&g_ourPrioObjects);
        InterlockedAdd64(&g_ourPrioBytes, static_cast<LONG64>(bytes));
    }
}

bool isHotResource(const D3D12_RESOURCE_DESC* d) {
    if (!d || d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return false;
    return (d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0;
}

void registerResource(void* res, const D3D12_RESOURCE_DESC* d);

HRESULT STDMETHODCALLTYPE hookCommitted(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                        const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID iid, void** out) {
    HRESULT hr = g_origCommitted(dev, hp, hf, d, st, cv, iid, out);
    if (SUCCEEDED(hr)) {
        countResource(hp, d);
        if (g_trOn && out && *out && d) trRegister(*out, hp, d, 0, nullptr);
        if (out && *out && d && (!hp || hp->Type == D3D12_HEAP_TYPE_DEFAULT)) {
            registerResource(*out, d);
            if (isHotResource(d)) raisePriority(dev, *out, estimateBytes(*d));
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookHeap(ID3D12Device* dev, const D3D12_HEAP_DESC* d, REFIID iid, void** out) {
    HRESULT hr = g_origHeap(dev, d, iid, out);
    if (SUCCEEDED(hr) && d && out && *out && d->Properties.Type == D3D12_HEAP_TYPE_DEFAULT && ((d->Flags & D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES) == D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES))
        raisePriority(dev, *out, d->SizeInBytes);
    if (g_trOn && SUCCEEDED(hr) && d && out && *out) trHeap(*out, d);
    if (SUCCEEDED(hr) && d) {
        InterlockedIncrement64(&g_heapCount);
        if (d->Properties.Type == D3D12_HEAP_TYPE_UPLOAD) InterlockedAdd64(&g_uploadBytes, static_cast<LONG64>(d->SizeInBytes));
        else if (d->Properties.Type == D3D12_HEAP_TYPE_READBACK) InterlockedAdd64(&g_readbackBytes, static_cast<LONG64>(d->SizeInBytes));
        else InterlockedAdd64(&g_heapBytes, static_cast<LONG64>(d->SizeInBytes));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookPlaced(ID3D12Device* dev, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* d,
                                     D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID iid, void** out) {
    HRESULT hr = g_origPlaced(dev, h, off, d, st, cv, iid, out);
    if (SUCCEEDED(hr)) {
        InterlockedIncrement64(&g_placedCount);
        if (out && *out && d) registerResource(*out, d);
        if (g_trOn && out && *out && d) trRegister(*out, nullptr, d, 1, h);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hookReserved(ID3D12Device* dev, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st,
                                       const D3D12_CLEAR_VALUE* cv, REFIID iid, void** out) {
    HRESULT hr = g_origReserved(dev, d, st, cv, iid, out);
    if (SUCCEEDED(hr)) InterlockedIncrement64(&g_reservedCount);
    if (g_trOn && SUCCEEDED(hr) && out && *out && d) trRegister(*out, nullptr, d, 2, nullptr);
    return hr;
}

void regQueue(ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE t);

HRESULT STDMETHODCALLTYPE hookQueue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* d, REFIID iid, void** out) {
    HRESULT hr = g_origQueue(dev, d, iid, out);
    if (SUCCEEDED(hr) && d) {
        if (out && *out) regQueue(static_cast<ID3D12CommandQueue*>(*out), d->Type);
        if (g_trOn && out && *out) trQueueType(*out, static_cast<int>(d->Type));
        if (d->Type == D3D12_COMMAND_LIST_TYPE_DIRECT) InterlockedIncrement64(&g_queueDirect);
        else if (d->Type == D3D12_COMMAND_LIST_TYPE_COMPUTE) InterlockedIncrement64(&g_queueCompute);
        else if (d->Type == D3D12_COMMAND_LIST_TYPE_COPY) InterlockedIncrement64(&g_queueCopy);
    }
    return hr;
}

// ----------------------------------------------------------------------------------------------------------------
// GPU timing per ExecuteCommandLists batch (enabled by the file cfr_dx12_timing.txt next to the game exe).
// A tiny list with a GPU timestamp is submitted before every batch on the game's DIRECT and COMPUTE queues; the time of
// a batch is the difference of two neighbouring stamps (it includes waits on other queues). Each batch is described by
// what its lists contain (draws, dispatches, indirect, copies, bytes written/read according to resource barriers).
// ----------------------------------------------------------------------------------------------------------------
struct VpCnt { uint32_t w = 0, h = 0, n = 0; };
struct ListStat { uint32_t draws = 0, disp = 0, ind = 0, copies = 0; uint64_t wbytes = 0, rbytes = 0; uint32_t cw = 0, ch = 0; VpCnt vp[4]; };
static void vpAdd(VpCnt* vp, uint32_t w, uint32_t h, uint32_t n) {
    if (!w || !n) return;
    int slot = -1, minI = 0;
    for (int i = 0; i < 4; ++i) {
        if (vp[i].w == w && vp[i].h == h) { vp[i].n += n; return; }
        if (!vp[i].w && slot < 0) slot = i;
        if (vp[i].n < vp[minI].n) minI = i;
    }
    if (slot < 0) slot = minI;
    vp[slot] = {w, h, n};
}
CRITICAL_SECTION g_lsCs;
bool g_lsInit = false;
std::unordered_map<void*, ListStat> g_ls;
volatile LONG g_timingOn = 0;

enum LsField { LS_DRAW, LS_DISP, LS_IND, LS_COPY };
void lsNote(void* l, LsField f) {
    if (!g_timingOn) return;
    EnterCriticalSection(&g_lsCs);
    ListStat& st = g_ls[l];
    if (f == LS_DRAW) st.draws++; else if (f == LS_DISP) st.disp++; else if (f == LS_IND) st.ind++; else st.copies++;
    if (f == LS_DRAW || f == LS_IND) vpAdd(st.vp, st.cw, st.ch, 1);
    LeaveCriticalSection(&g_lsCs);
}
void lsViewport(void* l, UINT n, const D3D12_VIEWPORT* v) {
    if (!g_timingOn || !v || !n) return;
    EnterCriticalSection(&g_lsCs);
    ListStat& st = g_ls[l];
    st.cw = static_cast<uint32_t>(v[0].Width + 0.5f);
    st.ch = static_cast<uint32_t>(v[0].Height + 0.5f);
    LeaveCriticalSection(&g_lsCs);
}
void lsBytes(void* l, uint64_t w, uint64_t r) {
    if (!g_timingOn || (!w && !r)) return;
    EnterCriticalSection(&g_lsCs);
    ListStat& st = g_ls[l];
    st.wbytes += w; st.rbytes += r;
    LeaveCriticalSection(&g_lsCs);
}

constexpr uint32_t kStamps = 4096, kSeg = 32, kSegs = kStamps / kSeg;
struct BatchMeta { uint32_t lists = 0, draws = 0, disp = 0, ind = 0, copies = 0; uint64_t wbytes = 0, rbytes = 0, frame = 0; VpCnt vp[4]; };
struct Stamper {
    ID3D12CommandQueue* q = nullptr;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12QueryHeap* heap = nullptr;
    ID3D12Resource* rb = nullptr;
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* stamp[kStamps] = {};
    ID3D12GraphicsCommandList* res[kSegs] = {};
    ID3D12Fence* fence = nullptr;
    UINT64 freq = 1;
    volatile LONG ready = 0;
    CRITICAL_SECTION cs;
    uint64_t next = 0;
    uint64_t nextEnd = kSeg;   // next segment end (stamp index) to read
    BatchMeta meta[kStamps];
};
constexpr int kMaxQ = 6;
struct QReg { ID3D12CommandQueue* q; D3D12_COMMAND_LIST_TYPE type; };
QReg g_qreg[kMaxQ] = {};
volatile LONG g_qregCount = 0;
Stamper* g_st[kMaxQ] = {};

// aggregated results for the log
struct BatchRes { int queue; uint64_t frame; uint32_t idx; double ms; BatchMeta m; };
CRITICAL_SECTION g_resCs;
std::vector<BatchRes> g_batchRes;   // since the last log line
uint64_t g_batchTotal = 0;

void regQueue(ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE t) {
    LONG n = g_qregCount;
    if (n >= kMaxQ) return;
    g_qreg[n] = {q, t};
    InterlockedIncrement(&g_qregCount);
}

void createStamper(int qi) {
    Stamper* st = new Stamper();
    InitializeCriticalSection(&st->cs);
    st->q = g_qreg[qi].q;
    st->type = g_qreg[qi].type;
    ID3D12Device* dev = nullptr;
    if (FAILED(st->q->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))) || !dev) { delete st; return; }
    if (FAILED(st->q->GetTimestampFrequency(&st->freq)) || st->freq == 0) { delete st; return; }
    D3D12_QUERY_HEAP_DESC qh{};
    qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = kStamps;
    qh.NodeMask = 0;
    if (FAILED(dev->CreateQueryHeap(&qh, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&st->heap)))) { logf("timing: CreateQueryHeap failed"); delete st; return; }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 65536; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&st->rb)))) {
        logf("timing: readback buffer failed"); delete st; return;
    }
    if (FAILED(dev->CreateCommandAllocator(st->type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&st->al)))) { delete st; return; }
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&st->fence)))) { delete st; return; }
    for (uint32_t i = 0; i < kStamps; ++i) {
        if (FAILED(dev->CreateCommandList(0, st->type, st->al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&st->stamp[i])))) { logf("timing: stamp list %u failed", i); delete st; return; }
        st->stamp[i]->EndQuery(st->heap, D3D12_QUERY_TYPE_TIMESTAMP, i);
        st->stamp[i]->Close();
    }
    for (uint32_t k = 0; k < kSegs; ++k) {
        if (FAILED(dev->CreateCommandList(0, st->type, st->al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&st->res[k])))) { delete st; return; }
        const UINT64 off = static_cast<UINT64>(k) * 33 * 8;
        if (k > 0) {
            st->res[k]->ResolveQueryData(st->heap, D3D12_QUERY_TYPE_TIMESTAMP, (k - 1) * kSeg, 33, st->rb, off);
        } else {
            st->res[k]->ResolveQueryData(st->heap, D3D12_QUERY_TYPE_TIMESTAMP, kStamps - kSeg, kSeg, st->rb, off);
            st->res[k]->ResolveQueryData(st->heap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, st->rb, off + kSeg * 8);
        }
        st->res[k]->Close();
    }
    g_st[qi] = st;
    InterlockedExchange(&st->ready, 1);
    logf("timing: stamper ready on queue %d (%s), frequency %llu Hz", qi, st->type == D3D12_COMMAND_LIST_TYPE_DIRECT ? "direct" : "compute", static_cast<unsigned long long>(st->freq));
}

// reporter thread: create stampers, read finished segments
void timingPoll() {
    if (!g_timingOn) return;
    for (int i = 0; i < g_qregCount && i < kMaxQ; ++i)
        if (!g_st[i] && g_qreg[i].type == D3D12_COMMAND_LIST_TYPE_DIRECT) createStamper(i);   // direct queue only: stamping the compute queue is not worth the risk
    for (int i = 0; i < kMaxQ; ++i) {
        Stamper* st = g_st[i];
        if (!st || !st->ready) continue;
        const uint64_t cv = st->fence->GetCompletedValue();
        if (cv > st->nextEnd + (kStamps - 3 * kSeg)) st->nextEnd = (cv / kSeg) * kSeg;   // fell behind: skip
        while (st->nextEnd <= cv) {
            const uint64_t e = st->nextEnd;
            const uint32_t k = static_cast<uint32_t>((e / kSeg) % kSegs);
            void* p = nullptr;
            D3D12_RANGE rr{static_cast<SIZE_T>(k) * 33 * 8, static_cast<SIZE_T>(k) * 33 * 8 + 33 * 8};
            if (SUCCEEDED(st->rb->Map(0, &rr, &p))) {
                const uint64_t* ts = reinterpret_cast<const uint64_t*>(static_cast<const char*>(p) + static_cast<size_t>(k) * 33 * 8);
                EnterCriticalSection(&st->cs);
                std::vector<BatchRes> local;
                for (uint32_t j = 0; j < kSeg; ++j) {
                    const uint64_t idx = e - kSeg + j;
                    if (ts[j + 1] < ts[j]) continue;
                    BatchRes br{};
                    br.queue = i;
                    br.idx = static_cast<uint32_t>(idx);
                    br.ms = static_cast<double>(ts[j + 1] - ts[j]) * 1000.0 / static_cast<double>(st->freq);
                    br.m = st->meta[idx % kStamps];
                    br.frame = br.m.frame;
                    local.push_back(br);
                }
                LeaveCriticalSection(&st->cs);
                D3D12_RANGE wr{0, 0};
                st->rb->Unmap(0, &wr);
                EnterCriticalSection(&g_resCs);
                for (auto& b : local) { if (g_batchRes.size() < 200000) g_batchRes.push_back(b); ++g_batchTotal; }
                LeaveCriticalSection(&g_resCs);
            }
            st->nextEnd += kSeg;
        }
    }
}

void timingLog() {
    if (!g_timingOn) return;
    std::vector<BatchRes> v;
    EnterCriticalSection(&g_resCs);
    v.swap(g_batchRes);
    LeaveCriticalSection(&g_resCs);
    if (v.size() < 20) { logf("timing: only %zu batches measured in this window", v.size()); return; }
    uint64_t fmin = ~0ull, fmax = 0;
    for (auto& b : v) { fmin = std::min(fmin, b.frame); fmax = std::max(fmax, b.frame); }
    const double nf = static_cast<double>(std::max<uint64_t>(fmax - fmin, 1));
    // totals per class and per queue (per frame)
    double msG[kMaxQ] = {}, msC[kMaxQ] = {}, msM[kMaxQ] = {}, msO[kMaxQ] = {};
    double draws = 0, disp = 0, ind = 0, wb = 0, rb = 0;
    for (auto& b : v) {
        const bool g = b.m.draws > 0, c = (b.m.disp > 0 || b.m.ind > 0);
        double* t = (g && c) ? msM : g ? msG : c ? msC : msO;
        t[b.queue] += b.ms;
        draws += b.m.draws; disp += b.m.disp; ind += b.m.ind;
        wb += static_cast<double>(b.m.wbytes); rb += static_cast<double>(b.m.rbytes);
    }
    for (int q = 0; q < kMaxQ; ++q) {
        const double all = msG[q] + msC[q] + msM[q] + msO[q];
        if (all <= 0) continue;
        logf("timing queue %d (%s), per frame: %.2f ms = draw-only batches %.2f | compute-only %.2f | mixed %.2f | other %.2f", q,
             g_st[q] && g_st[q]->type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute" : "direct", all / nf, msG[q] / nf, msC[q] / nf, msM[q] / nf, msO[q] / nf);
    }
    logf("timing contents per frame: %.0f draws, %.0f dispatches, %.0f indirect | barrier-written %.0f MB, barrier-read %.0f MB | %zu batches over %.0f frames",
         draws / nf, disp / nf, ind / nf, wb / nf / 1048576.0, rb / nf / 1048576.0, v.size(), nf);
    // one typical frame in detail: the frame with the median total direct-queue time
    std::map<uint64_t, double> perFrame;
    for (auto& b : v) if (b.queue >= 0 && g_st[b.queue] && g_st[b.queue]->type == D3D12_COMMAND_LIST_TYPE_DIRECT) perFrame[b.frame] += b.ms;
    std::vector<std::pair<double, uint64_t>> pf;
    for (auto& kv : perFrame) if (kv.first > fmin && kv.first < fmax) pf.emplace_back(kv.second, kv.first);
    if (pf.empty()) return;
    std::sort(pf.begin(), pf.end());
    const uint64_t pick = pf[pf.size() / 2].second;
    std::vector<BatchRes> one;
    for (auto& b : v) if (b.frame == pick) one.push_back(b);
    std::sort(one.begin(), one.end(), [](const BatchRes& a, const BatchRes& b) { return a.queue != b.queue ? a.queue < b.queue : a.idx < b.idx; });
    std::string line;
    int shown = 0;
    for (auto& b : one) {
        if (b.ms < 0.15 && shown >= 12) continue;
        char buf[200];
        int top = 0;
        for (int k = 1; k < 4; ++k) if (b.m.vp[k].n > b.m.vp[top].n) top = k;
        snprintf(buf, sizeof(buf), "%sq%d:%.2fms[%ul d%u c%u i%u cp%u w%.0f r%.0f vp%ux%u:%u]", shown ? " " : "", b.queue, b.ms, b.m.lists, b.m.draws, b.m.disp, b.m.ind, b.m.copies,
                 static_cast<double>(b.m.wbytes) / 1048576.0, static_cast<double>(b.m.rbytes) / 1048576.0, b.m.vp[top].w, b.m.vp[top].h, b.m.vp[top].n);
        line += buf;
        if (++shown >= 60) break;
    }
    {   // all batches of this frame, and the per-viewport totals over the whole window
        std::string all;
        int cnt = 0;
        for (auto& b : one) {
            int top = 0;
            for (int k = 1; k < 4; ++k) if (b.m.vp[k].n > b.m.vp[top].n) top = k;
            char buf[120];
            snprintf(buf, sizeof(buf), "%.3f,%u,%u,%u,%u,%ux%u:%u;", b.ms, b.m.lists, b.m.draws, b.m.disp, b.m.ind, b.m.vp[top].w, b.m.vp[top].h, b.m.vp[top].n);
            all += buf;
            if (++cnt % 25 == 0) { logf("timing batches (ms,lists,draws,disp,ind,vp): %s", all.c_str()); all.clear(); }
        }
        if (!all.empty()) logf("timing batches (ms,lists,draws,disp,ind,vp): %s", all.c_str());
        std::map<std::pair<uint32_t, uint32_t>, std::pair<double, uint64_t>> byVp;   // dominant viewport -> ms, batches
        double noDraw = 0;
        for (auto& b : v) {
            if (!(g_st[b.queue] && g_st[b.queue]->type == D3D12_COMMAND_LIST_TYPE_DIRECT)) continue;
            int top = 0;
            for (int k = 1; k < 4; ++k) if (b.m.vp[k].n > b.m.vp[top].n) top = k;
            if (!b.m.vp[top].n) { noDraw += b.ms; continue; }
            auto& e = byVp[{b.m.vp[top].w, b.m.vp[top].h}];
            e.first += b.ms; e.second++;
        }
        for (auto& kv : byVp) logf("timing by dominant viewport %ux%u: %.2f ms per frame in %llu batches", kv.first.first, kv.first.second, kv.second.first / nf, static_cast<unsigned long long>(kv.second.second));
        logf("timing batches without draws: %.2f ms per frame", noDraw / nf);
    }
    logf("timing frame map (frame %llu, %zu batches; ms [lists draws dispatch indirect copies writtenMB readMB]): %s", static_cast<unsigned long long>(pick), one.size(), line.c_str());
}

void STDMETHODCALLTYPE hookExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    InterlockedIncrement64(&g_execCalls);
    InterlockedAdd64(&g_execLists, static_cast<LONG64>(n));
    if (g_trFrameActive) trExec(q, n);
    Stamper* st = nullptr;
    if (g_timingOn) {
        // queues created before the hook was installed were never registered: register on first use
        bool known = false;
        for (int i = 0; i < g_qregCount && i < kMaxQ; ++i) if (g_qreg[i].q == q) { known = true; break; }
        if (!known && g_lsInit) {
            EnterCriticalSection(&g_lsCs);
            for (int i = 0; i < g_qregCount && i < kMaxQ; ++i) if (g_qreg[i].q == q) known = true;
            if (!known) {
                const D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
                regQueue(q, qd.Type);
                logf("timing: registered queue %p (type %d) on first use", static_cast<void*>(q), static_cast<int>(qd.Type));
            }
            LeaveCriticalSection(&g_lsCs);
        }
        for (int i = 0; i < kMaxQ; ++i) if (g_st[i] && g_st[i]->q == q && g_st[i]->ready) { st = g_st[i]; break; }
    }
    if (!st) { g_origExec(q, n, lists); return; }
    BatchMeta bm{};
    bm.lists = n;
    EnterCriticalSection(&g_lsCs);
    for (UINT i = 0; i < n; ++i) {
        auto it = g_ls.find(lists[i]);
        if (it == g_ls.end()) continue;
        bm.draws += it->second.draws; bm.disp += it->second.disp; bm.ind += it->second.ind; bm.copies += it->second.copies;
        bm.wbytes += it->second.wbytes; bm.rbytes += it->second.rbytes;
        for (int k = 0; k < 4; ++k) vpAdd(bm.vp, it->second.vp[k].w, it->second.vp[k].h, it->second.vp[k].n);
        // the list keeps its last viewport for the next use only until Reset; drop the record
        g_ls.erase(it);
    }
    LeaveCriticalSection(&g_lsCs);
    bm.frame = g_frames;
    EnterCriticalSection(&st->cs);
    const uint64_t sidx = st->next++;
    st->meta[sidx % kStamps] = bm;
    ID3D12CommandList* sl[1] = {st->stamp[sidx % kStamps]};
    g_origExec(q, 1, sl);
    if (sidx > 0 && sidx % kSeg == 0) {
        ID3D12CommandList* rl[1] = {st->res[(sidx / kSeg) % kSegs]};
        g_origExec(q, 1, rl);
        q->Signal(st->fence, sidx);
    }
    g_origExec(q, n, lists);
    LeaveCriticalSection(&st->cs);
}

// ----------------------------------------------------------------------------------------------------------------
// Frame composition: command list calls, render targets, descriptor heaps (observation only)
// ----------------------------------------------------------------------------------------------------------------
volatile LONG64 g_cDraw = 0, g_cDrawIdx = 0, g_cDispatch = 0, g_cCopyBuf = 0, g_cCopyTex = 0, g_cCopyRes = 0;
volatile LONG64 g_cBarrierCalls = 0, g_cBarriers = 0, g_cSetHeaps = 0, g_cExecIndirect = 0, g_cBuildAS = 0, g_cDispatchRays = 0;
volatile LONG64 g_copyBufBytes = 0, g_cRtSet = 0, g_cCmdLists = 0, g_cDescHeaps = 0;
volatile LONG64 g_descHeapSlotsCbvSrvUav = 0, g_descHeapSlotsSampler = 0, g_descHeapSlotsRtv = 0, g_descHeapSlotsDsv = 0, g_descHeapShaderVisible = 0;
volatile LONG64 g_cRtvCreate = 0, g_cDsvCreate = 0;
volatile LONG64 g_listHooksOn = 0;

struct ResInfo { uint64_t bytes; bool rtds; };
std::unordered_map<uintptr_t, ResInfo> g_resources;           // resource pointer -> size
std::unordered_map<uintptr_t, uintptr_t> g_viewToResource;    // RTV/DSV CPU descriptor -> resource
volatile LONG64 g_uniqueRtEver = 0;
std::unordered_map<uintptr_t, bool> g_rtEverSeen;

void regInit() { if (!g_regInit) { InitializeCriticalSection(&g_regCs); g_regInit = true; } }

void registerResource(void* res, const D3D12_RESOURCE_DESC* d) {
    if (!res || !d) return;
    const bool rtds = (d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    EnterCriticalSection(&g_regCs);
    if (g_resources.size() < 400000) g_resources[reinterpret_cast<uintptr_t>(res)] = {estimateBytes(*d), rtds};
    LeaveCriticalSection(&g_regCs);
}

using CreateRtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateDescHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using CreateCmdListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                                   ID3D12PipelineState*, REFIID, void**);
CreateRtvFn g_origRtv = nullptr, g_origDsv = nullptr;
CreateDescHeapFn g_origDescHeap = nullptr;
CreateCmdListFn g_origCmdList = nullptr;

void trackView(ID3D12Resource* res, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!res) return;
    EnterCriticalSection(&g_regCs);
    g_viewToResource[h.ptr] = reinterpret_cast<uintptr_t>(res);
    LeaveCriticalSection(&g_regCs);
}
void STDMETHODCALLTYPE hookRtv(ID3D12Device* d, ID3D12Resource* r, const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    InterlockedIncrement64(&g_cRtvCreate);
    trackView(r, h);
    g_origRtv(d, r, desc, h);
}
void STDMETHODCALLTYPE hookDsv(ID3D12Device* d, ID3D12Resource* r, const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    InterlockedIncrement64(&g_cDsvCreate);
    trackView(r, h);
    g_origDsv(d, r, desc, h);
}
HRESULT STDMETHODCALLTYPE hookDescHeap(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out) {
    HRESULT hr = g_origDescHeap(d, desc, iid, out);
    if (g_trOn && SUCCEEDED(hr) && desc && out && *out) trDescHeap(d, desc, *out);
    if (SUCCEEDED(hr) && desc) {
        InterlockedIncrement64(&g_cDescHeaps);
        switch (desc->Type) {
            case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: InterlockedAdd64(&g_descHeapSlotsCbvSrvUav, desc->NumDescriptors); break;
            case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: InterlockedAdd64(&g_descHeapSlotsSampler, desc->NumDescriptors); break;
            case D3D12_DESCRIPTOR_HEAP_TYPE_RTV: InterlockedAdd64(&g_descHeapSlotsRtv, desc->NumDescriptors); break;
            case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: InterlockedAdd64(&g_descHeapSlotsDsv, desc->NumDescriptors); break;
            default: break;
        }
        if (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) InterlockedIncrement64(&g_descHeapShaderVisible);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE hookCmdList(ID3D12Device* d, UINT mask, D3D12_COMMAND_LIST_TYPE t, ID3D12CommandAllocator* a,
                                      ID3D12PipelineState* p, REFIID iid, void** out) {
    HRESULT hr = g_origCmdList(d, mask, t, a, p, iid, out);
    if (SUCCEEDED(hr)) InterlockedIncrement64(&g_cCmdLists);
    return hr;
}

// command list vtable (shared by all lists)
using VoidFn = void*;
void* g_orig[80] = {};

void STDMETHODCALLTYPE hookDraw(void* l, UINT a, UINT b, UINT c, UINT d) {
    InterlockedIncrement64(&g_cDraw);
    lsNote(l, LS_DRAW);
    if (g_trFrameActive) trDraw(l, false, a, b);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT)>(g_orig[12])(l, a, b, c, d);
}
void STDMETHODCALLTYPE hookDrawIdx(void* l, UINT a, UINT b, UINT c, INT d, UINT e) {
    InterlockedIncrement64(&g_cDrawIdx);
    lsNote(l, LS_DRAW);
    if (g_trFrameActive) trDraw(l, true, a, b);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, INT, UINT)>(g_orig[13])(l, a, b, c, d, e);
}
void STDMETHODCALLTYPE hookDispatch(void* l, UINT x, UINT y, UINT z) {
    InterlockedIncrement64(&g_cDispatch);
    lsNote(l, LS_DISP);
    if (g_trFrameActive) trDisp(l, x, y, z);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT)>(g_orig[14])(l, x, y, z);
}
void STDMETHODCALLTYPE hookCopyBuf(void* l, void* dst, UINT64 dOff, void* src, UINT64 sOff, UINT64 n) {
    InterlockedIncrement64(&g_cCopyBuf);
    lsNote(l, LS_COPY);
    InterlockedAdd64(&g_copyBufBytes, static_cast<LONG64>(n));
    if (g_trFrameActive) trCopyBuf(l, dst, src, n);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64)>(g_orig[15])(l, dst, dOff, src, sOff, n);
}
void STDMETHODCALLTYPE hookCopyTex(void* l, const void* dst, UINT x, UINT y, UINT z, const void* src, const void* box) {
    InterlockedIncrement64(&g_cCopyTex);
    lsNote(l, LS_COPY);
    if (g_trFrameActive) trCopyOther(l, dst ? static_cast<const D3D12_TEXTURE_COPY_LOCATION*>(dst)->pResource : nullptr, src ? static_cast<const D3D12_TEXTURE_COPY_LOCATION*>(src)->pResource : nullptr, true);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, const void*, UINT, UINT, UINT, const void*, const void*)>(g_orig[16])(l, dst, x, y, z, src, box);
}
void STDMETHODCALLTYPE hookCopyRes(void* l, void* dst, void* src) {
    InterlockedIncrement64(&g_cCopyRes);
    lsNote(l, LS_COPY);
    if (g_trFrameActive) trCopyOther(l, dst, src, false);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, void*, void*)>(g_orig[17])(l, dst, src);
}
uint64_t g_resBytesLookup(uintptr_t r) {
    auto it = g_resources.find(r);
    return it == g_resources.end() ? 0 : it->second.bytes;
}
void STDMETHODCALLTYPE hookBarrier(void* l, UINT n, const void* b) {
    InterlockedIncrement64(&g_cBarrierCalls);
    InterlockedAdd64(&g_cBarriers, n);
    if (g_trFrameActive) trBarrier(l, n, b);
    if (g_regInit && b && n && n < 4096) {
        const D3D12_RESOURCE_BARRIER* bb = static_cast<const D3D12_RESOURCE_BARRIER*>(b);
        const D3D12_RESOURCE_STATES kWrite = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                                                                                D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST);
        uint64_t wsum = 0, rsum = 0;
        EnterCriticalSection(&g_regCs);
        for (UINT i = 0; i < n; ++i) {
            if (bb[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && bb[i].Transition.pResource) {
                const uintptr_t r = reinterpret_cast<uintptr_t>(bb[i].Transition.pResource);
                g_tCur.insert(r);
                if (bb[i].Transition.StateAfter & kWrite) { g_wCur.insert(r); wsum += g_resBytesLookup(r); }
                else rsum += g_resBytesLookup(r);
            } else if (bb[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && bb[i].UAV.pResource) {
                const uintptr_t r = reinterpret_cast<uintptr_t>(bb[i].UAV.pResource);
                g_tCur.insert(r);
                g_wCur.insert(r);
                wsum += g_resBytesLookup(r);
            }
        }
        LeaveCriticalSection(&g_regCs);
        lsBytes(l, wsum, rsum);
    }
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, const void*)>(g_orig[26])(l, n, b);
}
void STDMETHODCALLTYPE hookSetHeaps(void* l, UINT n, void* const* h) {
    InterlockedIncrement64(&g_cSetHeaps);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, void* const*)>(g_orig[28])(l, n, h);
}
void STDMETHODCALLTYPE hookSetRts(void* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtv, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    InterlockedIncrement64(&g_cRtSet);
    if (g_trFrameActive) trRts(l, n, rtv, single, dsv);
    EnterCriticalSection(&g_regCs);
    auto note = [&](uintptr_t handle) {
        auto v = g_viewToResource.find(handle);
        if (v == g_viewToResource.end()) return;
        const uintptr_t res = v->second;
        g_wCur.insert(res); g_tCur.insert(res);
        for (uintptr_t r : g_frameRts) if (r == res) return;
        if (g_frameRts.size() < 512) {
            g_frameRts.push_back(res);
            auto ri = g_resources.find(res);
            if (ri != g_resources.end()) g_frameRtBytes += ri->second.bytes;
        }
        if (g_rtEverSeen.emplace(res, true).second) InterlockedIncrement64(&g_uniqueRtEver);
    };
    if (rtv) {
        if (single) { if (n) note(rtv[0].ptr); }
        else for (UINT i = 0; i < n; ++i) note(rtv[i].ptr);
    }
    if (dsv) note(dsv->ptr);
    LeaveCriticalSection(&g_regCs);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(g_orig[46])(l, n, rtv, single, dsv);
}
void STDMETHODCALLTYPE hookExecIndirect(void* l, void* sig, UINT max, void* args, UINT64 off, void* cnt, UINT64 cOff) {
    InterlockedIncrement64(&g_cExecIndirect);
    lsNote(l, LS_IND);
    if (g_trFrameActive) trInd(l, sig, max, cnt != nullptr);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, void*, UINT, void*, UINT64, void*, UINT64)>(g_orig[59])(l, sig, max, args, off, cnt, cOff);
}
void STDMETHODCALLTYPE hookBuildAS(void* l, const void* desc, UINT n, const void* post) {
    InterlockedIncrement64(&g_cBuildAS);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, const void*, UINT, const void*)>(g_orig[72])(l, desc, n, post);
}
void STDMETHODCALLTYPE hookDispatchRays(void* l, const void* desc) {
    InterlockedIncrement64(&g_cDispatchRays);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, const void*)>(g_orig[76])(l, desc);
}

// Crash diagnostics: logs the first serious exceptions (code, address, module+offset) so a crash in the game can be traced.
volatile LONG g_vehCount = 0;
LONG WINAPI cfrVeh(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != 0xC0000005 && code != 0xC0000094 && code != 0xC000001D && code != 0xC0000409 && code != 0xC0000374 && code != 0x887A0005 && code != 0xC00000FD) return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_vehCount) > 6) return EXCEPTION_CONTINUE_SEARCH;
    void* addr = ep->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(addr), &m) && m)
        GetModuleFileNameA(m, name, MAX_PATH);
    const char* base = strrchr(name, '\\');
    logf("EXCEPTION 0x%08lX at %p in %s +0x%llX (thread %lu)%s", code, addr, base ? base + 1 : name,
         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(m)), GetCurrentThreadId(),
         (code == 0xC0000005 && ep->ExceptionRecord->NumberParameters >= 2) ? (ep->ExceptionRecord->ExceptionInformation[0] == 1 ? " (write)" : " (read)") : "");
    if (code == 0xC0000005 && ep->ExceptionRecord->NumberParameters >= 2)
        logf("  access address %p", reinterpret_cast<void*>(ep->ExceptionRecord->ExceptionInformation[1]));
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- CPU load: decides whether a frame is limited by the CPU (one busy thread) or by the GPU --------------------------
struct CpuSample { uint64_t wall = 0, sysBusy = 0, sysTotal = 0; std::unordered_map<DWORD, uint64_t> thr; };
uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }
CpuSample takeCpuSample() {
    CpuSample c;
    FILETIME i, k, u;
    if (GetSystemTimes(&i, &k, &u)) { c.sysTotal = ft64(k) + ft64(u); c.sysBusy = c.sysTotal - ft64(i); }
    FILETIME now; GetSystemTimeAsFileTime(&now); c.wall = ft64(now);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{}; te.dwSize = sizeof(te);
        const DWORD pid = GetCurrentProcessId();
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            FILETIME cr, ex, ke, us;
            if (GetThreadTimes(h, &cr, &ex, &ke, &us)) c.thr[te.th32ThreadID] = ft64(ke) + ft64(us);
            CloseHandle(h);
        }
        CloseHandle(snap);
    }
    return c;
}
void logCpu(const CpuSample& a, const CpuSample& b) {
    const double wall = static_cast<double>(b.wall - a.wall);
    if (wall <= 0) return;
    std::vector<std::pair<double, DWORD>> top;
    double sum = 0;
    for (const auto& kv : b.thr) {
        auto it = a.thr.find(kv.first);
        const double d = static_cast<double>(kv.second - (it == a.thr.end() ? kv.second : it->second));
        sum += d;
        top.emplace_back(d / wall * 100.0, kv.first);
    }
    std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    const double sysT = static_cast<double>(b.sysTotal - a.sysTotal);
    const double sysPct = sysT > 0 ? static_cast<double>(b.sysBusy - a.sysBusy) / sysT * 100.0 : 0;
    logf("CPU: system %.0f%% | game process %.0f%% of one core (%.0f%% of all) | busiest threads (%% of one core): %.0f, %.0f, %.0f, %.0f",
         sysPct, sum / wall * 100.0, sysT > 0 ? sum / sysT * 100.0 : 0.0, top.size() > 0 ? top[0].first : 0.0, top.size() > 1 ? top[1].first : 0.0,
         top.size() > 2 ? top[2].first : 0.0, top.size() > 3 ? top[3].first : 0.0);
}

// ---- debug markers (PIX events): pass names of the game's frame ----------------------------------------------------
CRITICAL_SECTION g_evCs;
std::unordered_map<std::string, uint64_t> g_eventCounts;
volatile LONG64 g_eventTotal = 0;
bool g_evInit = false;

std::string extractEventName(UINT meta, const void* data, UINT size) {
    if (!data || size == 0 || size > 4096) return {};
    const unsigned char* b = static_cast<const unsigned char*>(data);
    if (meta == 1) {   // ANSI string
        size_t n = 0;
        while (n < size && b[n]) ++n;
        return std::string(reinterpret_cast<const char*>(b), n);
    }
    if (meta == 0) {   // UTF-16 string
        std::string out;
        for (size_t i = 0; i + 1 < size; i += 2) {
            if (b[i] == 0 && b[i + 1] == 0) break;
            out.push_back(b[i + 1] == 0 && b[i] >= 32 && b[i] < 127 ? static_cast<char>(b[i]) : '?');
        }
        return out;
    }
    // PIX3 blob or unknown: take the longest printable run (ASCII, or UTF-16 with zero high bytes)
    std::string best, cur;
    for (size_t i = 0; i < size; ++i) {
        if (b[i] >= 32 && b[i] < 127) cur.push_back(static_cast<char>(b[i]));
        else { if (cur.size() > best.size()) best = cur; cur.clear(); }
    }
    if (cur.size() > best.size()) best = cur;
    std::string w, wcur;
    for (size_t i = 0; i + 1 < size; i += 2) {
        if (b[i] >= 32 && b[i] < 127 && b[i + 1] == 0) wcur.push_back(static_cast<char>(b[i]));
        else { if (wcur.size() > w.size()) w = wcur; wcur.clear(); }
    }
    if (wcur.size() > w.size()) w = wcur;
    return w.size() > best.size() ? w : best;
}

void noteEvent(UINT meta, const void* data, UINT size) {
    InterlockedIncrement64(&g_eventTotal);
    if (!g_evInit) return;
    std::string name = extractEventName(meta, data, size);
    if (name.size() < 2) return;
    if (name.size() > 80) name.resize(80);
    EnterCriticalSection(&g_evCs);
    if (g_eventCounts.size() < 3000 || g_eventCounts.count(name)) g_eventCounts[name]++;
    LeaveCriticalSection(&g_evCs);
}
void STDMETHODCALLTYPE hookSetMarker(void* l, UINT meta, const void* data, UINT size) {
    noteEvent(meta, data, size);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, const void*, UINT)>(g_orig[56])(l, meta, data, size);
}
void STDMETHODCALLTYPE hookBeginEvent(void* l, UINT meta, const void* data, UINT size) {
    noteEvent(meta, data, size);
    if (g_trFrameActive) trBegin(l, extractEventName(meta, data, size));
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, const void*, UINT)>(g_orig[57])(l, meta, data, size);
}

#include "Dx12TraceImpl.inc"

void patchCommandList(ID3D12Device* dev) {
    if (!g_evInit) { InitializeCriticalSection(&g_evCs); g_evInit = true; }
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&al)))) return;
    if (SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl))) && cl) {
        void** v = *reinterpret_cast<void***>(cl);
        struct Slot { int idx; void* hook; };
        const Slot slots[] = {
            {12, reinterpret_cast<void*>(&hookDraw)}, {13, reinterpret_cast<void*>(&hookDrawIdx)}, {14, reinterpret_cast<void*>(&hookDispatch)},
            {15, reinterpret_cast<void*>(&hookCopyBuf)}, {16, reinterpret_cast<void*>(&hookCopyTex)}, {17, reinterpret_cast<void*>(&hookCopyRes)},
            {26, reinterpret_cast<void*>(&hookBarrier)}, {28, reinterpret_cast<void*>(&hookSetHeaps)}, {46, reinterpret_cast<void*>(&hookSetRts)},
            {59, reinterpret_cast<void*>(&hookExecIndirect)}, {56, reinterpret_cast<void*>(&hookSetMarker)},
            {57, reinterpret_cast<void*>(&hookBeginEvent)}, {21, reinterpret_cast<void*>(&hookViewports)}};
        int ok = 0;
        for (const Slot& sl : slots) {
            void* o = nullptr;
            if (sl.idx == 21 && (g_trOn || !g_timingOn)) continue;   // the trace installs its own viewport hook; without timing it is not needed
            if (patchSlot(&v[sl.idx], sl.hook, &o)) { g_orig[sl.idx] = o; ok++; }
        }
        // DXR entries exist only on runtimes whose list class implements ID3D12GraphicsCommandList4
        IUnknown* l4 = nullptr;
        static const GUID kList4 = {0x8754318e, 0xd3a9, 0x4541, {0x98, 0xcf, 0x64, 0x5b, 0x50, 0xdc, 0x48, 0x74}};
        if (SUCCEEDED(cl->QueryInterface(kList4, reinterpret_cast<void**>(&l4))) && l4) {
            void* o = nullptr;
            if (patchSlot(&v[72], reinterpret_cast<void*>(&hookBuildAS), &o)) { g_orig[72] = o; ok++; }
            if (patchSlot(&v[76], reinterpret_cast<void*>(&hookDispatchRays), &o)) { g_orig[76] = o; ok++; }
            l4->Release();
        }
        InterlockedExchange64(&g_listHooksOn, ok);
        cl->Close();
        cl->Release();
    }
    al->Release();
}

// Newer device interfaces (Agility SDK): heaps and resources created through them must be counted too.
using CreateCommitted1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, void*, REFIID, void**);
using CreateHeap1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_DESC*, void*, REFIID, void**);
using CreatePlaced1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                   const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateCommitted3Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      UINT /*InitialLayout*/, const D3D12_CLEAR_VALUE*, void*, UINT, const DXGI_FORMAT*, REFIID, void**);
using CreatePlaced2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, UINT /*InitialLayout*/,
                                                   const D3D12_CLEAR_VALUE*, UINT, const DXGI_FORMAT*, REFIID, void**);
CreateCommitted1Fn g_origCommitted1 = nullptr;
CreateHeap1Fn g_origHeap1 = nullptr;
CreateCommitted1Fn g_origCommitted2 = nullptr;   // same shape as Committed1 (D3D12_RESOURCE_DESC1 starts with D3D12_RESOURCE_DESC)
CreatePlaced1Fn g_origPlaced1 = nullptr;
CreateCommitted3Fn g_origCommitted3 = nullptr;
CreatePlaced2Fn g_origPlaced2 = nullptr;
volatile LONG64 g_newApiCalls = 0;

void noteHeapDesc(const D3D12_HEAP_DESC* d) {
    if (!d) return;
    InterlockedIncrement64(&g_heapCount);
    if (d->Properties.Type == D3D12_HEAP_TYPE_UPLOAD) InterlockedAdd64(&g_uploadBytes, static_cast<LONG64>(d->SizeInBytes));
    else if (d->Properties.Type == D3D12_HEAP_TYPE_READBACK) InterlockedAdd64(&g_readbackBytes, static_cast<LONG64>(d->SizeInBytes));
    else InterlockedAdd64(&g_heapBytes, static_cast<LONG64>(d->SizeInBytes));
}
void noteCommitted(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* d, void** out) {
    countResource(hp, d);
    if (g_trOn && out && *out && d) trRegister(*out, hp, d, 0, nullptr);
    if (out && *out && d && (!hp || hp->Type == D3D12_HEAP_TYPE_DEFAULT)) {
        registerResource(*out, d);
        if (isHotResource(d)) raisePriority(dev, *out, estimateBytes(*d));
    }
}
HRESULT STDMETHODCALLTYPE hookCommitted1(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* d,
                                         D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, void* sess, REFIID iid, void** out) {
    HRESULT hr = g_origCommitted1(dev, hp, hf, d, st, cv, sess, iid, out);
    if (SUCCEEDED(hr)) { InterlockedIncrement64(&g_newApiCalls); noteCommitted(dev, hp, d, out); }
    return hr;
}
HRESULT STDMETHODCALLTYPE hookCommitted2(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* d,
                                         D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, void* sess, REFIID iid, void** out) {
    HRESULT hr = g_origCommitted2(dev, hp, hf, d, st, cv, sess, iid, out);
    if (SUCCEEDED(hr)) { InterlockedIncrement64(&g_newApiCalls); noteCommitted(dev, hp, d, out); }
    return hr;
}
HRESULT STDMETHODCALLTYPE hookHeap1(ID3D12Device* dev, const D3D12_HEAP_DESC* d, void* sess, REFIID iid, void** out) {
    HRESULT hr = g_origHeap1(dev, d, sess, iid, out);
    if (SUCCEEDED(hr)) {
        InterlockedIncrement64(&g_newApiCalls);
        noteHeapDesc(d);
        if (g_trOn && d && out && *out) trHeap(*out, d);
        if (d && out && *out && d->Properties.Type == D3D12_HEAP_TYPE_DEFAULT && ((d->Flags & D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES) == D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES))
            raisePriority(dev, *out, d->SizeInBytes);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE hookPlaced1(ID3D12Device* dev, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st,
                                      const D3D12_CLEAR_VALUE* cv, REFIID iid, void** out) {
    HRESULT hr = g_origPlaced1(dev, h, off, d, st, cv, iid, out);
    if (SUCCEEDED(hr)) {
        InterlockedIncrement64(&g_newApiCalls);
        InterlockedIncrement64(&g_placedCount);
        if (out && *out && d) registerResource(*out, d);
        if (g_trOn && out && *out && d) trRegister(*out, nullptr, d, 1, h);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE hookCommitted3(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* d,
                                         UINT layout, const D3D12_CLEAR_VALUE* cv, void* sess, UINT nf, const DXGI_FORMAT* fm, REFIID iid, void** out) {
    HRESULT hr = g_origCommitted3(dev, hp, hf, d, layout, cv, sess, nf, fm, iid, out);
    if (SUCCEEDED(hr)) { InterlockedIncrement64(&g_newApiCalls); noteCommitted(dev, hp, d, out); }
    return hr;
}
HRESULT STDMETHODCALLTYPE hookPlaced2(ID3D12Device* dev, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* d, UINT layout,
                                      const D3D12_CLEAR_VALUE* cv, UINT nf, const DXGI_FORMAT* fm, REFIID iid, void** out) {
    HRESULT hr = g_origPlaced2(dev, h, off, d, layout, cv, nf, fm, iid, out);
    if (SUCCEEDED(hr)) {
        InterlockedIncrement64(&g_newApiCalls);
        InterlockedIncrement64(&g_placedCount);
        if (out && *out && d) registerResource(*out, d);
        if (g_trOn && out && *out && d) trRegister(*out, nullptr, d, 1, h);
    }
    return hr;
}

// Patches the newer device entries only when the device class implements the interface that owns them.
void patchNewDeviceApis(ID3D12Device* dev) {
    void** dv = *reinterpret_cast<void***>(dev);
    static const GUID kDevice4 = {0xe865df17, 0xa9ee, 0x46f9, {0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5}};
    static const GUID kDevice8 = {0x9218e6bb, 0xf944, 0x4f7e, {0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3}};
    static const GUID kDevice10 = {0x517f8718, 0xaa66, 0x49f9, {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31}};
    static const GUID kDevice1 = {0x77acce80, 0x638e, 0x4e65, {0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e}};
    IUnknown* u = nullptr;
    void* o = nullptr;
    int ok = 0;
    if (SUCCEEDED(dev->QueryInterface(kDevice1, reinterpret_cast<void**>(&u))) && u) {
        u->Release();
        if (patchSlot(&dv[46], reinterpret_cast<void*>(&hookSetPrio), &o)) { g_origSetPrio = reinterpret_cast<SetPrioFn>(o); ok++; }
    }
    if (SUCCEEDED(dev->QueryInterface(kDevice4, reinterpret_cast<void**>(&u))) && u) {
        u->Release();
        if (patchSlot(&dv[53], reinterpret_cast<void*>(&hookCommitted1), &o)) { g_origCommitted1 = reinterpret_cast<CreateCommitted1Fn>(o); ok++; }
        if (patchSlot(&dv[54], reinterpret_cast<void*>(&hookHeap1), &o)) { g_origHeap1 = reinterpret_cast<CreateHeap1Fn>(o); ok++; }
    }
    if (SUCCEEDED(dev->QueryInterface(kDevice8, reinterpret_cast<void**>(&u))) && u) {
        u->Release();
        if (patchSlot(&dv[69], reinterpret_cast<void*>(&hookCommitted2), &o)) { g_origCommitted2 = reinterpret_cast<CreateCommitted1Fn>(o); ok++; }
        if (patchSlot(&dv[70], reinterpret_cast<void*>(&hookPlaced1), &o)) { g_origPlaced1 = reinterpret_cast<CreatePlaced1Fn>(o); ok++; }
    }
    if (SUCCEEDED(dev->QueryInterface(kDevice10, reinterpret_cast<void**>(&u))) && u) {
        u->Release();
        if (patchSlot(&dv[76], reinterpret_cast<void*>(&hookCommitted3), &o)) { g_origCommitted3 = reinterpret_cast<CreateCommitted3Fn>(o); ok++; }
        if (patchSlot(&dv[77], reinterpret_cast<void*>(&hookPlaced2), &o)) { g_origPlaced2 = reinterpret_cast<CreatePlaced2Fn>(o); ok++; }
    }
    logf("newer device APIs hooked: %d (Device4=%s Device8=%s Device10=%s)", ok, g_origHeap1 ? "yes" : "no", g_origPlaced1 ? "yes" : "no", g_origPlaced2 ? "yes" : "no");
}

// vtable slots (IUnknown 3 + ID3D12Object 4 [+ ID3D12DeviceChild 1 for queues])
void patchDeviceAndQueue(ID3D12Device* dev, ID3D12CommandQueue* queue) {
    void** dv = *reinterpret_cast<void***>(dev);
    void* o = nullptr;
    int ok = 0;
    if (patchSlot(&dv[8], reinterpret_cast<void*>(&hookQueue), &o)) { g_origQueue = reinterpret_cast<CreateQueueFn>(o); ok++; }
    if (patchSlot(&dv[27], reinterpret_cast<void*>(&hookCommitted), &o)) { g_origCommitted = reinterpret_cast<CreateCommittedFn>(o); ok++; }
    if (patchSlot(&dv[28], reinterpret_cast<void*>(&hookHeap), &o)) { g_origHeap = reinterpret_cast<CreateHeapFn>(o); ok++; }
    if (patchSlot(&dv[29], reinterpret_cast<void*>(&hookPlaced), &o)) { g_origPlaced = reinterpret_cast<CreatePlacedFn>(o); ok++; }
    if (patchSlot(&dv[30], reinterpret_cast<void*>(&hookReserved), &o)) { g_origReserved = reinterpret_cast<CreateReservedFn>(o); ok++; }
    if (patchSlot(&dv[12], reinterpret_cast<void*>(&hookCmdList), &o)) { g_origCmdList = reinterpret_cast<CreateCmdListFn>(o); ok++; }
    if (patchSlot(&dv[14], reinterpret_cast<void*>(&hookDescHeap), &o)) { g_origDescHeap = reinterpret_cast<CreateDescHeapFn>(o); ok++; }
    if (patchSlot(&dv[20], reinterpret_cast<void*>(&hookRtv), &o)) { g_origRtv = reinterpret_cast<CreateRtvFn>(o); ok++; }
    if (patchSlot(&dv[21], reinterpret_cast<void*>(&hookDsv), &o)) { g_origDsv = reinterpret_cast<CreateRtvFn>(o); ok++; }
    regInit();
    patchNewDeviceApis(dev);
    patchCommandList(dev);
    if (g_trOn) trPatch(dev, queue);
    void** qv = *reinterpret_cast<void***>(queue);
    if (patchSlot(&qv[10], reinterpret_cast<void*>(&hookExec), &o)) { g_origExec = reinterpret_cast<ExecFn>(o); ok++; }
    InterlockedExchange64(&g_resourceHooksOn, ok);
}

LRESULT CALLBACK dummyWndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

// Creates a throw-away swap chain, reads its vtable and patches Present/Present1 there.
bool installPresentHook() {
    HMODULE hD3D12 = GetModuleHandleW(L"d3d12.dll");
    HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
    if (!hD3D12 || !hDxgi) return false;
    using CreateFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
    auto createFactory2 = reinterpret_cast<CreateFactory2Fn>(GetProcAddress(hDxgi, "CreateDXGIFactory2"));
    auto createDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(hD3D12, "D3D12CreateDevice"));
    if (!createFactory2 || !createDevice) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = dummyWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CfrDx12HookDummy";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"cfr", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);

    IDXGIFactory4* factory = nullptr;
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain1* sc = nullptr;
    bool ok = false;
    do {
        if (!hwnd) { logf("dummy window failed (%lu)", GetLastError()); break; }
        HRESULT hr = createFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory));
        if (FAILED(hr)) { logf("CreateDXGIFactory2 failed 0x%08lx", static_cast<unsigned long>(hr)); break; }
        hr = createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev));
        if (FAILED(hr)) { logf("D3D12CreateDevice(dummy) failed 0x%08lx", static_cast<unsigned long>(hr)); break; }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
        if (FAILED(hr)) { logf("CreateCommandQueue(dummy) failed 0x%08lx", static_cast<unsigned long>(hr)); break; }
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = 8;
        sd.Height = 8;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        hr = factory->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &sc);
        if (FAILED(hr) || !sc) { logf("CreateSwapChainForHwnd(dummy) failed 0x%08lx", static_cast<unsigned long>(hr)); break; }

        void** vtable = *reinterpret_cast<void***>(sc);
        void* o1 = nullptr;
        void* o2 = nullptr;
        if (!patchSlot(&vtable[8], reinterpret_cast<void*>(&hookPresent), &o1)) { logf("patch Present failed"); break; }
        g_origPresent = reinterpret_cast<PresentFn>(o1);
        if (patchSlot(&vtable[22], reinterpret_cast<void*>(&hookPresent1), &o2)) {
            g_origPresent1 = reinterpret_cast<Present1Fn>(o2);
        } else {
            logf("patch Present1 failed (continuing with Present only)");
        }
        patchDeviceAndQueue(dev, queue);
        ok = true;
    } while (false);

    if (sc) sc->Release();
    if (queue) queue->Release();
    if (dev) dev->Release();
    if (factory) factory->Release();
    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

// ----------------------------------------------------------------------------------------------------------------
// VRAM of the game's GPU
// ----------------------------------------------------------------------------------------------------------------
struct VramInfo {
    bool valid = false;
    uint64_t usage = 0, budget = 0, dedicated = 0;
    uint64_t sysUsage = 0, sysBudget = 0;   // non-local segment: the game's data that live in system memory (spill)
    char name[128] = {};
};

VramInfo queryVram(IDXGIFactory4* factory) {
    VramInfo r;
    if (!factory) return r;
    IDXGIAdapter1* ad = nullptr;
    if (g_haveLuid) {
        factory->EnumAdapterByLuid(g_luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&ad));
        if (ad) {   // a LUID that reports zero usage while the game runs is not trusted
            IDXGIAdapter3* a3 = nullptr;
            UINT64 usage = 0;
            if (SUCCEEDED(ad->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3))) && a3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
                if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) usage = mi.CurrentUsage;
                a3->Release();
            }
            if (usage == 0) { ad->Release(); ad = nullptr; }
        }
    }
    if (!ad) {
        // LUID unknown: take the hardware adapter this process uses most (it is the one the game renders on).
        UINT64 bestUsage = 0;
        bool have = false;
        for (UINT i = 0;; ++i) {
            IDXGIAdapter1* a = nullptr;
            if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            UINT64 usage = 0;
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                IDXGIAdapter3* a3 = nullptr;
                if (SUCCEEDED(a->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3))) && a3) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
                    if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) usage = mi.CurrentUsage;
                    a3->Release();
                }
            }
            const bool hardware = !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
            if (hardware && (!have || usage > bestUsage)) {
                bestUsage = usage;
                have = true;
                if (ad) ad->Release();
                ad = a;
            } else {
                a->Release();
            }
        }
    }
    if (!ad) return r;
    DXGI_ADAPTER_DESC1 d{};
    ad->GetDesc1(&d);
    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, r.name, sizeof(r.name) - 1, nullptr, nullptr);
    r.dedicated = d.DedicatedVideoMemory;
    IDXGIAdapter3* ad3 = nullptr;
    if (SUCCEEDED(ad->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3))) && ad3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
        if (SUCCEEDED(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) {
            r.valid = true;
            r.usage = mi.CurrentUsage;
            r.budget = mi.Budget;
        }
        DXGI_QUERY_VIDEO_MEMORY_INFO ni{};
        if (SUCCEEDED(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &ni))) {
            r.sysUsage = ni.CurrentUsage;
            r.sysBudget = ni.Budget;
        }
        ad3->Release();
    }
    ad->Release();
    return r;
}

// ----------------------------------------------------------------------------------------------------------------
// Reporter thread: log, window title, statistics
// ----------------------------------------------------------------------------------------------------------------
VramInfo g_vram;     // written by the reporter thread, read by the IPC thread (plain copy, torn reads are harmless)

void setWindowTitle(HWND hwnd, const std::wstring& original, const wchar_t* extra) {
    std::wstring full = original + L"   |   " + extra;
    DWORD_PTR res = 0;
    SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(full.c_str()), SMTO_ABORTIFHUNG | SMTO_BLOCK, 150, &res);
}

DWORD WINAPI reporterThread(LPVOID) {
    if (envW(L"CFR_DX12_HOOK") == L"0") {
        logf("disabled by CFR_DX12_HOOK=0");
        return 0;
    }
    const bool titleOn = envW(L"CFR_DX12_TITLE") != L"0";
    logf("hook loaded in %s; waiting for d3d12.dll", utf8(exePath()).c_str());

    DWORD waited = 0;
    while (!g_stop && (!GetModuleHandleW(L"d3d12.dll") || !GetModuleHandleW(L"dxgi.dll"))) {
        Sleep(50);
        waited += 50;
        if (waited > 10 * 60 * 1000) { logf("d3d12.dll never loaded; this process does not use DX12, stopping"); return 0; }
    }
    std::wstring delayEnv = envW(L"CFR_DX12_HOOK_DELAY_MS");
    Sleep(delayEnv.empty() ? 200 : static_cast<DWORD>(_wtoi(delayEnv.c_str())));

    {
        std::wstring dir = exePath();
        size_t sl = dir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) dir.resize(sl + 1);
        const bool offByFile = GetFileAttributesW((dir + L"cfr_dx12_residency_off.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
        if (envW(L"CFR_DX12_RESIDENCY") == L"0" || offByFile) {
            InterlockedExchange(&g_residencyOn, 0);
            logf("residency priorities DISABLED (%s)", offByFile ? "cfr_dx12_residency_off.txt" : "CFR_DX12_RESIDENCY=0");
        } else {
            logf("residency priorities enabled (render targets, depth and UAV textures get a higher priority)");
        }
    }
    {
        std::wstring dir = exePath();
        size_t sl = dir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) dir.resize(sl + 1);
        if (GetFileAttributesW((dir + L"cfr_dx12_timing.txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
            InitializeCriticalSection(&g_lsCs);
            InitializeCriticalSection(&g_resCs);
            g_lsInit = true;
            InterlockedExchange(&g_timingOn, 1);
            logf("GPU timing per batch ENABLED (cfr_dx12_timing.txt)");
        }
    }
    {
        std::wstring dir = exePath();
        size_t sl = dir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) dir.resize(sl + 1);
        const std::wstring marker = dir + L"cfr_dx12_trace.txt";
        if (GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES) {
            char txt[32] = {};
            HANDLE mh = CreateFileW(marker.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (mh != INVALID_HANDLE_VALUE) { DWORD got = 0; ReadFile(mh, txt, sizeof(txt) - 1, &got, nullptr); CloseHandle(mh); }
            const int waitFrames = atoi(txt);
            if (waitFrames >= 60 && waitFrames <= 100000) g_trAfter = waitFrames;
            InitializeCriticalSection(&g_trCs);
            InitializeCriticalSection(&g_trDescCs);
            g_trNames.push_back("(no marker)");
            g_trNameId["(no marker)"] = 0;
            InterlockedExchange(&g_trOn, 1);
            logf("frame trace ENABLED (cfr_dx12_trace.txt): one frame after %lld presented frames -> dx12_trace.txt", static_cast<long long>(g_trAfter));
        }
    }
    AddVectoredExceptionHandler(1, cfrVeh);
    bool installed = false;
    for (int attempt = 1; attempt <= 6 && !g_stop && !installed; ++attempt) {
        installed = installPresentHook();
        if (!installed) { logf("install attempt %d failed", attempt); Sleep(2000); }
    }
    if (!installed) { logf("Present hook NOT installed, giving up (the game is not affected)"); return 0; }
    logf("Present hook installed (swap chain vtable patched)");

    IDXGIFactory4* factory = nullptr;
    if (HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll")) {
        using CreateFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
        if (auto f = reinterpret_cast<CreateFactory2Fn>(GetProcAddress(hDxgi, "CreateDXGIFactory2"))) {
            f(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory));
        }
    }

    std::wstring originalTitle;
    HWND titleWnd = nullptr;
    DWORD tick = 0;
    bool warnedNoFrames = false;
    uint64_t lastLogFrames = 0;
    uint64_t prevCompFrames = 0;
    CpuSample cpuPrev = takeCpuSample();
    LONG64 pDraw = 0, pDrawIdx = 0, pDisp = 0, pCbuf = 0, pCtex = 0, pCres = 0, pBarCalls = 0, pBars = 0, pHeaps = 0, pInd = 0, pBas = 0, pRays = 0, pCbytes = 0;
    while (!g_stop) {
        Sleep(500);
        tick += 500;
        timingPoll();
        if (g_trState == 2) trWriteReport();
        Snapshot s = takeSnapshot();

        if (InterlockedExchange(&g_deviceInfoDirty, 0)) {
            VramInfo v = queryVram(factory);
            g_vram = v;
            logf("measured swap chain: %ux%u on '%s' (VRAM %llu MB, adapter LUID %s)", s.width, s.height, v.name,
                 static_cast<unsigned long long>(v.dedicated >> 20), g_haveLuid ? "known" : "unknown, chosen by usage");
        }
        if (tick % 1000 == 0) g_vram = queryVram(factory);

        if (titleOn && s.frames > 5 && s.lastPresentAgeMs < 3000) {
            if (g_hwnd != titleWnd) {
                titleWnd = g_hwnd;
                wchar_t buf[512]{};
                GetWindowTextW(titleWnd, buf, 511);
                originalTitle = buf;
                // strip our own text if a previous run left it
                size_t cut = originalTitle.find(L"   |   CFR DX12");
                if (cut != std::wstring::npos) originalTitle.resize(cut);
            }
            if (titleWnd && tick % 1000 == 0) {
                wchar_t extra[256];
                const double usedGb = static_cast<double>(g_vram.usage) / 1073741824.0;
                const double budGb = static_cast<double>(g_vram.budget) / 1073741824.0;
                if (g_vram.valid)
                    swprintf(extra, 256, L"CFR DX12: %.1f FPS | 1%% low %.1f | %.1f ms | VRAM %.2f/%.2f GB", s.avgFps, s.low1, s.frameMs, usedGb, budGb);
                else
                    swprintf(extra, 256, L"CFR DX12: %.1f FPS | 1%% low %.1f | %.1f ms", s.avgFps, s.low1, s.frameMs);
                setWindowTitle(titleWnd, originalTitle, extra);
            }
        }

        if (tick % 10000 == 0) {
            if (s.frames == 0) {
                if (!warnedNoFrames && tick >= 60000) {
                    warnedNoFrames = true;
                    logf("no Present calls seen yet (the game may use another swap chain implementation)");
                }
            } else {
                logf("avg %.1f FPS | 1%% low %.1f | 0.1%% low %.1f | last %.2f ms | frames %llu (+%llu) | %ux%u | VRAM %.0f/%.0f MB | in system RAM (spill) %.0f MB",
                     s.avgFps, s.low1, s.low01, s.frameMs, static_cast<unsigned long long>(s.frames),
                     static_cast<unsigned long long>(s.frames - lastLogFrames), s.width, s.height,
                     static_cast<double>(g_vram.usage) / 1048576.0, static_cast<double>(g_vram.budget) / 1048576.0,
                     static_cast<double>(g_vram.sysUsage) / 1048576.0);
                lastLogFrames = s.frames;
                timingLog();
                if (g_regInit) {
                    EnterCriticalSection(&g_regCs);
                    if (g_depFrames) {
                        const double fr = static_cast<double>(g_depFrames), mb = 1048576.0;
                        logf("AFR dependency (per frame): written by GPU %.0f MB | written and touched again next frame %.0f MB (%.0f resources, max %.0f MB) | written in both frames %.0f MB",
                             static_cast<double>(g_depSumW) / fr / mb, static_cast<double>(g_depSumWT) / fr / mb, static_cast<double>(g_depCntWT) / fr,
                             static_cast<double>(g_depMaxWT) / mb, static_cast<double>(g_depSumWW) / fr / mb);
                        g_depSumWT = g_depSumWW = g_depSumW = g_depCntWT = g_depFrames = g_depMaxWT = 0;
                    }
                    LeaveCriticalSection(&g_regCs);
                }
                CpuSample cpuNow = takeCpuSample();
                logCpu(cpuPrev, cpuNow);
                cpuPrev = std::move(cpuNow);
            }
            if (g_resourceHooksOn > 0) {
                const double mb = 1048576.0;
                const double vramRes = static_cast<double>(g_bufBytes + g_texBytes + g_rtdsBytes + g_uavTexBytes + g_heapBytes) / mb;
                const LONG64 frames = std::max<LONG64>(1, static_cast<LONG64>(s.frames));
                logf("resources (since hook): VRAM-type %.0f MB [buffers %.0f, textures %.0f, RT/DS %.0f, UAV tex %.0f, heaps %.0f (%lld)] | "
                     "upload %.0f MB, readback %.0f | placed %lld, reserved(tiled) %lld, committed %lld | queues direct %lld compute %lld copy %lld | "
                     "ExecuteCommandLists %.1f/frame (%.1f lists/frame) | via newer APIs %lld",
                     vramRes, static_cast<double>(g_bufBytes) / mb, static_cast<double>(g_texBytes) / mb, static_cast<double>(g_rtdsBytes) / mb,
                     static_cast<double>(g_uavTexBytes) / mb, static_cast<double>(g_heapBytes) / mb, static_cast<long long>(g_heapCount),
                     static_cast<double>(g_uploadBytes) / mb, static_cast<double>(g_readbackBytes) / mb,
                     static_cast<long long>(g_placedCount), static_cast<long long>(g_reservedCount), static_cast<long long>(g_committedCount),
                     static_cast<long long>(g_queueDirect), static_cast<long long>(g_queueCompute), static_cast<long long>(g_queueCopy),
                     static_cast<double>(g_execCalls) / static_cast<double>(frames), static_cast<double>(g_execLists) / static_cast<double>(frames),
                     static_cast<long long>(g_newApiCalls));
            }
            logf("residency: priority raised for %lld objects (%.0f MB) by the hook, game's own SetResidencyPriority calls %lld, hook %s",
                 static_cast<long long>(g_ourPrioObjects), static_cast<double>(g_ourPrioBytes) / 1048576.0, static_cast<long long>(g_gamePrioCalls),
                 g_residencyOn ? (g_origSetPrio ? "ON" : "ON but Device1 missing") : "OFF");
            if (tick % 30000 == 0 && s.frames > 0) {
                if (g_eventTotal == 0) {
                    logf("passes: no debug markers seen (the game does not emit PIX events, or they are stripped)");
                } else {
                    std::vector<std::pair<std::string, uint64_t>> top;
                    EnterCriticalSection(&g_evCs);
                    for (const auto& kv : g_eventCounts) top.emplace_back(kv.first, kv.second);
                    LeaveCriticalSection(&g_evCs);
                    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                    std::string line;
                    const double fr = static_cast<double>(std::max<uint64_t>(s.frames, 1));
                    for (size_t i = 0; i < top.size() && i < 30; ++i) {
                        char buf[140];
                        snprintf(buf, sizeof(buf), "%s%s x%.1f", i ? " | " : "", top[i].first.c_str(), static_cast<double>(top[i].second) / fr);
                        line += buf;
                    }
                    logf("passes (markers per frame, %lld events total, %zu distinct): %s", static_cast<long long>(g_eventTotal), top.size(), line.c_str());
                }
            }
            if (g_listHooksOn > 0 && s.frames > prevCompFrames) {
                const double nf = static_cast<double>(s.frames - prevCompFrames);
                auto d = [&](volatile LONG64& now, LONG64& prev) { double v = static_cast<double>(now - prev) / nf; prev = now; return v; };
                const double draws = d(g_cDraw, pDraw), drawsIdx = d(g_cDrawIdx, pDrawIdx), disp = d(g_cDispatch, pDisp);
                const double cbuf = d(g_cCopyBuf, pCbuf), ctex = d(g_cCopyTex, pCtex), cres = d(g_cCopyRes, pCres);
                const double barCalls = d(g_cBarrierCalls, pBarCalls), bars = d(g_cBarriers, pBars), heaps = d(g_cSetHeaps, pHeaps);
                const double ind = d(g_cExecIndirect, pInd), bas = d(g_cBuildAS, pBas), rays = d(g_cDispatchRays, pRays);
                const double cbytes = static_cast<double>(g_copyBufBytes - pCbytes) / nf / 1048576.0;
                pCbytes = g_copyBufBytes;
                prevCompFrames = s.frames;
                logf("per frame: draws %.0f (+indexed %.0f), dispatches %.0f, copies buf %.1f (%.2f MB) tex %.1f res %.1f, barriers %.0f in %.0f calls, "
                     "SetDescriptorHeaps %.0f, ExecuteIndirect %.1f, BuildAS %.1f, DispatchRays %.1f | render targets/frame %llu (%.0f MB), unique ever %lld | "
                     "descriptor heaps %lld (CBV/SRV/UAV %lld slots, sampler %lld, RTV %lld, DSV %lld, shader-visible %lld) | cmd lists created %lld, RTV %lld, DSV %lld views",
                     draws, drawsIdx, disp, cbuf, cbytes, ctex, cres, bars, barCalls, heaps, ind, bas, rays,
                     static_cast<unsigned long long>(g_lastFrameRtCount), static_cast<double>(g_lastFrameRtBytes) / 1048576.0,
                     static_cast<long long>(g_uniqueRtEver), static_cast<long long>(g_cDescHeaps), static_cast<long long>(g_descHeapSlotsCbvSrvUav),
                     static_cast<long long>(g_descHeapSlotsSampler), static_cast<long long>(g_descHeapSlotsRtv), static_cast<long long>(g_descHeapSlotsDsv),
                     static_cast<long long>(g_descHeapShaderVisible), static_cast<long long>(g_cCmdLists), static_cast<long long>(g_cRtvCreate),
                     static_cast<long long>(g_cDsvCreate));
            }
        }
    }
    return 0;
}

// ----------------------------------------------------------------------------------------------------------------
// Heartbeat to the CrossFire Reborn core (same line protocol as the Vulkan layer)
// ----------------------------------------------------------------------------------------------------------------
DWORD WINAPI ipcThread(LPVOID) {
    if (envW(L"CFR_DX12_HOOK") == L"0") return 0;
    const std::string exe = utf8(exeBaseName());
    const DWORD pid = GetCurrentProcessId();
    while (!g_stop) {
        Sleep(500);
        Snapshot s = takeSnapshot();
        if (s.frames < 5 || s.lastPresentAgeMs > 3000) continue;
        if (!WaitNamedPipeW(L"\\\\.\\pipe\\CrossFireRebornCore", 40)) continue;
        HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\CrossFireRebornCore", GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) continue;
        VramInfo v = g_vram;
        char line[1400];
        int n = snprintf(line, sizeof(line),
            "{\"cmd\":\"layer_heartbeat\",\"pid\":%lu,\"exeName\":\"%s\",\"api\":\"D3D12\",\"width\":%u,\"height\":%u,"
            "\"instantFps\":%.2f,\"avgFps\":%.2f,\"low1PercentFps\":%.2f,\"low01PercentFps\":%.2f,\"frameTimeMs\":%.3f,"
            "\"framesCaptured\":%llu,\"fsrActive\":false,\"vramTrackedBytes\":%llu,\"vramGpu0Bytes\":%llu,\"vramGpu1Bytes\":0,"
            "\"offloadedCount\":0,\"activeGpuCount\":1,\"layerStrategy\":\"Single GPU\"}\n",
            static_cast<unsigned long>(pid), exe.c_str(), s.width, s.height, s.instFps, s.avgFps, s.low1, s.low01, s.frameMs,
            static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(v.usage), static_cast<unsigned long long>(v.usage));
        if (n > 0) {
            DWORD w = 0;
            if (WriteFile(pipe, line, static_cast<DWORD>(n), &w, nullptr)) {
                char buf[512];
                DWORD r = 0;
                ReadFile(pipe, buf, sizeof(buf) - 1, &r, nullptr);
            }
        }
        CloseHandle(pipe);
    }
    return 0;
}

} // namespace

extern "C" int cfr_dx12_hook_resources(uint64_t* out, uint32_t n) {
    const uint64_t v[12] = {static_cast<uint64_t>(g_bufBytes), static_cast<uint64_t>(g_texBytes), static_cast<uint64_t>(g_rtdsBytes),
                            static_cast<uint64_t>(g_uavTexBytes), static_cast<uint64_t>(g_heapBytes), static_cast<uint64_t>(g_heapCount),
                            static_cast<uint64_t>(g_placedCount), static_cast<uint64_t>(g_reservedCount), static_cast<uint64_t>(g_uploadBytes),
                            static_cast<uint64_t>(g_queueDirect + g_queueCompute + g_queueCopy), static_cast<uint64_t>(g_execCalls),
                            static_cast<uint64_t>(g_committedCount)};
    for (uint32_t i = 0; i < n && i < 12; ++i) out[i] = v[i];
    return static_cast<int>(g_resourceHooksOn);
}

extern "C" int cfr_dx12_hook_calls(uint64_t* out, uint32_t n) {
    const uint64_t v[16] = {static_cast<uint64_t>(g_cDraw), static_cast<uint64_t>(g_cDrawIdx), static_cast<uint64_t>(g_cDispatch),
                            static_cast<uint64_t>(g_cCopyBuf), static_cast<uint64_t>(g_cCopyTex), static_cast<uint64_t>(g_cCopyRes),
                            static_cast<uint64_t>(g_cBarrierCalls), static_cast<uint64_t>(g_cBarriers), static_cast<uint64_t>(g_cSetHeaps),
                            static_cast<uint64_t>(g_cExecIndirect), static_cast<uint64_t>(g_cBuildAS), static_cast<uint64_t>(g_cDispatchRays),
                            static_cast<uint64_t>(g_copyBufBytes), static_cast<uint64_t>(g_cRtSet), static_cast<uint64_t>(g_uniqueRtEver),
                            static_cast<uint64_t>(g_cDescHeaps)};
    for (uint32_t i = 0; i < n && i < 16; ++i) out[i] = v[i];
    return static_cast<int>(g_listHooksOn);
}

extern "C" int cfr_dx12_hook_residency(uint64_t* out, uint32_t n) {
    const uint64_t v[4] = {static_cast<uint64_t>(g_ourPrioObjects), static_cast<uint64_t>(g_ourPrioBytes), static_cast<uint64_t>(g_gamePrioCalls),
                           static_cast<uint64_t>(g_residencyOn)};
    for (uint32_t i = 0; i < n && i < 4; ++i) out[i] = v[i];
    return g_origSetPrio ? 1 : 0;
}

extern "C" uint64_t cfr_dx12_hook_event_count(const char* name) {
    if (!g_evInit || !name) return 0;
    EnterCriticalSection(&g_evCs);
    auto it = g_eventCounts.find(name);
    const uint64_t v = (it == g_eventCounts.end()) ? 0 : it->second;
    LeaveCriticalSection(&g_evCs);
    return v;
}

// Test/diagnostic export.
extern "C" int cfr_dx12_hook_stats(uint64_t* frames, double* avgFps, double* low1Fps) {
    Snapshot s = takeSnapshot();
    if (frames) *frames = s.frames;
    if (avgFps) *avgFps = s.avgFps;
    if (low1Fps) *low1Fps = s.low1;
    return (g_origPresent != nullptr) ? 1 : 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_logCs);
        InitializeCriticalSection(&g_statCs);
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpcFreq = f.QuadPart > 0 ? f.QuadPart : 1;
        g_tlsDepth = TlsAlloc();
        ensureLogPath();
        loadRealVersionDll();
        if (HANDLE h = CreateThread(nullptr, 0, reporterThread, nullptr, 0, nullptr)) CloseHandle(h);
        if (HANDLE h = CreateThread(nullptr, 0, ipcThread, nullptr, 0, nullptr)) CloseHandle(h);
    } else if (reason == DLL_PROCESS_DETACH) {
        InterlockedExchange(&g_stop, 1);
    }
    return TRUE;
}
