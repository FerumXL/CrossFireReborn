// Real DX12 swap chain + the hook DLL: frames are counted, the title is extended, the log is written,
// and version.dll exports are forwarded to the system library.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#define CHECK(c) do { if (!(c)) { std::cout << "  FAIL: " #c " (line " << __LINE__ << ")\n"; return 1; } } while (0)

static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

int main() {
    std::cout << "[DX12 hook] real swap chain + proxy DLL...\n";

    wchar_t exe[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    std::wstring dir = exe;
    dir.resize(dir.find_last_of(L"\\/") + 1);
    std::wstring dllPath = dir + L"CrossFireDx12Hook.dll";
    std::wstring logPath = dir + L"dx12_hook_test.log";
    DeleteFileW(logPath.c_str());

    SetEnvironmentVariableW(L"CFR_DX12_HOOK_LOG", logPath.c_str());
    SetEnvironmentVariableW(L"CFR_DX12_HOOK_DELAY_MS", L"300");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CfrHookTestWnd";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CFR hook test", WS_OVERLAPPEDWINDOW, 100, 100, 656, 399, nullptr, nullptr, wc.hInstance, nullptr);
    CHECK(hwnd);
    ShowWindow(hwnd, SW_SHOW);

    IDXGIFactory4* factory = nullptr;
    CHECK(SUCCEEDED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory))));
    ID3D12Device* dev = nullptr;
    CHECK(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))));
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    CHECK(SUCCEEDED(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue))));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 640;
    sd.Height = 360;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc1 = nullptr;
    CHECK(SUCCEEDED(factory->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &sc1)));
    IDXGISwapChain3* sc = nullptr;
    CHECK(SUCCEEDED(sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&sc))));

    HMODULE hook = LoadLibraryW(dllPath.c_str());
    CHECK(hook);
    using StatsFn = int (*)(uint64_t*, double*, double*);
    auto stats = reinterpret_cast<StatsFn>(GetProcAddress(hook, "cfr_dx12_hook_stats"));
    CHECK(stats);

    // version.dll forwarding must keep working.
    using SizeFn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    auto sizeW = reinterpret_cast<SizeFn>(GetProcAddress(hook, "GetFileVersionInfoSizeW"));
    CHECK(sizeW);
    DWORD dummy = 0;
    wchar_t k32[MAX_PATH]{};
    GetSystemDirectoryW(k32, MAX_PATH);
    std::wstring k32path = std::wstring(k32) + L"\\kernel32.dll";
    DWORD vs = sizeW(k32path.c_str(), &dummy);
    std::cout << "  forwarded GetFileVersionInfoSizeW(kernel32.dll) = " << vs << "\n";
    CHECK(vs > 0);

    // Present for ~5 s. The hook installs itself a moment after the DLL was loaded.
    const DWORD t0 = GetTickCount();
    uint64_t total = 0;
    bool created = false;
    ID3D12Resource* rBuf = nullptr;
    ID3D12Resource* rTex = nullptr;
    ID3D12Resource* rRt = nullptr;
    ID3D12Heap* heap = nullptr;
    ID3D12CommandQueue* q2 = nullptr;
    bool sawTitle = false;
    while (GetTickCount() - t0 < 5000) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!created && GetTickCount() - t0 > 1500) {
            created = true;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 64ull << 20;
            bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rBuf))));
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = 2048; td.Height = 2048; td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rTex))));
            D3D12_RESOURCE_DESC rd = td;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rRt))));
            D3D12_HEAP_DESC hd{};
            hd.SizeInBytes = 32ull << 20;
            hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
            CHECK(SUCCEEDED(dev->CreateHeap(&hd, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap))));
            D3D12_COMMAND_QUEUE_DESC cq{};
            cq.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
            CHECK(SUCCEEDED(dev->CreateCommandQueue(&cq, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q2))));
            q2->ExecuteCommandLists(0, nullptr);
        }
        HRESULT hr = sc->Present(0, 0);
        CHECK(SUCCEEDED(hr));
        total++;
        if (total % 50 == 0) {
            wchar_t title[512]{};
            GetWindowTextW(hwnd, title, 511);
            if (std::wstring(title).find(L"CFR DX12") != std::wstring::npos) sawTitle = true;
        }
        Sleep(1);
    }

    uint64_t frames = 0;
    double avg = 0, low1 = 0;
    int installed = stats(&frames, &avg, &low1);
    std::cout << "  presented " << total << " frames, hook counted " << frames << " | avg " << avg << " FPS | 1% low " << low1 << "\n";
    CHECK(installed == 1);
    CHECK(frames > 100);
    CHECK(frames <= total);
    CHECK(avg > 10.0);
    CHECK(low1 > 0.0);
    CHECK(sawTitle);

    using ResFn = int (*)(uint64_t*, uint32_t);
    auto resFn = reinterpret_cast<ResFn>(GetProcAddress(hook, "cfr_dx12_hook_resources"));
    CHECK(resFn);
    uint64_t rs[12] = {};
    int hooksOn = resFn(rs, 12);
    std::cout << "  device hooks=" << hooksOn << " | buffers " << (rs[0] >> 20) << " MB, textures " << (rs[1] >> 20) << " MB, RT " << (rs[2] >> 20)
              << " MB, heaps " << (rs[4] >> 20) << " MB (" << rs[5] << "), queues " << rs[9] << ", Execute calls " << rs[10] << "\n";
    CHECK(hooksOn >= 5);
    CHECK(rs[0] == (64ull << 20));
    CHECK(rs[1] == (16ull << 20));
    CHECK(rs[2] == (16ull << 20));
    CHECK(rs[4] == (32ull << 20) && rs[5] == 1);
    CHECK(rs[9] >= 1);
    CHECK(rs[10] >= 1);

    std::ifstream f(logPath.c_str(), std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    std::string log = ss.str();
    CHECK(log.find("Present hook installed") != std::string::npos);
    CHECK(log.find("measured swap chain: 640x360") != std::string::npos);
    std::cout << "  log: Present hook installed, swap chain 640x360 measured\n";

    sc->Release();
    sc1->Release();
    queue->Release();
    dev->Release();
    factory->Release();
    std::cout << "  PASS\n=== DX12 HOOK TEST PASSED ===\n";
    return 0;
}
