// CrossFire Reborn: live demo of split rendering by object ownership over two linked R9 270X nodes.
// Window with the rendered scene; keys switch between one card and two cards and between a small and a big (2400 MB)
// texture set. The title shows FPS, frame time and the video memory used on each card.
//   1 = one card        2 = two cards        B = small / big texture set        T = tint objects by the card that drew them
//   Esc = quit
// The big set (2400 MB) does not fit one card (2048 MB), so it only runs in the two-card mode.
// Needs CrossFire enabled in the AMD driver (adapter with 2 nodes).

// The rendering engine (device, queues, shaders, split submission) is shared with the console test.
#define main cfr_split_test_main
#include "dx12_split_test.cpp"
#undef main

#include <dxgi1_5.h>

namespace {
const char* kResolve = R"(
cbuffer C : register(b0) { uint W; uint H; uint mode; uint pad; };
RWByteAddressBuffer src : register(u1);
RWTexture2D<float4> dstTex : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    uint c = src.Load((id.y * W + id.x) * 8);
    float4 col = float4((float)(c & 255u) / 255.0, (float)((c >> 8) & 255u) / 255.0, (float)((c >> 16) & 255u) / 255.0, 1.0);
    if (id.y < 10) col = (mode == 1) ? float4(0.10, 0.80, 0.30, 1.0) : float4(0.95, 0.55, 0.10, 1.0);   // green = two cards, orange = one card
    dstTex[id.xy] = col;
}
)";

bool g_running = true;
bool g_wantSingle = false, g_wantDual = false, g_wantToggleBig = false, g_wantTint = false;
bool g_showMsg = false;

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CLOSE: g_running = false; return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        case WM_KEYDOWN:
            if (w == VK_ESCAPE) g_running = false;
            else if (w == '1') g_wantSingle = true;
            else if (w == '2') g_wantDual = true;
            else if (w == 'B') g_wantToggleBig = true;
            else if (w == 'T') g_wantTint = true;
            return 0;
        default: break;
    }
    return DefWindowProcW(h, m, w, l);
}

void drain() {
    waitFor(g_n[0].fence);
    waitFor(g_n[1].fence);
    waitFor(g_n[1].fCopy);
}

double calibrateSmall(Scene& sc) {
    sc = {256, 16384};
    double ms = 25;
    for (int pass = 0; pass < 3; ++pass) {
        if (!setupTextures(sc, true)) return -1;
        Pending p;
        submit(0, false, sc, p); waitFor(p.f);
        auto t = Clock::now();
        submit(1, false, sc, p); waitFor(p.f);
        ms = msSince(t);
        sc.objects = static_cast<UINT>(std::clamp(sc.objects * (25.0 / std::max(ms, 0.05)), 32.0, 30000.0)) & ~1u;
    }
    return ms;
}
} // namespace

