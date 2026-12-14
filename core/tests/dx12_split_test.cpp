// Split rendering by object ownership over a CrossFire linked adapter (DX12 explicit multi-node):
//   * the scene objects are divided between the two nodes; each node keeps ONLY the texture data of ITS objects
//     in its own VRAM and draws them at the same time as the other node;
//   * node 1 pushes its colour+depth (8 bytes/pixel) into node 0's memory (the direction that works on this driver);
//   * node 0 merges by depth.
// Phases: V) picture equals the single-card reference; T) speed against one card;
//         B) a texture set larger than one card's VRAM (each node holds half).
// Needs CrossFire enabled in the AMD driver (2 nodes). Argument "--big-single" also renders the big set on one card
// (it spills into system memory and can be very slow).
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

static const char* kRender = R"(
cbuffer C : register(b0) { uint W; uint H; uint regionWords; uint ownersCount; uint ownerId; uint frame; uint objects; uint pad; };
RWByteAddressBuffer outp : register(u0);
RWByteAddressBuffer tex : register(u1);
uint hashu(uint x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return x; }
float h01(uint x) { return float(hashu(x) & 0xFFFFu) * (1.0 / 65535.0); }
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    float u = ((float)id.x + 0.5) / (float)W * 2.0 - 1.0;
    float v = ((float)id.y + 0.5) / (float)H * 2.0 - 1.0;
    u *= (float)W / (float)H;
    float3 dir = normalize(float3(u, v, 1.0));
    float bestT = 1.0e30;
    uint bestColor = 0xFF302018u;
    float ang = (float)frame * 0.02;
    const uint step = (ownersCount > 1) ? ownersCount : 1;
    const uint start = (ownersCount > 1) ? ownerId : 0;
    for (uint i = start; i < objects; i += step) {
        float3 c = float3((h01(i * 3 + 1) - 0.5) * 6.0, (h01(i * 3 + 2) - 0.5) * 3.5, 3.0 + h01(i * 3 + 3) * 9.0);
        c.x += sin(ang + (float)i) * 0.4;
        float r = 0.35 + h01(i * 7 + 5) * 0.5;
        float b = dot(dir, c);
        float disc = b * b - (dot(c, c) - r * r);
        if (disc < 0.0) continue;
        float t = b - sqrt(disc);
        if (t <= 0.0 || t >= bestT) continue;
        float3 hit = dir * t - c;
        int2 q = (int2)floor((hit.xy / r) * 31.0 + 32.0);
        uint off = ((uint)(q.y & 63) * 64u + (uint)(q.x & 63)) % regionWords;
        uint local = (ownersCount > 1) ? (i / ownersCount) : i;
        uint texel = tex.Load((local * regionWords + off) * 4);
        float lit = saturate(0.35 + 0.65 * (-hit.z / r));
        uint li = (uint)(lit * 255.0);
        uint rr = ((texel & 255u) * li) / 255u;
        uint gg = (((texel >> 8) & 255u) * li) / 255u;
        uint bb = (((texel >> 16) & 255u) * li) / 255u;
        if (pad != 0 && ownersCount > 1) {   // demo: tint by the node that drew the object
            float3 tn = (ownerId == 0) ? float3(0.78, 0.90, 1.00) : float3(1.00, 0.78, 0.78);
            rr = (uint)((float)rr * tn.x); gg = (uint)((float)gg * tn.y); bb = (uint)((float)bb * tn.z);
        }
        bestColor = 0xFF000000u | (bb << 16) | (gg << 8) | rr;
        bestT = t;
    }
    outp.Store2((id.y * W + id.x) * 8, uint2(bestColor, asuint(bestT)));
}
)";

static const char* kFill = R"(
cbuffer C : register(b0) { uint W; uint H; uint regionWords; uint ownersCount; uint ownerId; uint frame; uint objects; uint totalWords; };
RWByteAddressBuffer outp : register(u0);
RWByteAddressBuffer tex : register(u1);
uint hashu(uint x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return x; }
[numthreads(256, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w = id.y * (4096u * 256u) + id.x;
    if (w >= totalWords) return;
    uint local = w / regionWords;
    uint off = w % regionWords;
    uint obj = (ownersCount > 1) ? (local * ownersCount + ownerId) : local;
    tex.Store(w * 4, hashu(obj * 2654435761u + off * 40503u + 12345u) | 0xFF000000u);
}
)";

