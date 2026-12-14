// Can a shader on one node read a buffer that physically lives in the OTHER node's VRAM (CrossFire linked adapter)?
// And how fast? This decides whether the second card's memory can be used as an extension of the first one
// without replicating the game's command lists.
//   A) node 0 reads a buffer in node 0 memory (local reference)
//   B) node 0 reads a buffer in node 1 memory (remote)  <- the case we need
//   C) node 1 reads a buffer in node 0 memory (remote, reverse direction)
// The data are verified with a checksum, because earlier tests showed that a fast copy can still deliver nothing.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define HR(x) do { HRESULT _h = (x); if (FAILED(_h)) { std::printf("FAILED %s -> 0x%08lx (line %d)\n", #x, static_cast<unsigned long>(_h), __LINE__); return 1; } } while (0)

static const char* kShader = R"(
cbuffer C : register(b0) { uint words; uint threads; uint p0; uint p1; };
StructuredBuffer<uint> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);
[numthreads(256, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint s = 0;
    for (uint i = id.x; i < words; i += threads) s += src[i];
    dst[id.x] = s;
}
)";

namespace {
using Clock = std::chrono::steady_clock;
constexpr UINT kThreads = 256 * 1024;

uint32_t pattern(uint64_t i) { return static_cast<uint32_t>(i * 2654435761ull) ^ 0x9e3779b9u; }

struct Node {
    ID3D12CommandQueue* q = nullptr;
    ID3D12Fence* f = nullptr;
    UINT64 v = 0;
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Resource* dst = nullptr;       // checksum output, local to this node
    ID3D12Resource* readback = nullptr;  // node-local readback
};

ID3D12Device* g_dev = nullptr;
HANDLE g_ev = nullptr;

ID3D12Resource* makeBuf(D3D12_HEAP_TYPE type, UINT create, UINT visible, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    hp.CreationNodeMask = create;
    hp.VisibleNodeMask = visible;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) return nullptr;
    return r;
}

void waitFor(Node& n) {
    if (n.f->GetCompletedValue() >= n.v) return;
    n.f->SetEventOnCompletion(n.v, g_ev);
    WaitForSingleObject(g_ev, 60000);
}

// Fills `target` (owned by node `owner`) with the test pattern through an upload buffer on that node.
bool fillOwned(Node& owner, UINT ownerIdx, ID3D12Resource* target, UINT64 bytes) {
    ID3D12Resource* up = makeBuf(D3D12_HEAP_TYPE_UPLOAD, 1u << ownerIdx, 1u << ownerIdx, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!up) { std::printf("  upload buffer for node %u failed\n", ownerIdx); return false; }
    void* p = nullptr;
    D3D12_RANGE none{0, 0};
    if (FAILED(up->Map(0, &none, &p))) return false;
    uint32_t* w = static_cast<uint32_t*>(p);
    const uint64_t words = bytes / 4;
    for (uint64_t i = 0; i < words; ++i) w[i] = pattern(i);
    up->Unmap(0, nullptr);
    if (FAILED(owner.al->Reset()) || FAILED(owner.cl->Reset(owner.al, nullptr))) return false;
    owner.cl->CopyBufferRegion(target, 0, up, 0, bytes);
    owner.cl->Close();
    ID3D12CommandList* ls[] = {owner.cl};
    owner.q->ExecuteCommandLists(1, ls);
    owner.q->Signal(owner.f, ++owner.v);
    waitFor(owner);
    up->Release();
    return true;
}

