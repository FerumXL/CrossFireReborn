// Probe for the CrossFire (linked adapter) path: how many DX12 nodes does the driver expose and how fast
// is a copy from one node to the other (the driver decides: bridge or PCIe).
// Run it with CrossFire ENABLED in the AMD driver; with it disabled it just reports 1 node per adapter.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <chrono>
#include <cstdio>
#include <vector>

static bool copyTest(ID3D12Device* dev, UINT srcNode, UINT dstNode, UINT64 size, double& gbps) {
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.NodeMask = 1u << dstNode;
    ID3D12CommandQueue* q = nullptr;
    if (FAILED(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q)))) return false;
    ID3D12CommandAllocator* al = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&al)))) return false;
    ID3D12GraphicsCommandList* cl = nullptr;
    if (FAILED(dev->CreateCommandList(1u << dstNode, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl)))) return false;

    auto makeBuf = [&](UINT node, ID3D12Resource** out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1u << node;
        hp.VisibleNodeMask = 3u;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(out)));
    };
    ID3D12Resource *src = nullptr, *dst = nullptr;
    if (!makeBuf(srcNode, &src) || !makeBuf(dstNode, &dst)) return false;

    ID3D12Fence* fence = nullptr;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence)))) return false;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    const int iters = 12;
    UINT64 fv = 0;
    double best = 1e30;
    for (int i = 0; i < iters; ++i) {
        al->Reset();
        cl->Reset(al, nullptr);
        cl->CopyBufferRegion(dst, 0, src, 0, size);
        cl->Close();
        ID3D12CommandList* lists[] = {cl};
        auto t0 = std::chrono::steady_clock::now();
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence, ++fv);
        fence->SetEventOnCompletion(fv, ev);
        WaitForSingleObject(ev, 10000);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (i > 1) best = std::min(best, ms);
    }
    gbps = (static_cast<double>(size) / 1073741824.0) / (best / 1000.0);
    CloseHandle(ev);
    fence->Release(); dst->Release(); src->Release(); cl->Release(); al->Release(); q->Release();
    return true;
}

int main() {
    IDXGIFactory4* f = nullptr;
    CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&f));
    int linked = 0;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (f->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { a->Release(); continue; }
        ID3D12Device* dev = nullptr;
        if (FAILED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev)))) { a->Release(); continue; }
        D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o));
        const UINT nodes = dev->GetNodeCount();
        std::printf("adapter %u: vendor %04x dev %04x, %llu MB, nodes=%u, CrossNodeSharingTier=%d\n", i, d.VendorId, d.DeviceId,
                    static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20), nodes, static_cast<int>(o.CrossNodeSharingTier));
        if (nodes >= 2) {
            linked++;
            for (UINT64 mb : {16ull, 64ull}) {
                double a01 = 0, a10 = 0;
                bool ok01 = copyTest(dev, 0, 1, mb << 20, a01);
                bool ok10 = copyTest(dev, 1, 0, mb << 20, a10);
                std::printf("  %llu MB copy: node0 -> node1 %s%.2f GB/s | node1 -> node0 %s%.2f GB/s\n", static_cast<unsigned long long>(mb),
                            ok01 ? "" : "FAILED ", a01, ok10 ? "" : "FAILED ", a10);
            }
        }
        dev->Release();
        a->Release();
    }
    if (linked == 0) std::printf("No linked adapter (nodes>=2). Enable CrossFire in the AMD driver, reboot and run again.\n");
    else std::printf("Linked adapter found: the driver exposes both cards as nodes of one DX12 device.\n");
    f->Release();
    return 0;
}