static const char* kMerge = R"(
cbuffer C : register(b0) { uint W; uint H; uint a; uint b; uint c; uint d; uint e; uint f; };
ByteAddressBuffer remote : register(t0);
RWByteAddressBuffer outp : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    uint o = (id.y * W + id.x) * 8;
    uint2 r = remote.Load2(o);
    uint2 l = outp.Load2(o);
    if (asfloat(r.y) < asfloat(l.y)) outp.Store2(o, r);
}
)";

namespace {
constexpr UINT kW = 1920, kH = 1080;
constexpr UINT64 kOutBytes = static_cast<UINT64>(kW) * kH * 8;
constexpr int kRing = 10;
constexpr int kInFlight = 6;
using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

ID3D12Device* g_dev = nullptr;
HANDLE g_ev = nullptr;

struct Fenced { ID3D12Fence* f = nullptr; UINT64 v = 0; };
void waitFor(const Fenced& p) {
    if (!p.f || p.f->GetCompletedValue() >= p.v) return;
    p.f->SetEventOnCompletion(p.v, g_ev);
    WaitForSingleObject(g_ev, 120000);
}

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
D3D12_RESOURCE_BARRIER trans(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return x;
}

struct Pso { ID3D12RootSignature* rs = nullptr; ID3D12PipelineState* pso = nullptr; };

struct Node {
    ID3D12CommandQueue* q = nullptr;
    Fenced fence;
    ID3D12CommandAllocator* al[kRing * 2] = {};
    ID3D12GraphicsCommandList* cl[kRing * 2] = {};
    Pso render, fill;
    ID3D12CommandQueue* qCopy = nullptr;           // node 1: DMA queue that pushes the finished frame to node 0
    Fenced fCopy;
    ID3D12CommandAllocator* alCopy[kRing] = {};
    ID3D12GraphicsCommandList* clCopy[kRing] = {};
    ID3D12Resource* out[kRing] = {};
    ID3D12Resource* tex = nullptr;
    UINT64 texBytes = 0;
};

struct Scene {
    UINT objects = 0;
    UINT regionWords = 0;
};

UINT g_tint = 0;          // demo: colour objects by the node that drew them
IDXGIFactory4* g_fac = nullptr;
IDXGIAdapter1* g_adapter = nullptr;
Node g_n[2];
Pso g_merge;
ID3D12Resource* g_remote[kRing] = {};
ID3D12Resource* g_outRef[kRing] = {};   // reference output on node 0
ID3D12Resource* g_texAll = nullptr;      // reference: all textures on node 0
UINT64 g_texAllBytes = 0;
ID3D12Resource* g_readback = nullptr;

bool makePso(const char* src, UINT nodeMask, UINT rootKind, Pso& out) {
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<CompileFn>(comp ? GetProcAddress(comp, "D3DCompile") : nullptr);
    if (!compile) return false;
    ID3DBlob *cs = nullptr, *err = nullptr;
    if (FAILED(compile(src, std::strlen(src), "s.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err))) {
        std::printf("shader compile failed: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    D3D12_ROOT_PARAMETER rp[3]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.Num32BitValues = 8;
    if (rootKind == 0) {   // render / fill: u0, u1
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[1].Descriptor.ShaderRegister = 0;
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[2].Descriptor.ShaderRegister = 1;
    } else {               // merge: t0, u0
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        rp[1].Descriptor.ShaderRegister = 0;
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[2].Descriptor.ShaderRegister = 0;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 3;
    rsd.pParameters = rp;
    ID3DBlob *blob = nullptr, *rerr = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr))) return false;
    if (FAILED(g_dev->CreateRootSignature(nodeMask, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&out.rs)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = out.rs;
    pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    pd.NodeMask = nodeMask;
    return SUCCEEDED(g_dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&out.pso)));
}

struct Consts { UINT v[8]; };

void bindAndDispatch(ID3D12GraphicsCommandList* cl, const Pso& p, const Consts& c, D3D12_GPU_VIRTUAL_ADDRESS a1, D3D12_GPU_VIRTUAL_ADDRESS a2, UINT gx, UINT gy, bool srv1) {
    cl->SetPipelineState(p.pso);
    cl->SetComputeRootSignature(p.rs);
    cl->SetComputeRoot32BitConstants(0, 8, c.v, 0);
    if (srv1) cl->SetComputeRootShaderResourceView(1, a1); else cl->SetComputeRootUnorderedAccessView(1, a1);
    cl->SetComputeRootUnorderedAccessView(2, a2);
    cl->Dispatch(gx, gy, 1);
}

bool fillTexData(Node& n, UINT nodeIdx, ID3D12Resource* tex, UINT64 bytes, UINT objectsHere, UINT regionWords, UINT ownersCount) {
    // dummy u0 (needs a valid address): use the node's first out buffer
    const UINT64 totalWords = bytes / 4;
    const UINT rowWords = 4096u * 256u;
    const UINT rows = static_cast<UINT>((totalWords + rowWords - 1) / rowWords);
    (void)objectsHere;
    Consts c{};
    c.v[2] = regionWords;
    c.v[3] = ownersCount;
    c.v[4] = nodeIdx;
    c.v[7] = static_cast<UINT>(totalWords);
    if (FAILED(n.al[0]->Reset()) || FAILED(n.cl[0]->Reset(n.al[0], nullptr))) return false;
    bindAndDispatch(n.cl[0], n.fill, c, n.out[0]->GetGPUVirtualAddress(), tex->GetGPUVirtualAddress(), 4096, rows, false);
    n.cl[0]->Close();
    ID3D12CommandList* ls[] = {n.cl[0]};
    n.q->ExecuteCommandLists(1, ls);
    n.q->Signal(n.fence.f, ++n.fence.v);
    waitFor(n.fence);
    return true;
}

// Frame submission. split=false: everything on node 0 from g_texAll into g_outRef. split=true: both nodes + push + merge into n[0].out.
struct Pending { Fenced f; };

bool submit(UINT frame, bool split, const Scene& sc, Pending& done) {
    const int s = static_cast<int>(frame % kRing);
    Node& n0 = g_n[0];
    Node& n1 = g_n[1];
    const UINT gx = (kW + 15) / 16, gy = (kH + 15) / 16;
    if (!split) {
        ID3D12CommandAllocator* al = n0.al[s];
        ID3D12GraphicsCommandList* cl = n0.cl[s];
        if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) return false;
        Consts c{};
        c.v[0] = kW; c.v[1] = kH; c.v[2] = sc.regionWords; c.v[3] = 1; c.v[4] = 0; c.v[5] = frame; c.v[6] = sc.objects; c.v[7] = g_tint;
        bindAndDispatch(cl, n0.render, c, g_outRef[s]->GetGPUVirtualAddress(), g_texAll->GetGPUVirtualAddress(), gx, gy, false);
        cl->Close();
        ID3D12CommandList* ls[] = {cl};
        n0.q->ExecuteCommandLists(1, ls);
        n0.q->Signal(n0.fence.f, ++n0.fence.v);
        done.f = {n0.fence.f, n0.fence.v};
        return true;
    }
    // node 1: render its objects on the direct queue, then its DMA (copy) queue pushes colour+depth into node 0's memory
    // while the direct queue already renders the next frame.
    {
        ID3D12CommandAllocator* al = n1.al[s];
        ID3D12GraphicsCommandList* cl = n1.cl[s];
        if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) return false;
        D3D12_RESOURCE_BARRIER bIn = trans(n1.out[s], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->ResourceBarrier(1, &bIn);
        Consts c{};
        c.v[0] = kW; c.v[1] = kH; c.v[2] = sc.regionWords; c.v[3] = 2; c.v[4] = 1; c.v[5] = frame; c.v[6] = sc.objects; c.v[7] = g_tint;
        bindAndDispatch(cl, n1.render, c, n1.out[s]->GetGPUVirtualAddress(), n1.tex->GetGPUVirtualAddress(), gx, gy, false);
        D3D12_RESOURCE_BARRIER bOut = trans(n1.out[s], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        cl->ResourceBarrier(1, &bOut);
        cl->Close();
        ID3D12CommandList* ls[] = {cl};
        n1.q->ExecuteCommandLists(1, ls);
        n1.q->Signal(n1.fence.f, ++n1.fence.v);

        ID3D12CommandAllocator* ca = n1.alCopy[s];
        ID3D12GraphicsCommandList* cc = n1.clCopy[s];
        if (FAILED(ca->Reset()) || FAILED(cc->Reset(ca, nullptr))) return false;
        cc->CopyBufferRegion(g_remote[s], 0, n1.out[s], 0, kOutBytes);
        cc->Close();
        n1.qCopy->Wait(n1.fence.f, n1.fence.v);
        ID3D12CommandList* cls[] = {cc};
        n1.qCopy->ExecuteCommandLists(1, cls);
        n1.qCopy->Signal(n1.fCopy.f, ++n1.fCopy.v);
    }
    // node 0: render its objects, wait for node 1's push, merge by depth
    {
        ID3D12CommandAllocator* al = n0.al[s];
        ID3D12GraphicsCommandList* cl = n0.cl[s];
        if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) return false;
        Consts c{};
        c.v[0] = kW; c.v[1] = kH; c.v[2] = sc.regionWords; c.v[3] = 2; c.v[4] = 0; c.v[5] = frame; c.v[6] = sc.objects; c.v[7] = g_tint;
        bindAndDispatch(cl, n0.render, c, n0.out[s]->GetGPUVirtualAddress(), n0.tex->GetGPUVirtualAddress(), gx, gy, false);
        cl->Close();
        ID3D12CommandList* ls[] = {cl};
        n0.q->ExecuteCommandLists(1, ls);
        n0.q->Wait(n1.fCopy.f, n1.fCopy.v);
        ID3D12CommandAllocator* al2 = n0.al[kRing + s];
        ID3D12GraphicsCommandList* cl2 = n0.cl[kRing + s];
        if (FAILED(al2->Reset()) || FAILED(cl2->Reset(al2, nullptr))) return false;
        Consts m{};
        m.v[0] = kW; m.v[1] = kH;
        bindAndDispatch(cl2, g_merge, m, g_remote[s]->GetGPUVirtualAddress(), n0.out[s]->GetGPUVirtualAddress(), gx, gy, true);
        cl2->Close();
        ID3D12CommandList* ls2[] = {cl2};
        n0.q->ExecuteCommandLists(1, ls2);
        n0.q->Signal(n0.fence.f, ++n0.fence.v);
        done.f = {n0.fence.f, n0.fence.v};
    }
    return true;
}

bool runPhase(bool split, const Scene& sc, int frames, int warmup, double& fps) {
    std::vector<Pending> pend(static_cast<size_t>(frames + warmup));
    Clock::time_point t0{};
    for (int f = 0; f < frames + warmup; ++f) {
        if (f == warmup) {
            for (int i = 0; i < warmup; ++i) waitFor(pend[static_cast<size_t>(i)].f);
            t0 = Clock::now();
        }
        if (f >= kInFlight) waitFor(pend[static_cast<size_t>(f - kInFlight)].f);
        if (!submit(static_cast<UINT>(f), split, sc, pend[static_cast<size_t>(f)])) return false;
    }
    for (auto& p : pend) waitFor(p.f);
    fps = frames * 1000.0 / msSince(t0);
    return true;
}

bool readOut(ID3D12Resource* buf, std::vector<uint32_t>& colors) {
    Node& n0 = g_n[0];
    ID3D12CommandAllocator* al = n0.al[kRing * 2 - 1];
    ID3D12GraphicsCommandList* cl = n0.cl[kRing * 2 - 1];
    if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) return false;
    D3D12_RESOURCE_BARRIER b1 = trans(buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->ResourceBarrier(1, &b1);
    cl->CopyBufferRegion(g_readback, 0, buf, 0, kOutBytes);
    D3D12_RESOURCE_BARRIER b2 = trans(buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->ResourceBarrier(1, &b2);
    cl->Close();
    ID3D12CommandList* ls[] = {cl};
    n0.q->ExecuteCommandLists(1, ls);
    n0.q->Signal(n0.fence.f, ++n0.fence.v);
    waitFor(n0.fence);
    void* p = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(kOutBytes)};
    if (FAILED(g_readback->Map(0, &rr, &p))) return false;
    const uint32_t* w = static_cast<const uint32_t*>(p);
    colors.resize(static_cast<size_t>(kW) * kH);
    for (size_t i = 0; i < colors.size(); ++i) colors[i] = w[i * 2];
    D3D12_RANGE wr{0, 0};
    g_readback->Unmap(0, &wr);
    return true;
}

void freeTex() {
    for (int i = 0; i < 2; ++i) if (g_n[i].tex) { g_n[i].tex->Release(); g_n[i].tex = nullptr; }
    if (g_texAll) { g_texAll->Release(); g_texAll = nullptr; }
}

bool setupTextures(const Scene& sc, bool withReference) {
    freeTex();
    const UINT64 perObject = static_cast<UINT64>(sc.regionWords) * 4;
    const UINT n0 = (sc.objects + 1) / 2, n1 = sc.objects / 2;
    g_n[0].texBytes = perObject * std::max<UINT>(n0, 1);
    g_n[1].texBytes = perObject * std::max<UINT>(n1, 1);
    g_texAllBytes = perObject * sc.objects;
    g_n[0].tex = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1, 1, g_n[0].texBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_n[1].tex = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 2, 2, g_n[1].texBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!g_n[0].tex || !g_n[1].tex) { std::printf("  cannot allocate the per-node texture buffers (%llu MB / %llu MB)\n", static_cast<unsigned long long>(g_n[0].texBytes >> 20), static_cast<unsigned long long>(g_n[1].texBytes >> 20)); return false; }
    if (withReference) {
        g_texAll = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1, 1, g_texAllBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!g_texAll) { std::printf("  cannot allocate the single-card reference (%llu MB)\n", static_cast<unsigned long long>(g_texAllBytes >> 20)); return false; }
    }
    if (!fillTexData(g_n[0], 0, g_n[0].tex, g_n[0].texBytes, n0, sc.regionWords, 2)) return false;
    if (!fillTexData(g_n[1], 1, g_n[1].tex, g_n[1].texBytes, n1, sc.regionWords, 2)) return false;
    if (withReference && !fillTexData(g_n[0], 0, g_texAll, g_texAllBytes, sc.objects, sc.regionWords, 1)) return false;
    return true;
}
} // namespace

