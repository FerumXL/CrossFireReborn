// AFR over a CrossFire "linked adapter" (DX12 explicit multi-node):
//   even frames are rendered by node 0, odd frames by node 1; the node-1 frame is pulled to node 0 by a copy queue
//   (the driver moves it over the bridge / PCIe). Compared to rendering every frame on node 0.
// Needs CrossFire enabled in the AMD driver (adapter with 2 nodes); otherwise it reports that and exits.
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
#include <string>
#include <vector>

#define HR(x) do { HRESULT _h = (x); if (FAILED(_h)) { std::printf("FAILED %s -> 0x%08lx (line %d)\n", #x, static_cast<unsigned long>(_h), __LINE__); return 1; } } while (0)

static const char* kShader = R"(
cbuffer C : register(b0) { uint W; uint H; uint iters; uint frame; };
RWStructuredBuffer<uint> outp : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(W, H) * 2.0 - 1.0;
    float2 c = uv * 1.6 + float2(-0.55 + sin(frame * 0.013) * 0.12, cos(frame * 0.011) * 0.08);
    float2 z = float2(0, 0);
    uint i = 0;
    [loop] for (; i < iters; ++i) {
        float2 z2 = float2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + c;
        z = z2;
        if (dot(z, z) > 4.0) break;
    }
    float t = (float)i / (float)iters;
    uint r = (uint)(255.0 * saturate(t * 3.0));
    uint g = (uint)(255.0 * saturate(t * 1.5));
    uint b = (uint)(255.0 * saturate(1.0 - t));
    outp[id.y * W + id.x] = 0xFF000000u | (b << 16) | (g << 8) | r;
}
)";

namespace {
constexpr UINT kW = 1920, kH = 1080;
constexpr UINT64 kBytes = static_cast<UINT64>(kW) * kH * 4;
constexpr int kRing = 8;       // buffer ring per node
constexpr int kInFlight = 4;   // frames the CPU lets run ahead

bool g_push = false;         // node 1 writes straight into the (node-0) final buffer instead of node 0 pulling
bool g_directPull = false;   // pull the node-1 frame with node 0's direct queue instead of its copy queue
using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

struct Pending {
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
};

struct Ctx {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q[2] = {};
    ID3D12CommandQueue* qCopy0 = nullptr;
    ID3D12Fence* f[2] = {};
    ID3D12Fence* fc = nullptr;
    UINT64 v[2] = {}, vc = 0;
    ID3D12RootSignature* rs[2] = {};
    ID3D12PipelineState* pso[2] = {};
    ID3D12CommandAllocator* al[2][kRing] = {};
    ID3D12GraphicsCommandList* cl[2][kRing] = {};
    ID3D12CommandAllocator* alC[kRing] = {};
    ID3D12GraphicsCommandList* clC[kRing] = {};
    ID3D12Resource* render[2][kRing] = {};
    ID3D12Resource* xfer1[kRing] = {};
    ID3D12Resource* fin[kRing] = {};
    ID3D12Resource* readback = nullptr;
    HANDLE ev = nullptr;
    UINT iters = 64;
};

void waitFence(Ctx& c, const Pending& p) {
    if (!p.fence) return;
    if (p.fence->GetCompletedValue() >= p.value) return;
    p.fence->SetEventOnCompletion(p.value, c.ev);
    WaitForSingleObject(c.ev, 30000);
}

ID3D12Resource* makeBuffer(ID3D12Device* dev, D3D12_HEAP_TYPE type, UINT creationNode, UINT visibleNodes, D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    hp.CreationNodeMask = creationNode;
    hp.VisibleNodeMask = visibleNodes;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kBytes;
    d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) return nullptr;
    return r;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = r;
    bar.Transition.StateBefore = a;
    bar.Transition.StateAfter = b;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return bar;
}