int main() {
    std::printf("CrossFire Reborn: demo of two-card split rendering\n");
    const int r = initEngine();
    if (r == 2) { std::printf("Включите CrossFire в драйвере AMD, перезагрузите ПК и запустите снова.\n"); return 0; }
    if (r != 0) return r;

    // ---- window + swap chain on node 0 ----
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"CfrDualDemo";
    RegisterClassExW(&wc);
    RECT rc{0, 0, 1280, 720};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CrossFire Reborn", WS_OVERLAPPEDWINDOW, 80, 60, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { std::printf("window failed\n"); return 1; }
    ShowWindow(hwnd, SW_SHOW);

    BOOL tearing = FALSE;
    {
        IDXGIFactory5* f5 = nullptr;
        if (SUCCEEDED(g_fac->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&f5))) && f5) {
            f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
            f5->Release();
        }
    }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = kW; sd.Height = kH;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    IDXGISwapChain1* sc1 = nullptr;
    HR(g_fac->CreateSwapChainForHwnd(g_n[0].q, hwnd, &sd, nullptr, nullptr, &sc1));
    IDXGISwapChain3* swap = nullptr;
    HR(sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swap)));
    g_fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    ID3D12Resource* backBuf[3] = {};
    for (UINT i = 0; i < 3; ++i) HR(swap->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&backBuf[i])));

    // ---- resolve pass: colour+depth buffer -> texture -> back buffer ----
    ID3D12DescriptorHeap* heap = nullptr;
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 1;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hd.NodeMask = 1;
        HR(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&heap)));
    }
    ID3D12Resource* uavTex = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = kW; td.Height = kH; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        HR(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&uavTex)));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_dev->CreateUnorderedAccessView(uavTex, nullptr, &uv, heap->GetCPUDescriptorHandleForHeapStart());
    }
    ID3D12RootSignature* resolveRs = nullptr;
    ID3D12PipelineState* resolvePso = nullptr;
    {
        HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
        using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
        auto compile = reinterpret_cast<CompileFn>(comp ? GetProcAddress(comp, "D3DCompile") : nullptr);
        ID3DBlob *cs = nullptr, *err = nullptr;
        if (!compile || FAILED(compile(kResolve, std::strlen(kResolve), "resolve.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err))) {
            std::printf("resolve shader failed: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
            return 1;
        }
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER rp[3]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants.Num32BitValues = 4;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[1].Descriptor.ShaderRegister = 1;
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[2].DescriptorTable.NumDescriptorRanges = 1;
        rp[2].DescriptorTable.pDescriptorRanges = &range;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 3;
        rsd.pParameters = rp;
        ID3DBlob *blob = nullptr, *rerr = nullptr;
        HR(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr));
        HR(g_dev->CreateRootSignature(1, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&resolveRs)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = resolveRs;
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        pd.NodeMask = 1;
        HR(g_dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&resolvePso)));
    }
    ID3D12CommandAllocator* alP[kRing] = {};
    ID3D12GraphicsCommandList* clP[kRing] = {};
    for (int s = 0; s < kRing; ++s) {
        HR(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alP[s])));
        HR(g_dev->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_DIRECT, alP[s], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&clP[s])));
        clP[s]->Close();
    }

    IDXGIAdapter3* ad3 = nullptr;
    g_adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3));

    // ---- scene ----
    Scene small{};
    std::printf("Подготовка сцены...\n");
    const double calMs = calibrateSmall(small);
    if (calMs < 0) { std::printf("cannot prepare the small scene\n"); return 1; }
    std::printf("Малый набор: %u объектов, кадр на одной карте %.1f мс\n", small.objects, calMs);
    Scene big{600, 1u << 20};
    Scene cur = small;
    bool isBig = false;
    bool dual = true;
    g_tint = 1;

    std::vector<Pending> ring(static_cast<size_t>(kRing));
    UINT frame = 0;
    UINT64 shown = 0;
    auto lastTitle = Clock::now();
    UINT framesInWindow = 0;
    double fps = 0, frameMs = 0;
    std::wstring note;
    DXGI_QUERY_VIDEO_MEMORY_INFO mi[2]{};

    while (g_running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g_running) break;

        if (g_wantSingle || g_wantDual || g_wantToggleBig || g_wantTint) {
            drain();
            if (g_wantTint) g_tint = g_tint ? 0 : 1;
            if (g_wantSingle) {
                if (isBig) note = L"Большой набор (2400 МБ) не помещается в одну карту, режим «Одна карта» недоступен";
                else { dual = false; note.clear(); }
            }
            if (g_wantDual) { dual = true; note.clear(); }
            if (g_wantToggleBig) {
                isBig = !isBig;
                cur = isBig ? big : small;
                if (isBig) { dual = true; note.clear(); }
                std::printf("Переключаю набор текстур: %s\n", isBig ? "большой 2400 МБ (по 1200 МБ на карту)" : "малый");
                if (!setupTextures(cur, !isBig)) {
                    std::printf("Не удалось подготовить набор, возвращаюсь к малому\n");
                    isBig = false; cur = small;
                    if (!setupTextures(cur, true)) return 1;
                }
            }
            g_wantSingle = g_wantDual = g_wantToggleBig = g_wantTint = false;
            framesInWindow = 0;
            lastTitle = Clock::now();
        }

        if (frame >= static_cast<UINT>(kInFlight)) waitFor(ring[(frame - kInFlight) % kRing].f);
        const int slot = static_cast<int>(frame % kRing);
        Pending p;
        if (!submit(frame, dual, cur, p)) { std::printf("submit failed\n"); break; }

        // resolve into the back buffer and present
        {
            const UINT bi = swap->GetCurrentBackBufferIndex();
            ID3D12CommandAllocator* al = alP[slot];
            ID3D12GraphicsCommandList* cl = clP[slot];
            if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) break;
            ID3D12DescriptorHeap* heaps[] = {heap};
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetPipelineState(resolvePso);
            cl->SetComputeRootSignature(resolveRs);
            UINT c4[4] = {kW, kH, dual ? 1u : 0u, 0};
            cl->SetComputeRoot32BitConstants(0, 4, c4, 0);
            ID3D12Resource* src = dual ? g_n[0].out[slot] : g_outRef[slot];
            cl->SetComputeRootUnorderedAccessView(1, src->GetGPUVirtualAddress());
            cl->SetComputeRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
            cl->Dispatch((kW + 15) / 16, (kH + 15) / 16, 1);
            D3D12_RESOURCE_BARRIER b[2] = {trans(uavTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                           trans(backBuf[bi], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
            cl->ResourceBarrier(2, b);
            cl->CopyResource(backBuf[bi], uavTex);
            D3D12_RESOURCE_BARRIER b2[2] = {trans(uavTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                            trans(backBuf[bi], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)};
            cl->ResourceBarrier(2, b2);
            cl->Close();
            ID3D12CommandList* ls[] = {cl};
            g_n[0].q->ExecuteCommandLists(1, ls);
            g_n[0].q->Signal(g_n[0].fence.f, ++g_n[0].fence.v);
            p.f = {g_n[0].fence.f, g_n[0].fence.v};
            ring[slot] = p;
            swap->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        }
        ++frame;
        ++shown;
        ++framesInWindow;

        const double since = msSince(lastTitle);
        if (since >= 500.0) {
            fps = framesInWindow * 1000.0 / since;
            frameMs = 1000.0 / std::max(fps, 0.001);
            framesInWindow = 0;
            lastTitle = Clock::now();
            if (ad3) {
                ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi[0]);
                ad3->QueryVideoMemoryInfo(1, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi[1]);
            }
            wchar_t title[512];
            swprintf(title, 512, L"CrossFire Reborn | %ls | %.1f FPS (%.1f мс) | Данные: %ls | Карта 0: %.0f/%.0f МБ  Карта 1: %.0f/%.0f МБ | [1] одна [2] две [B] набор [T] цвет [Esc]%ls%ls",
                     dual ? L"ДВЕ КАРТЫ" : L"ОДНА КАРТА", fps, frameMs, isBig ? L"большой 2400 МБ" : L"малый",
                     mi[0].CurrentUsage / 1048576.0, mi[0].Budget / 1048576.0, mi[1].CurrentUsage / 1048576.0, mi[1].Budget / 1048576.0,
                     note.empty() ? L"" : L" | ", note.c_str());
            SetWindowTextW(hwnd, title);
        }
    }
    drain();
    std::printf("Готово: показано кадров %llu\n", static_cast<unsigned long long>(shown));
    return 0;
}