// Creates the device, queues, pipelines and buffers. Returns 0 = ok, 1 = error, 2 = no linked adapter (skip).
int initEngine() {
    std::printf("[DX12 split render by object ownership over linked nodes] %ux%u\n", kW, kH);
    IDXGIFactory4* fac = nullptr;
    HR(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&fac)));
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        ID3D12Device* t = nullptr;
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&t)))) {
            if (t->GetNodeCount() >= 2) { g_dev = t; g_adapter = a; g_fac = fac; break; }
            t->Release();
        }
        a->Release();
    }
    if (!g_dev) { std::printf("No linked adapter with 2 nodes. Enable CrossFire in the AMD driver, reboot and run again. (SKIP)\n"); return 2; }
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    for (UINT n = 0; n < 2; ++n) {
        Node& N = g_n[n];
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.NodeMask = 1u << n;
        HR(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&N.q)));
        HR(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&N.fence.f)));
        if (!makePso(kRender, 1u << n, 0, N.render) || !makePso(kFill, 1u << n, 0, N.fill)) { std::printf("pipeline creation failed (node %u)\n", n); return 1; }
        for (int s = 0; s < kRing * 2; ++s) {
            HR(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&N.al[s])));
            HR(g_dev->CreateCommandList(1u << n, D3D12_COMMAND_LIST_TYPE_DIRECT, N.al[s], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&N.cl[s])));
            N.cl[s]->Close();
        }
        if (n == 1) {
            D3D12_COMMAND_QUEUE_DESC cq{};
            cq.Type = D3D12_COMMAND_LIST_TYPE_COPY;
            cq.NodeMask = 2;
            HR(g_dev->CreateCommandQueue(&cq, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&N.qCopy)));
            HR(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&N.fCopy.f)));
            for (int s = 0; s < kRing; ++s) {
                HR(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&N.alCopy[s])));
                HR(g_dev->CreateCommandList(2, D3D12_COMMAND_LIST_TYPE_COPY, N.alCopy[s], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&N.clCopy[s])));
                N.clCopy[s]->Close();
            }
        }
        for (int s = 0; s < kRing; ++s) {
            N.out[s] = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1u << n, 1u << n, kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                               n == 1 ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (!N.out[s]) { std::printf("output buffer failed\n"); return 1; }
        }
    }
    if (!makePso(kMerge, 1, 1, g_merge)) { std::printf("merge pipeline failed\n"); return 1; }
    for (int s = 0; s < kRing; ++s) {
        g_remote[s] = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1, 3, kOutBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        g_outRef[s] = makeBuf(D3D12_HEAP_TYPE_DEFAULT, 1, 1, kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!g_remote[s] || !g_outRef[s]) { std::printf("remote/reference buffer failed\n"); return 1; }
    }
    g_readback = makeBuf(D3D12_HEAP_TYPE_READBACK, 1, 1, kOutBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!g_readback) return 1;
    return 0;
}