// Node `reader` runs the checksum shader over `src`. Returns false if the data were wrong.
bool readTest(Node& reader, UINT readerIdx, ID3D12Resource* src, UINT64 bytes, double& gbps, bool& dataOk) {
    const uint64_t words = bytes / 4;
    uint64_t expect = 0;
    for (uint64_t i = 0; i < words; ++i) expect += pattern(i);
    const uint32_t expect32 = static_cast<uint32_t>(expect);

    double best = 1e30;
    uint32_t got32 = 0;
    for (int it = 0; it < 6; ++it) {
        if (FAILED(reader.al->Reset()) || FAILED(reader.cl->Reset(reader.al, reader.pso))) return false;
        reader.cl->SetComputeRootSignature(reader.rs);
        UINT c[4] = {static_cast<UINT>(words), kThreads, 0, 0};
        reader.cl->SetComputeRoot32BitConstants(0, 4, c, 0);
        reader.cl->SetComputeRootShaderResourceView(1, src->GetGPUVirtualAddress());
        reader.cl->SetComputeRootUnorderedAccessView(2, reader.dst->GetGPUVirtualAddress());
        reader.cl->Dispatch(kThreads / 256, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = reader.dst;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        reader.cl->ResourceBarrier(1, &b);
        reader.cl->CopyBufferRegion(reader.readback, 0, reader.dst, 0, kThreads * 4ull);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        reader.cl->ResourceBarrier(1, &b);
        reader.cl->Close();
        ID3D12CommandList* ls[] = {reader.cl};
        auto t0 = Clock::now();
        reader.q->ExecuteCommandLists(1, ls);
        reader.q->Signal(reader.f, ++reader.v);
        waitFor(reader);
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (it > 0) best = std::min(best, ms);
        if (it == 5) {
            void* p = nullptr;
            D3D12_RANGE rr{0, kThreads * 4ull};
            if (FAILED(reader.readback->Map(0, &rr, &p))) return false;
            const uint32_t* o = static_cast<const uint32_t*>(p);
            uint64_t total = 0;
            for (UINT i = 0; i < kThreads; ++i) total += o[i];
            got32 = static_cast<uint32_t>(total);
            D3D12_RANGE wr{0, 0};
            reader.readback->Unmap(0, &wr);
        }
    }
    (void)readerIdx;
    gbps = (static_cast<double>(bytes) / 1073741824.0) / (best / 1000.0);
    dataOk = (got32 == expect32);
    return true;
}

// ---- copy engines: every direction, direct and copy queue, WITH data verification ----------------------------------
struct CopyQ {
    ID3D12CommandQueue* q = nullptr;
    ID3D12Fence* f = nullptr;
    UINT64 v = 0;
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
};
bool makeCopyQ(UINT node, D3D12_COMMAND_LIST_TYPE type, CopyQ& c) {
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = type;
    qd.NodeMask = 1u << node;
    if (FAILED(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&c.q)))) return false;
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&c.f)))) return false;
    if (FAILED(g_dev->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&c.al)))) return false;
    if (FAILED(g_dev->CreateCommandList(1u << node, type, c.al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&c.cl)))) return false;
    c.cl->Close();
    return true;
}
void waitCopy(CopyQ& c) {
    if (c.f->GetCompletedValue() >= c.v) return;
    c.f->SetEventOnCompletion(c.v, g_ev);
    WaitForSingleObject(g_ev, 60000);
}
// Copies src -> dst on queue `c`; returns best time in ms over several runs.
double timeCopy(CopyQ& c, ID3D12Resource* src, ID3D12Resource* dst, UINT64 bytes) {
    double best = 1e30;
    for (int i = 0; i < 6; ++i) {
        if (FAILED(c.al->Reset()) || FAILED(c.cl->Reset(c.al, nullptr))) return -1;
        c.cl->CopyBufferRegion(dst, 0, src, 0, bytes);
        c.cl->Close();
        ID3D12CommandList* ls[] = {c.cl};
        auto t0 = Clock::now();
        c.q->ExecuteCommandLists(1, ls);
        c.q->Signal(c.f, ++c.v);
        waitCopy(c);
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (i > 0) best = std::min(best, ms);
    }
    return best;
}
// Reads `dst` back through its owner node (a local copy to host memory) and compares with the expected checksum.
bool verifyDst(CopyQ& ownerDirect, ID3D12Resource* readback, ID3D12Resource* dst, UINT64 bytes, uint32_t expect32) {
    if (FAILED(ownerDirect.al->Reset()) || FAILED(ownerDirect.cl->Reset(ownerDirect.al, nullptr))) return false;
    ownerDirect.cl->CopyBufferRegion(readback, 0, dst, 0, bytes);
    ownerDirect.cl->Close();
    ID3D12CommandList* ls[] = {ownerDirect.cl};
    ownerDirect.q->ExecuteCommandLists(1, ls);
    ownerDirect.q->Signal(ownerDirect.f, ++ownerDirect.v);
    waitCopy(ownerDirect);
    void* p = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(bytes)};
    if (FAILED(readback->Map(0, &rr, &p))) return false;
    const uint32_t* w = static_cast<const uint32_t*>(p);
    uint64_t sum = 0;
    for (UINT64 i = 0; i < bytes / 4; ++i) sum += w[i];
    D3D12_RANGE wr{0, 0};
    readback->Unmap(0, &wr);
    return static_cast<uint32_t>(sum) == expect32;
}