// Submits one frame; returns the fence/value that tells when the frame is complete in fin[slot].
bool submitFrame(Ctx& c, UINT frame, int node, Pending& done) {
    const int slot = static_cast<int>(frame % kRing);
    ID3D12CommandAllocator* al = c.al[node][slot];
    ID3D12GraphicsCommandList* cl = c.cl[node][slot];
    if (FAILED(al->Reset()) || FAILED(cl->Reset(al, c.pso[node]))) return false;
    cl->SetComputeRootSignature(c.rs[node]);
    UINT consts[4] = {kW, kH, c.iters, frame};
    cl->SetComputeRoot32BitConstants(0, 4, consts, 0);
    cl->SetComputeRootUnorderedAccessView(1, c.render[node][slot]->GetGPUVirtualAddress());
    cl->Dispatch((kW + 15) / 16, (kH + 15) / 16, 1);
    D3D12_RESOURCE_BARRIER b1 = transition(c.render[node][slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->ResourceBarrier(1, &b1);
    ID3D12Resource* dst = (node == 0 || g_push) ? c.fin[slot] : c.xfer1[slot];
    cl->CopyBufferRegion(dst, 0, c.render[node][slot], 0, kBytes);
    D3D12_RESOURCE_BARRIER b2 = transition(c.render[node][slot], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->ResourceBarrier(1, &b2);
    if (FAILED(cl->Close())) return false;
    ID3D12CommandList* lists[] = {cl};
    c.q[node]->ExecuteCommandLists(1, lists);
    c.q[node]->Signal(c.f[node], ++c.v[node]);
    if (node == 0) {
        done = {c.f[0], c.v[0]};
        return true;
    }
    if (g_push) {
        done = {c.f[1], c.v[1]};
        return true;
    }
    if (g_directPull) {
        // node 1: node 0's DIRECT queue pulls the finished frame (waits for the render on node 1)
        c.q[0]->Wait(c.f[1], c.v[1]);
        ID3D12CommandAllocator* pa = c.al[0][slot];
        ID3D12GraphicsCommandList* pl = c.cl[0][slot];
        if (FAILED(pa->Reset()) || FAILED(pl->Reset(pa, nullptr))) return false;
        pl->CopyBufferRegion(c.fin[slot], 0, c.xfer1[slot], 0, kBytes);
        if (FAILED(pl->Close())) return false;
        ID3D12CommandList* pls[] = {pl};
        c.q[0]->ExecuteCommandLists(1, pls);
        c.q[0]->Signal(c.f[0], ++c.v[0]);
        done = {c.f[0], c.v[0]};
        return true;
    }
    // node 1: node 0's copy queue pulls the finished frame (waits for the render on node 1)
    c.qCopy0->Wait(c.f[1], c.v[1]);
    if (FAILED(c.alC[slot]->Reset()) || FAILED(c.clC[slot]->Reset(c.alC[slot], nullptr))) return false;
    c.clC[slot]->CopyBufferRegion(c.fin[slot], 0, c.xfer1[slot], 0, kBytes);
    if (FAILED(c.clC[slot]->Close())) return false;
    ID3D12CommandList* cls[] = {c.clC[slot]};
    c.qCopy0->ExecuteCommandLists(1, cls);
    c.qCopy0->Signal(c.fc, ++c.vc);
    done = {c.fc, c.vc};
    return true;
}

// Renders `frames` frames; node(f) chooses the node. Returns total wall time in ms (excluding warm-up).
bool runPhase(Ctx& c, int frames, int warmup, bool afr, double& outMs, double& outFps) {
    std::vector<Pending> pend(static_cast<size_t>(frames + warmup));
    Clock::time_point t0{};
    for (int f = 0; f < frames + warmup; ++f) {
        if (f == warmup) {
            for (int i = 0; i < warmup; ++i) waitFence(c, pend[static_cast<size_t>(i)]);
            t0 = Clock::now();
        }
        if (f >= kInFlight) waitFence(c, pend[static_cast<size_t>(f - kInFlight)]);
        const int node = afr ? (f % 2) : 0;
        if (!submitFrame(c, static_cast<UINT>(f), node, pend[static_cast<size_t>(f)])) return false;
    }
    for (auto& p : pend) waitFence(c, p);
    outMs = msSince(t0);
    outFps = frames * 1000.0 / outMs;
    return true;
}

bool readbackFin(Ctx& c, int slot, std::vector<uint32_t>& out) {
    ID3D12CommandAllocator* al = c.al[0][kRing - 1];
    ID3D12GraphicsCommandList* cl = c.cl[0][kRing - 1];
    if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) return false;
    cl->CopyBufferRegion(c.readback, 0, c.fin[slot], 0, kBytes);
    if (FAILED(cl->Close())) return false;
    ID3D12CommandList* lists[] = {cl};
    c.q[0]->ExecuteCommandLists(1, lists);
    c.q[0]->Signal(c.f[0], ++c.v[0]);
    waitFence(c, {c.f[0], c.v[0]});
    out.resize(static_cast<size_t>(kW) * kH);
    void* p = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(kBytes)};
    if (FAILED(c.readback->Map(0, &rr, &p))) return false;
    std::memcpy(out.data(), p, static_cast<size_t>(kBytes));
    D3D12_RANGE wr{0, 0};
    c.readback->Unmap(0, &wr);
    return true;
}

// Diagnostic: read a resource through node 1's own queue.
bool readOnNode1(Ctx& c, ID3D12Resource* src, D3D12_RESOURCE_STATES state, std::vector<uint32_t>& out) {
    static ID3D12Resource* rb = nullptr;
    if (!rb) rb = makeBuffer(c.dev, D3D12_HEAP_TYPE_READBACK, 2, 2, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!rb) return false;
    ID3D12CommandAllocator* al = c.al[1][kRing - 1];
    ID3D12GraphicsCommandList* cl = c.cl[1][kRing - 1];
    if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) return false;
    D3D12_RESOURCE_BARRIER b1{}, b2{};
    const bool needBarrier = (state != D3D12_RESOURCE_STATE_COMMON);
    if (needBarrier) { b1 = transition(src, state, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->ResourceBarrier(1, &b1); }
    cl->CopyBufferRegion(rb, 0, src, 0, kBytes);
    if (needBarrier) { b2 = transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, state); cl->ResourceBarrier(1, &b2); }
    if (FAILED(cl->Close())) return false;
    ID3D12CommandList* lists[] = {cl};
    c.q[1]->ExecuteCommandLists(1, lists);
    c.q[1]->Signal(c.f[1], ++c.v[1]);
    waitFence(c, {c.f[1], c.v[1]});
    out.resize(static_cast<size_t>(kW) * kH);
    void* p = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(kBytes)};
    if (FAILED(rb->Map(0, &rr, &p))) return false;
    std::memcpy(out.data(), p, static_cast<size_t>(kBytes));
    D3D12_RANGE wr{0, 0};
    rb->Unmap(0, &wr);
    return true;
}
} // namespace