int main(int argc, char** argv) {
    const bool bigSingle = (argc > 1 && std::strcmp(argv[1], "--big-single") == 0);
    {
        const int r = initEngine();
        if (r == 2) return 0;
        if (r != 0) return r;
    }
    int exitCode = 0;

    // ---- V: picture equals the single-card reference --------------------------------------------------------
    {
        Scene sc{128, 65536};   // 128 objects, 256 KB of texture data each
        std::printf("[V] correctness: %u objects, %.0f MB of texture data in total\n", sc.objects, sc.objects * sc.regionWords * 4.0 / 1048576.0);
        if (!setupTextures(sc, true)) return 1;
        uint64_t diff = 0;
        for (UINT f : {1u, 2u, 5u}) {
            Pending p;
            if (!submit(f, false, sc, p)) return 1;
            waitFor(p.f);
            std::vector<uint32_t> ref, got;
            if (!readOut(g_outRef[f % kRing], ref)) return 1;
            if (!submit(f, true, sc, p)) return 1;
            waitFor(p.f);
            if (!readOut(g_n[0].out[f % kRing], got)) return 1;
            for (size_t i = 0; i < ref.size(); ++i) if (ref[i] != got[i]) diff++;
        }
        std::printf("    texture memory: node 0 %llu MB + node 1 %llu MB vs one card %llu MB\n", static_cast<unsigned long long>(g_n[0].texBytes >> 20),
                    static_cast<unsigned long long>(g_n[1].texBytes >> 20), static_cast<unsigned long long>(g_texAllBytes >> 20));
        std::printf("    merged picture vs single card: %llu differing pixels (of %u x3 frames)\n", static_cast<unsigned long long>(diff), kW * kH);
        if (diff != 0) { std::printf("    FAIL: the merged picture differs\n"); exitCode = 2; }
    }

    // ---- T: speed against one card, a frame that costs about 25 ms on one card -------------------------------
    {
        Scene sc{256, 16384};
        for (int pass = 0; pass < 3; ++pass) {
            if (!setupTextures(sc, true)) return 1;
            Pending p;
            submit(0, false, sc, p); waitFor(p.f);
            auto t = Clock::now();
            submit(1, false, sc, p); waitFor(p.f);
            double ms = msSince(t);
            sc.objects = static_cast<UINT>(std::clamp(sc.objects * (25.0 / std::max(ms, 0.05)), 32.0, 30000.0)) & ~1u;
            if (pass == 2) std::printf("[T] speed: %u objects, single-card frame %.1f ms\n", sc.objects, ms);
        }
        if (!setupTextures(sc, true)) return 1;
        double single = 0, splitFps = 0;
        if (!runPhase(false, sc, 90, 8, single) || !runPhase(true, sc, 90, 8, splitFps)) { std::printf("    speed phase failed\n"); return 1; }
        std::printf("    one card: %.1f FPS | split over two nodes: %.1f FPS | gain %+.1f%% (goal >= +70%%)\n", single, splitFps, (splitFps / single - 1.0) * 100.0);
    }

    // ---- B: more texture data than one card holds -------------------------------------------------------------
    {
        Scene sc{600, 1u << 20};   // 600 objects x 4 MB = 2400 MB, 1200 MB per node
        std::printf("[B] memory: %u objects, %.0f MB of texture data in total (one card has 2048 MB)\n", sc.objects, sc.objects * 4.0);
        if (!setupTextures(sc, bigSingle)) { std::printf("    cannot allocate\n"); return exitCode ? exitCode : 3; }
        std::printf("    resident: node 0 %llu MB, node 1 %llu MB (each fits its own card)\n", static_cast<unsigned long long>(g_n[0].texBytes >> 20),
                    static_cast<unsigned long long>(g_n[1].texBytes >> 20));
        double splitFps = 0;
        if (!runPhase(true, sc, 40, 6, splitFps)) { std::printf("    big split phase failed\n"); return 1; }
        std::printf("    split over two nodes: %.1f FPS (%.1f ms/frame)\n", splitFps, 1000.0 / splitFps);
        if (bigSingle) {
            double single = 0;
            if (runPhase(false, sc, 20, 4, single)) std::printf("    one card with spilling: %.1f FPS (%.1f ms/frame)\n", single, 1000.0 / single);
        } else {
            std::printf("    (one-card run skipped: 2400 MB do not fit one card; use --big-single to run it anyway)\n");
        }
    }
    std::printf("DONE\n");
    return exitCode;
}
