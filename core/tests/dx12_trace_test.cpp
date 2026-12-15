// Frame trace of the DX12 hook (cfr_dx12_trace.txt): a real swap chain, the hook DLL, and a command list that is recorded
// every frame with a KNOWN content (it is closed but never executed, so no GPU work depends on the unfinished state).
// The test checks that the report file lists exactly what was recorded.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3dcompiler.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#define CHECK(c) do { if (!(c)) { std::cout << "  FAIL: " #c " (line " << __LINE__ << ")\n"; return 1; } } while (0)

static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static std::string readAll(const std::wstring& p) {
    std::string out;
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

int main() {
    std::cout << "[DX12 trace] known command list -> report...\n";
    wchar_t exe[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    std::wstring dir = exe;
    dir.resize(dir.find_last_of(L"\\/") + 1);
    const std::wstring dllPath = dir + L"CrossFireDx12Hook.dll";
    const std::wstring logPath = dir + L"dx12_trace_test.log";
    const std::wstring markerPath = dir + L"cfr_dx12_trace.txt";
    const std::wstring reportPath = dir + L"dx12_trace.txt";
    DeleteFileW(logPath.c_str());
    DeleteFileW(reportPath.c_str());
    {
        FILE* m = _wfopen(markerPath.c_str(), L"wb");
        if (m) { fputs("1500", m); fclose(m); }
    }
    SetEnvironmentVariableW(L"CFR_DX12_HOOK_LOG", logPath.c_str());
    SetEnvironmentVariableW(L"CFR_DX12_HOOK_DELAY_MS", L"300");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CfrTraceTestWnd";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CFR trace test", WS_OVERLAPPEDWINDOW, 100, 100, 656, 399, nullptr, nullptr, wc.hInstance, nullptr);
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
    sd.Width = 640; sd.Height = 360;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc = nullptr;
    CHECK(SUCCEEDED(factory->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &sc)));

    HMODULE hook = LoadLibraryW(dllPath.c_str());
    CHECK(hook);

    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Resource *buf = nullptr, *buf2 = nullptr, *rt = nullptr;
    ID3D12DescriptorHeap *rtvHeap = nullptr, *srvHeap = nullptr, *cpuHeap = nullptr;
    ID3D12Resource* tex2 = nullptr;
    ID3D12RootSignature* rs = nullptr;
    ID3D12CommandSignature* cs = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12PipelineState *gpso = nullptr, *cpso = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS bufVa = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvH{};
    bool ready = false;
    const DWORD t0 = GetTickCount();
    uint64_t total = 0, recorded = 0;
    bool reportSeen = false;
    while (GetTickCount() - t0 < 40000 && !reportSeen) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (!ready && GetTickCount() - t0 > 1500) {
            ready = true;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 8ull << 20; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&buf))));
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&buf2))));
            bufVa = buf->GetGPUVirtualAddress();
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = 1920; td.Height = 1080; td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rt))));
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 2;
            CHECK(SUCCEEDED(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtvHeap))));
            rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            dev->CreateRenderTargetView(rt, nullptr, rtvH);
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 8;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            CHECK(SUCCEEDED(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&srvHeap))));
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            CHECK(SUCCEEDED(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&cpuHeap))));
            {   // a plain 256x256 texture and a buffer view, written into the CPU heap, then copied into the shader-visible heap two ways
                D3D12_RESOURCE_DESC t2{};
                t2.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                t2.Width = 256; t2.Height = 256; t2.DepthOrArraySize = 1; t2.MipLevels = 1;
                t2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                t2.SampleDesc.Count = 1;
                CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &t2, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&tex2))));
                const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                D3D12_CPU_DESCRIPTOR_HANDLE c0 = cpuHeap->GetCPUDescriptorHandleForHeapStart();
                D3D12_CPU_DESCRIPTOR_HANDLE c1 = c0; c1.ptr += inc;
                D3D12_SHADER_RESOURCE_VIEW_DESC tv{};
                tv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                tv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                tv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                tv.Texture2D.MipLevels = 1;
                dev->CreateShaderResourceView(tex2, &tv, c0);
                D3D12_SHADER_RESOURCE_VIEW_DESC bv{};
                bv.Format = DXGI_FORMAT_R32_FLOAT;
                bv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                bv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                bv.Buffer.NumElements = 1024;
                dev->CreateShaderResourceView(buf, &bv, c1);
                D3D12_CPU_DESCRIPTOR_HANDLE s0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
                dev->CopyDescriptorsSimple(2, s0, c0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                D3D12_CPU_DESCRIPTOR_HANDLE s4 = s0; s4.ptr += 4 * static_cast<SIZE_T>(inc);
                UINT one = 1;
                dev->CopyDescriptors(1, &s4, &one, 1, &c0, &one, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            // root signature: 1 CBV, 1 table (unbounded SRV range)
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 0xFFFFFFFFu;
            range.RegisterSpace = 1;   // the unbounded range must not overlap the bounded one
            range.OffsetInDescriptorsFromTableStart = 0;
            D3D12_DESCRIPTOR_RANGE range2{};
            range2.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range2.NumDescriptors = 2;
            range2.BaseShaderRegister = 0;
            range2.OffsetInDescriptorsFromTableStart = 0;
            D3D12_ROOT_PARAMETER rp[3]{};
            rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            rp[0].Descriptor.ShaderRegister = 0;
            rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[1].DescriptorTable.NumDescriptorRanges = 1;
            rp[1].DescriptorTable.pDescriptorRanges = &range;
            rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[2].DescriptorTable.NumDescriptorRanges = 1;
            rp[2].DescriptorTable.pDescriptorRanges = &range2;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 3; rsd.pParameters = rp;
            ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
            CHECK(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err)));
            CHECK(SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&rs))));
            // minimal pipeline states (a draw or dispatch recorded without one makes the AMD driver dereference null)
            using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
            HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
            CHECK(dc);
            auto compile = reinterpret_cast<CompileFn>(GetProcAddress(dc, "D3DCompile"));
            CHECK(compile);
            const char* vsSrc = "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0, 0, 0, 1); }";
            const char* csSrc = "[numthreads(1,1,1)] void main() {}";
            ID3DBlob *vsb = nullptr, *csb = nullptr;
            CHECK(SUCCEEDED(compile(vsSrc, strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsb, &err)));
            CHECK(SUCCEEDED(compile(csSrc, strlen(csSrc), "cs", nullptr, nullptr, "main", "cs_5_0", 0, 0, &csb, &err)));
            D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
            gd.pRootSignature = rs;
            gd.VS = {vsb->GetBufferPointer(), vsb->GetBufferSize()};
            gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            gd.RasterizerState.DepthClipEnable = TRUE;
            gd.SampleMask = 0xFFFFFFFFu;
            gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            gd.SampleDesc.Count = 1;
            CHECK(SUCCEEDED(dev->CreateGraphicsPipelineState(&gd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&gpso))));
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = rs;
            cd.CS = {csb->GetBufferPointer(), csb->GetBufferSize()};
            CHECK(SUCCEEDED(dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&cpso))));
            // command signature with GPU addresses in the arguments: vertex buffer view + indexed draw
            D3D12_INDIRECT_ARGUMENT_DESC args[2]{};
            args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
            args[0].VertexBuffer.Slot = 0;
            args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
            D3D12_COMMAND_SIGNATURE_DESC csd{};
            csd.ByteStride = sizeof(D3D12_VERTEX_BUFFER_VIEW) + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
            csd.NumArgumentDescs = 2; csd.pArgumentDescs = args;
            CHECK(SUCCEEDED(dev->CreateCommandSignature(&csd, nullptr, __uuidof(ID3D12CommandSignature), reinterpret_cast<void**>(&cs))));
            CHECK(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence))));
            CHECK(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc))));
            CHECK(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&list))));
            list->Close();
        }
        if (ready) {
            // every frame: the same known recording, never executed
            alloc->Reset();
            list->Reset(alloc, nullptr);
            D3D12_VIEWPORT vp{0, 0, 1920, 1080, 0, 1};
            list->BeginEvent(1, "PassA", 6);
            list->RSSetViewports(1, &vp);
            list->OMSetRenderTargets(1, &rtvH, TRUE, nullptr);
            list->SetGraphicsRootSignature(rs);
            list->SetPipelineState(gpso);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->SetGraphicsRootConstantBufferView(0, bufVa + 256);
            list->SetGraphicsRootDescriptorTable(1, srvHeap->GetGPUDescriptorHandleForHeapStart());
            list->SetGraphicsRootDescriptorTable(2, srvHeap->GetGPUDescriptorHandleForHeapStart());
            for (int k = 0; k < 10; ++k) list->DrawInstanced(3, 1, 0, 0);
            list->DrawIndexedInstanced(6, 2, 0, 0, 0);
            list->BeginEvent(1, "Sub", 4);
            list->SetComputeRootSignature(rs);
            list->SetPipelineState(cpso);
            list->Dispatch(120, 68, 1);
            list->Dispatch(120, 68, 1);
            list->Dispatch(8, 8, 8);
            list->EndEvent();
            list->EndEvent();
            list->SetGraphicsRootSignature(rs);
            list->SetPipelineState(gpso);
            list->CopyBufferRegion(buf2, 0, buf, 0, 1 << 20);
            D3D12_RESOURCE_BARRIER tb{};
            tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            tb.Transition.pResource = rt;
            tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            tb.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            list->ResourceBarrier(1, &tb);
            list->ExecuteIndirect(cs, 4, buf, 0, nullptr, 0);
            list->Close();
            ++recorded;
            queue->Signal(fence, recorded);
        }
        sc->Present(0, 0);
        ++total;
        if (total % 50 == 0) {
            const DWORD a = GetFileAttributesW(reportPath.c_str());
            if (a != INVALID_FILE_ATTRIBUTES) reportSeen = true;
        }
        Sleep(1);
    }
    Sleep(300);
    DeleteFileW(markerPath.c_str());
    CHECK(reportSeen);
    const std::string rep = readAll(reportPath);
    CHECK(!rep.empty());
    auto has = [&](const char* s) { return rep.find(s) != std::string::npos; };
    auto show = [&](const char* s) {
        const size_t p = rep.find(s);
        if (p == std::string::npos) { std::cout << "  (missing) " << s << "\n"; return; }
        const size_t e = rep.find('\n', p);
        std::cout << "  " << rep.substr(p, e - p) << "\n";
    };
    show("traced frame:");
    show("draws ");
    show("barriers:");
    show("raw GPU addresses");
    show("vertex-buffer sets");
    show("PassA");
    show("BOUNDED part");
    show("start 0 x1");
    show("sampled draws");
    show("120 x 68");
    // the recorded frame holds: 3 draws (1 indexed), 3 dispatches (2 of 120x68x1), 1 ExecuteIndirect, 1 buffer copy, 1 transition
    CHECK(has("draws 11 (indexed 1;"));
    CHECK(has("dispatches 3 (thread groups"));
    CHECK(has("ExecuteIndirect 1"));
    CHECK(has("buffer 1 (1.0 MB"));
    CHECK(has("transitions 1"));
    CHECK(has("graphics CBV 1"));
    CHECK(has("PassA"));
    CHECK(has("PassA/Sub"));
    CHECK(has("120 x 68"));
    CHECK(has("GPU ADDRESSES"));
    CHECK(has("T[S*@1]"));
    CHECK(has("T[S2]"));
    CHECK(has("BOUNDED part of descriptor tables"));
    CHECK(has("textures 1 (0 MB), buffers 1 (8 MB)"));
    CHECK(has("start 0 x1"));
    CHECK(has("sampled draws (every 8th, 1)"));
    CHECK(has("textures reachable directly per draw p50 1 "));
    CHECK(has("texture KB per draw p50 256 "));
    CHECK(has("vp  1920x1080"));
    CHECK(has("rt  1920x1080"));
    CHECK(has("resolved to a known buffer 1"));
    std::cout << "[DX12 trace] OK (" << rep.size() << " bytes of report)\n";
    return 0;   // the report stays next to the exe for inspection
}