int copyEngineTests(Node nodes[2]) {
    std::printf("--- copy engines between the nodes (each result is verified by reading the destination back) ---\n");
    const UINT64 bytes = 64ull << 20;
    uint64_t expect = 0;
    for (uint64_t i = 0; i < bytes / 4; ++i) expect += pattern(i);
    const uint32_t expect32 = static_cast<uint32_t>(expect);

    ID3D12Resource* src[2];
    src[0] = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1, 3, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);   // data on node 0
    src[1] = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 2, 3, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);   // data on node 1
    if (!src[0] || !src[1] || !fillOwned(nodes[0], 0, src[0], bytes) || !fillOwned(nodes[1], 1, src[1], bytes)) { std::printf("  setup failed\n"); return 3; }
    ID3D12Resource* rb[2];
    rb[0] = makeBuf(D3D12_HEAP_TYPE_READBACK, 1, 1, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    rb[1] = makeBuf(D3D12_HEAP_TYPE_READBACK, 2, 2, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    CopyQ direct[2], copyq[2];
    for (UINT n = 0; n < 2; ++n) {
        if (!makeCopyQ(n, D3D12_COMMAND_LIST_TYPE_DIRECT, direct[n]) || !makeCopyQ(n, D3D12_COMMAND_LIST_TYPE_COPY, copyq[n])) { std::printf("  queue creation failed\n"); return 3; }
    }
    struct Case { const char* name; UINT execNode; bool useCopyQueue; UINT srcNode; UINT dstNode; };
    const Case cases[] = {
        {"node 1 writes into node 0 memory (push, direct queue)", 1, false, 1, 0},
        {"node 1 writes into node 0 memory (push, copy queue)  ", 1, true, 1, 0},
        {"node 1 reads node 0 memory (pull, direct queue)      ", 1, false, 0, 1},
        {"node 1 reads node 0 memory (pull, copy queue)        ", 1, true, 0, 1},
        {"node 0 reads node 1 memory (pull, direct queue)      ", 0, false, 1, 0},
        {"node 0 reads node 1 memory (pull, copy queue)        ", 0, true, 1, 0},
        {"node 0 writes into node 1 memory (push, direct queue)", 0, false, 0, 1},
        {"node 0 writes into node 1 memory (push, copy queue)  ", 0, true, 0, 1},
    };
    for (const Case& c : cases) {
        ID3D12Resource* dst = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1u << c.dstNode, 3, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);   // fresh, zeroed
        if (!dst) { std::printf("  %s: cannot create destination\n", c.name); continue; }
        CopyQ& q = c.useCopyQueue ? copyq[c.execNode] : direct[c.execNode];
        double ms = timeCopy(q, src[c.srcNode], dst, bytes);
        const bool ok = verifyDst(direct[c.dstNode], rb[c.dstNode], dst, bytes, expect32);
        const double gbps = ms > 0 ? (static_cast<double>(bytes) / 1073741824.0) / (ms / 1000.0) : 0;
        std::printf("  %s %7.2f GB/s  data %s\n", c.name, gbps, ok ? "OK" : "WRONG (not delivered)");
        dst->Release();
    }
    // reference: each card <-> system memory over its own PCIe slot (no bridge involved), same copy method
    std::printf("--- reference: each card to/from system memory (its own PCIe slot) ---\n");
    for (UINT n = 0; n < 2; ++n) {
        const UINT m = 1u << n;
        ID3D12Resource* up = makeBuf(D3D12_HEAP_TYPE_UPLOAD, m, m, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        ID3D12Resource* dev = makeBuf(D3D12_HEAP_TYPE_DEFAULT, m, 3, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        ID3D12Resource* rbk = makeBuf(D3D12_HEAP_TYPE_READBACK, m, m, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!up || !dev || !rbk) { std::printf("  node %u: cannot create buffers\n", n); continue; }
        const double msUp = timeCopy(copyq[n], up, dev, bytes);
        const double msDown = timeCopy(copyq[n], dev, rbk, bytes);
        const double g = 1.0 / 1024.0;
        std::printf("  node %u  system memory -> card: %6.2f GB/s | card -> system memory: %6.2f GB/s (copy queue)\n", n,
                    msUp > 0 ? (bytes / 1048576.0) * g / (msUp / 1000.0) : 0, msDown > 0 ? (bytes / 1048576.0) * g / (msDown / 1000.0) : 0);
        up->Release(); dev->Release(); rbk->Release();
    }
    return 0;
}
} // namespace

int main() {
    std::printf("[DX12 remote memory probe] can a node read the other node's VRAM?\n");
    IDXGIFactory4* fac = nullptr;
    HR(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac)));
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        ID3D12Device* t = nullptr;
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&t)))) {
            if (t->GetNodeCount() >= 2) { g_dev = t; break; }
            t->Release();
        }
        a->Release();
    }
    if (!g_dev) {
        std::printf("No linked adapter with 2 nodes. Enable CrossFire in the AMD driver, reboot and run again. (SKIP)\n");
        return 0;
    }
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<CompileFn>(comp ? GetProcAddress(comp, "D3DCompile") : nullptr);
    if (!compile) { std::printf("d3dcompiler_47.dll missing\n"); return 1; }
    ID3DBlob *cs = nullptr, *err = nullptr;
    if (FAILED(compile(kShader, std::strlen(kShader), "probe.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err))) {
        std::printf("shader compile failed: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return 1;
    }
    D3D12_ROOT_PARAMETER rp[3]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.Num32BitValues = 4;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 3;
    rsd.pParameters = rp;
    ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
    HR(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr));

    Node nodes[2];
    for (UINT n = 0; n < 2; ++n) {
        Node& N = nodes[n];
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.NodeMask = 1u << n;
        HR(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&N.q)));
        HR(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&N.f)));
        HR(g_dev->CreateRootSignature(1u << n, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&N.rs)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = N.rs;
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        pd.NodeMask = 1u << n;
        HR(g_dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&N.pso)));
        HR(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&N.al)));
        HR(g_dev->CreateCommandList(1u << n, D3D12_COMMAND_LIST_TYPE_DIRECT, N.al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&N.cl)));
        N.cl->Close();
        N.dst = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1u << n, 1u << n, kThreads * 4ull, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        N.readback = makeBuf(D3D12_HEAP_TYPE_READBACK, 1u << n, 1u << n, kThreads * 4ull, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!N.dst || !N.readback) { std::printf("node %u buffers failed\n", n); return 1; }
    }

    int exitCode = 0;
    bool remoteWorks = false;
    for (UINT64 mb : {64ull, 256ull}) {
        const UINT64 bytes = mb << 20;
        std::printf("--- %llu MB buffer ---\n", static_cast<unsigned long long>(mb));
        ID3D12Resource* b0 = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1, 3, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);   // lives on node 0
        ID3D12Resource* b1 = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 2, 3, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);   // lives on node 1
        if (!b0 || !b1) { std::printf("  cannot create the %llu MB buffers on both nodes\n", static_cast<unsigned long long>(mb)); exitCode = 3; break; }
        if (!fillOwned(nodes[0], 0, b0, bytes) || !fillOwned(nodes[1], 1, b1, bytes)) { std::printf("  fill failed\n"); exitCode = 3; break; }

        double g = 0;
        bool ok = false;
        if (readTest(nodes[0], 0, b0, bytes, g, ok)) std::printf("  A) node 0 reads node 0 memory (local):  %7.2f GB/s  data %s\n", g, ok ? "OK" : "WRONG");
        double gB = 0;
        bool okB = false;
        if (readTest(nodes[0], 0, b1, bytes, gB, okB)) std::printf("  B) node 0 reads node 1 memory (REMOTE): %7.2f GB/s  data %s\n", gB, okB ? "OK" : "WRONG");
        double gC = 0;
        bool okC = false;
        if (readTest(nodes[1], 1, b0, bytes, gC, okC)) std::printf("  C) node 1 reads node 0 memory (remote): %7.2f GB/s  data %s\n", gC, okC ? "OK" : "WRONG");
        double gD = 0;
        bool okD = false;
        if (readTest(nodes[1], 1, b1, bytes, gD, okD)) std::printf("  D) node 1 reads node 1 memory (local):  %7.2f GB/s  data %s  (control: was the buffer filled?)\n", gD, okD ? "OK" : "WRONG");
        remoteWorks = okB;
        b0->Release();
        b1->Release();
    }
    int cr = copyEngineTests(nodes);
    if (cr) exitCode = cr;
    std::printf("RESULT: %s\n", remoteWorks ? "node 0 can read node 1 memory (data verified) -> the second card's VRAM can extend the first one"
                                            : "remote read did not deliver the data -> the second card's VRAM cannot be used this way");
    return exitCode;
}
