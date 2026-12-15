// CrossFire Reborn: linked-adapter (two nodes) API probe for the "game-transparent mGPU layer" design.
// Questions answered with real calls on this machine (no guessing):
//   1. Are GPU virtual addresses of resources equal when the SAME allocation sequence is made on node 0 and on node 1
//      (so a layer could mirror allocations and let the game's raw GPU addresses work on both nodes)?
//   2. Is a resource with CreationNodeMask = 3 (both nodes) accepted?  A descriptor heap, a command list, a queue with NodeMask = 3?
//   3. Do placed resources inside heaps of the same size on both nodes get equal addresses?
//   4. Does a resource created on node 1 and made visible to node 0 get an address that is usable on node 0 (same value as seen from both)?
// Needs CrossFire ON (GetNodeCount() == 2).
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

static const char* hrs(HRESULT h) {
    static char b[8][32];
    static int i = 0;
    i = (i + 1) & 7;
    std::snprintf(b[i], sizeof(b[i]), h == S_OK ? "OK" : "0x%08lX", static_cast<unsigned long>(h));
    return b[i];
}

static ID3D12Device* g_dev = nullptr;

static HRESULT makeBuf(UINT create, UINT visible, UINT64 size, ID3D12Resource** out, D3D12_HEAP_TYPE type = D3D12_HEAP_TYPE_DEFAULT) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    hp.CreationNodeMask = create;
    hp.VisibleNodeMask = visible;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          __uuidof(ID3D12Resource), reinterpret_cast<void**>(out));
}

int main() {
    IDXGIFactory4* fac = nullptr;
    if (FAILED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac)))) return 1;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        ID3D12Device* t = nullptr;
        if (SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&t)))) {
            if (t->GetNodeCount() >= 2) { g_dev = t; break; }
            t->Release();
        }
        a->Release();
    }
    if (!g_dev) { std::printf("No linked adapter with 2 nodes (enable CrossFire). SKIP\n"); return 2; }
    std::printf("== linked-adapter probe: GetNodeCount() = %u\n\n", g_dev->GetNodeCount());

    // 1. mirrored allocation sequences
    std::printf("[1] mirrored committed buffers (same order, same sizes on node 0 and node 1): GPU virtual addresses\n");
    const UINT64 sizes[] = {1u << 20, 256u << 10, 16u << 20, 64u << 10, 4u << 20, 1u << 20, 128u << 20, 64u << 10};
    int equal = 0, total = 0;
    for (UINT64 sz : sizes) {
        ID3D12Resource *a = nullptr, *b = nullptr;
        const HRESULT h0 = makeBuf(1, 1, sz, &a), h1 = makeBuf(2, 2, sz, &b);
        if (h0 != S_OK || h1 != S_OK) { std::printf("    %8llu KB: create node0 %s, node1 %s\n", static_cast<unsigned long long>(sz >> 10), hrs(h0), hrs(h1)); continue; }
        const auto va0 = a->GetGPUVirtualAddress(), va1 = b->GetGPUVirtualAddress();
        std::printf("    %8llu KB: node0 0x%016llX   node1 0x%016llX   %s\n", static_cast<unsigned long long>(sz >> 10), static_cast<unsigned long long>(va0), static_cast<unsigned long long>(va1),
                    va0 == va1 ? "EQUAL" : "different");
        ++total;
        if (va0 == va1) ++equal;
    }
    std::printf("    -> %d of %d pairs have equal addresses\n\n", equal, total);

    // 2. creation with both nodes, node masks of other objects
    {
        ID3D12Resource* r = nullptr;
        std::printf("[2] CreationNodeMask = 3 (both nodes) committed buffer: %s\n", hrs(makeBuf(3, 3, 1u << 20, &r)));
        std::printf("    CreationNodeMask = 1, VisibleNodeMask = 3: %s\n", hrs(makeBuf(1, 3, 1u << 20, &r)));
        std::printf("    CreationNodeMask = 2, VisibleNodeMask = 3: %s\n", hrs(makeBuf(2, 3, 1u << 20, &r)));
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 64; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE; hd.NodeMask = 3;
        ID3D12DescriptorHeap* dh = nullptr;
        std::printf("    shader-visible descriptor heap with NodeMask = 3: %s\n", hrs(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&dh))));
        hd.NodeMask = 2;
        std::printf("    shader-visible descriptor heap with NodeMask = 2: %s\n", hrs(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&dh))));
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; qd.NodeMask = 3;
        ID3D12CommandQueue* q = nullptr;
        std::printf("    direct queue with NodeMask = 3: %s\n", hrs(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q))));
        ID3D12CommandAllocator* al = nullptr;
        g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&al));
        ID3D12GraphicsCommandList* cl = nullptr;
        std::printf("    direct command list with NodeMask = 3: %s\n\n", hrs(g_dev->CreateCommandList(3, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl))));
    }

    // 3. placed resources in mirrored heaps
    {
        std::printf("[3] mirrored heaps with placed buffers\n");
        const UINT64 heapSize = 64u << 20;
        ID3D12Heap* h[2] = {};
        for (UINT n = 0; n < 2; ++n) {
            D3D12_HEAP_DESC hd{};
            hd.SizeInBytes = heapSize;
            hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            hd.Properties.CreationNodeMask = 1u << n; hd.Properties.VisibleNodeMask = 1u << n;
            hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
            const HRESULT r = g_dev->CreateHeap(&hd, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&h[n]));
            if (r != S_OK) std::printf("    heap on node %u: %s\n", n, hrs(r));
        }
        if (h[0] && h[1]) {
            int eq = 0, tot = 0;
            for (UINT64 off : {0ull, 1ull << 20, 8ull << 20, 32ull << 20}) {
                ID3D12Resource* p[2] = {};
                for (UINT n = 0; n < 2; ++n) {
                    D3D12_RESOURCE_DESC d{};
                    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    d.Width = 1u << 20; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
                    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    g_dev->CreatePlacedResource(h[n], off, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&p[n]));
                }
                if (p[0] && p[1]) {
                    const auto v0 = p[0]->GetGPUVirtualAddress(), v1 = p[1]->GetGPUVirtualAddress();
                    std::printf("    offset %5llu KB: node0 0x%016llX   node1 0x%016llX   %s\n", static_cast<unsigned long long>(off >> 10), static_cast<unsigned long long>(v0), static_cast<unsigned long long>(v1), v0 == v1 ? "EQUAL" : "different");
                    ++tot;
                    if (v0 == v1) ++eq;
                }
            }
            std::printf("    -> %d of %d placed pairs have equal addresses\n\n", eq, tot);
        }
    }

    // 4. one resource created on node 1, visible to node 0
    {
        ID3D12Resource* r = nullptr;
        const HRESULT h = makeBuf(2, 3, 4u << 20, &r);
        std::printf("[4] resource created on node 1, visible to nodes 0 and 1: %s", hrs(h));
        if (h == S_OK) std::printf("  address 0x%016llX (a single value; whether node 0 reads the right data from it is a separate data test, see CrossFireRemoteMemProbe)", static_cast<unsigned long long>(r->GetGPUVirtualAddress()));
        std::printf("\n");
    }
    return 0;
}
