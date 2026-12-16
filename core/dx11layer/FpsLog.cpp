// Frame-rate logger as a winmm proxy: patches the shared IDXGISwapChain Present slots and writes one line every ~2 s.
// It changes nothing in the picture and works with one visible adapter (for example with driver CrossFire switched on).
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>

namespace {
FILE* g_log = nullptr;
HRESULT(STDMETHODCALLTYPE* g_oPresent)(IDXGISwapChain*, UINT, UINT) = nullptr;
HRESULT(STDMETHODCALLTYPE* g_oPresent1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) = nullptr;
LARGE_INTEGER g_freq{}, g_t0{}; long long g_frames = 0, g_total = 0; double g_worst = 0; LARGE_INTEGER g_last{};

void logf(const char* f, ...) {
    if (!g_log) return;
    SYSTEMTIME st; GetLocalTime(&st);
    std::fprintf(g_log, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list a; va_start(a, f); std::vfprintf(g_log, f, a); va_end(a); std::fputc('\n', g_log); std::fflush(g_log);
}
void tick() {
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    if (!g_t0.QuadPart) { g_t0 = n; g_last = n; return; }
    const double dt = (n.QuadPart - g_last.QuadPart) * 1000.0 / g_freq.QuadPart; g_last = n;
    if (dt > g_worst) g_worst = dt;
    ++g_frames; ++g_total;
    const double el = (n.QuadPart - g_t0.QuadPart) * 1.0 / g_freq.QuadPart;
    if (el >= 2.0) { logf("fps %.1f (frames %lld, worst frame %.0f ms)", g_frames / el, g_total, g_worst); g_frames = 0; g_worst = 0; g_t0 = n; }
}
HRESULT STDMETHODCALLTYPE hPresent(IDXGISwapChain* s, UINT a, UINT b) { tick(); return g_oPresent(s, a, b); }
HRESULT STDMETHODCALLTYPE hPresent1(IDXGISwapChain1* s, UINT a, UINT b, const DXGI_PRESENT_PARAMETERS* p) { tick(); return g_oPresent1(s, a, b, p); }

void patch(void** slot, void* hook, void** orig) {
    DWORD old; VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *orig = *slot; *slot = hook; VirtualProtect(slot, sizeof(void*), old, &old);
}
DWORD WINAPI initThread(LPVOID) {
    for (int i = 0; i < 600 && !(GetModuleHandleW(L"d3d11.dll") && GetModuleHandleW(L"dxgi.dll")); ++i) Sleep(100);
    if (!GetModuleHandleW(L"dxgi.dll")) { logf("dxgi.dll never loaded"); return 0; }
    Sleep(500);
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CfrFpsDummy";
    RegisterClassW(&wc);
    HWND w = CreateWindowW(L"CfrFpsDummy", L"x", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{}; sd.BufferCount = 1; sd.BufferDesc.Width = 64; sd.BufferDesc.Height = 64; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = w; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; IDXGISwapChain* sc = nullptr;
    const HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr) || !sc) { logf("dummy swap chain failed 0x%08lx", static_cast<unsigned long>(hr)); return 0; }
    void** vt = *reinterpret_cast<void***>(sc);
    patch(&vt[8], reinterpret_cast<void*>(&hPresent), reinterpret_cast<void**>(&g_oPresent));
    patch(&vt[22], reinterpret_cast<void*>(&hPresent1), reinterpret_cast<void**>(&g_oPresent1));
    logf("Present hooks installed");
    return 0;
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        QueryPerformanceFrequency(&g_freq);
        wchar_t base[MAX_PATH]{}; GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        wchar_t dir[MAX_PATH]{}; _snwprintf(dir, MAX_PATH, L"%ls\\CrossFireReborn", base); CreateDirectoryW(dir, nullptr);
        wchar_t path[MAX_PATH]{}; _snwprintf(path, MAX_PATH, L"%ls\\fps_log.txt", dir);
        g_log = _wfopen(path, L"w");
        if (HANDLE t = CreateThread(nullptr, 0, initThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