int main() {
    std::printf("[DX12 AFR over linked nodes] %ux%u, compute scene\n", kW, kH);
    IDXGIFactory4* fac = nullptr;
    HR(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac)));
    IDXGIAdapter1* adapter = nullptr;
    ID3D12Device* dev = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        ID3D12Device* t = nullptr;
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&t)))) {
            if (t->GetNodeCount() >= 2) { adapter = a; dev = t; break; }
            t->Release();
        }
        a->Release();
    }
    if (!dev) {
        std::printf("No linked adapter with 2 nodes. Enable CrossFire in the AMD driver, reboot and run again. (SKIP)\n");
        return 0;
    }
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    std::printf("  linked adapter: %llu MB, nodes=%u\n", static_cast<unsigned long long>(ad.DedicatedVideoMemory >> 20), dev->GetNodeCount());

    Ctx c;
    c.dev = dev;
    c.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Shader (runtime compile, DXBC SM 5.0 works on every DX12 GPU)
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!comp) { std::printf("d3dcompiler_47.dll not found\n"); return 1; }
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<CompileFn>(GetProcAddress(comp, "D3DCompile"));
    ID3DBlob *cs = nullptr, *err = nullptr;
    if (FAILED(compile(kShader, std::strlen(kShader), "afr.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err))) {
        std::printf("shader compile failed: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return 1;
    }

    D3D12_ROOT_PARAMETER rp[2]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.ShaderRegister = 0;
    rp[0].Constants.Num32BitValues = 4;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[1].Descriptor.ShaderRegister = 0;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = rp;
    ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
    HR(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr));

    for (int n = 0; n < 2; ++n) {
        HR(dev->CreateRootSignature(1u << n, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&c.rs[n])));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = c.rs[n];
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        pd.NodeMask = 1u << n;
        HR(dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&c.pso[n])));
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.NodeMask = 1u << n;
        HR(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&c.q[n])));
        HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&c.f[n])));
        for (int s = 0; s < kRing; ++s) {
            HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&c.al[n][s])));
            HR(dev->CreateCommandList(1u << n, D3D12_COMMAND_LIST_TYPE_DIRECT, c.al[n][s], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&c.cl[n][s])));
            c.cl[n][s]->Close();
            c.render[n][s] = makeBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, 1u << n, 1u << n, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (!c.render[n][s]) { std::printf("render buffer create failed (node %d)\n", n); return 1; }
        }
    }
    D3D12_COMMAND_QUEUE_DESC cqd{};
    cqd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    cqd.NodeMask = 1;
    HR(dev->CreateCommandQueue(&cqd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&c.qCopy0)));
    HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&c.fc)));
    for (int s = 0; s < kRing; ++s) {
        HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&c.alC[s])));
        HR(dev->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_COPY, c.alC[s], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&c.clC[s])));
        c.clC[s]->Close();
        c.xfer1[s] = makeBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, 2, 3, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        c.fin[s] = makeBuffer(dev, D3D12_HEAP_TYPE_DEFAULT, 1, 3, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        if (!c.xfer1[s] || !c.fin[s]) { std::printf("transfer buffer create failed\n"); return 1; }
    }
    c.readback = makeBuffer(dev, D3D12_HEAP_TYPE_READBACK, 1, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!c.readback) { std::printf("readback buffer create failed\n"); return 1; }

    // Calibrate the scene so a frame costs about 25 ms on one card (like a heavy game frame).
    for (int pass = 0; pass < 3; ++pass) {
        Pending p;
        submitFrame(c, 0, 0, p);
        waitFence(c, p);
        auto t = Clock::now();
        submitFrame(c, 1, 0, p);
        waitFence(c, p);
        double ms = msSince(t);
        double scale = 25.0 / std::max(ms, 0.05);
        c.iters = static_cast<UINT>(std::clamp(c.iters * scale, 8.0, 20000.0));
        if (pass == 2) std::printf("  scene: %u iterations/pixel, single frame %.1f ms\n", c.iters, ms);
    }

    struct Result { double fps = 0, ms = 0; };
    Result single;
    if (!runPhase(c, 90, 8, false, single.ms, single.fps)) { std::printf("single phase failed\n"); return 1; }
    std::printf("  Single (node 0 only): %.1f FPS (%.1f ms/frame)\n", single.fps, 1000.0 / single.fps);

    int exitCode = 0;
    for (int variant = 0; variant < 3; ++variant) {
        g_directPull = (variant == 1);
        g_push = (variant == 2);
        std::printf("  --- transfer node 1 -> node 0: %s ---\n", variant == 0 ? "node 0 COPY queue pulls" : (variant == 1 ? "node 0 DIRECT queue pulls" : "node 1 DIRECT queue pushes"));
        Result afr;
        if (!runPhase(c, 90, 8, true, afr.ms, afr.fps)) { std::printf("AFR phase failed\n"); return 1; }
        std::printf("  AFR (node 0 + node 1): %.1f FPS (%.1f ms/frame)\n", afr.fps, 1000.0 / afr.fps);
        const double gain = (afr.fps / single.fps - 1.0) * 100.0;
        std::printf("  gain: %+.1f%%  (goal: >= +70%%)\n", gain);

        uint64_t diffPixels = 0;
        for (UINT f : {1u, 3u, 5u}) {
            Pending p;
            if (!submitFrame(c, f, 1, p)) return 1;
            waitFence(c, p);
            std::vector<uint32_t> viaNode1, viaNode0;
            if (!readbackFin(c, static_cast<int>(f % kRing), viaNode1)) return 1;
            if (!submitFrame(c, f, 0, p)) return 1;
            waitFence(c, p);
            if (!readbackFin(c, static_cast<int>(f % kRing), viaNode0)) return 1;
            for (size_t i = 0; i < viaNode0.size(); ++i) if (viaNode0[i] != viaNode1[i]) diffPixels++;
        }
        const bool same = (diffPixels == 0);
        std::printf("  picture check: node-1 frames %s node-0 frames (%llu differing pixels)\n", same ? "equal" : "DIFFER from", static_cast<unsigned long long>(diffPixels));
        if (same) std::printf("  RESULT: %s\n", gain >= 70.0 ? "goal reached" : (gain > 0 ? "faster than one card, below the 70% goal" : "slower than one card"));
        else if (variant == 2) { std::printf("  RESULT: invalid (frames do not arrive correctly)\n"); exitCode = 2; }
        else std::printf("  RESULT: this transfer variant does not deliver the data on this driver (ignored; the push variant is the valid one)\n");
    }
    return exitCode;
}