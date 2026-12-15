// CrossFire Reborn: scene stage M2: the M3 scene (PBR, cascaded shadows, Forward+ with 512 lights) rendered by TWO linked
// nodes of a CrossFire adapter, split BY MATERIAL.
//
//   * every material (and therefore its textures) is owned by exactly one node; each node keeps ONLY its own textures
//     (plus the small alpha-mask base textures that the shadow pass of both nodes needs) and shades only its own objects;
//   * geometry (vertex/index buffers) is replicated on both nodes, so both can render the cascaded shadow maps of the WHOLE
//     scene locally (shadow maps are never transferred);
//   * each node runs: shadow cascades -> depth pre-pass of the WHOLE scene (cheap, ~0.2 ms; so fragments hidden behind the other
//     node's objects are rejected by early-Z and never shaded) -> light culling -> PBR main pass of ITS OWN objects only;
//   * node 1 packs its colour image (4 bytes per pixel, alpha = 1 where it shaded) and pushes it through its own COPY queue
//     into node 0's memory; node 0 waits for that copy and merges by coverage (every pixel has exactly one owner), then presents;
//   * the split is chosen from a calibration: the measured GPU time of the main pass of every material (timestamps around each
//     material's draws, 3 test views), balanced greedily between the two nodes (--share0 = node 0's share of that time).
// `--single` renders the same scene with everything on node 0 (the one-card reference). The picture of the two-card mode is
// compared with it in the test run.
//
//   CrossFireDx12SceneM2.exe [--scene path\Sponza.gltf] [--size 1920x1080] [--lights N] [--shadow R] [--share0 F]
//                            [--single] [--shot out.png]
//   Controls: hold right mouse button + move = look, W A S D = move, Space / C = up / down, Shift = fast, Esc = quit.
//   --shot: for each of 3 fixed camera views renders 30 warm-up + 240 timed frames without a frame limit, prints FPS and the
//           GPU milliseconds of every stage on every node, saves out_1.png .. out_3.png and exits.
#include "scene_common.h"

namespace {

constexpr UINT kFrames = 3;
constexpr UINT kMaxTex = 128;
constexpr UINT kCasc = 4;
constexpr UINT kTileStride = 256;
constexpr UINT kSlotShadow = 128, kSlotLights = 129, kSlotTilesSrv = 130, kSlotDepth = 131, kSlotLightsC = 132, kSlotTilesUav = 133,
               kSlotColor = 134, kSlotRemote = 140 /* +s */, kSlotPacked = 143 /* +s */, kSlotFinal = 146, kHeapSlots = 160;
constexpr UINT kQ = 8;
constexpr UINT kGQ = 32;   // per-frame timestamps of the material groups of one node (up to 31 materials)

IDXGIFactory4* g_fac = nullptr;
IDXGIAdapter1* g_adapter = nullptr;
ID3D12Device* g_dev = nullptr;
HANDLE g_ev = nullptr;
UINT g_nodeCount = 1;
UINT g_w = 1920, g_h = 1080;

void waitF(ID3D12Fence* f, UINT64 v) {
    if (f && f->GetCompletedValue() < v) {
        f->SetEventOnCompletion(v, g_ev);
        WaitForSingleObject(g_ev, 120000);
    }
}

D3D12_RESOURCE_BARRIER trans(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}

ID3D12Resource* makeBufferM(D3D12_HEAP_TYPE type, UINT create, UINT visible, UINT64 size, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type; hp.CreationNodeMask = create; hp.VisibleNodeMask = visible;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) return nullptr;
    return r;
}

// upload / readback heaps for node 1: try the node masks that the driver accepts
ID3D12Resource* makeSysBuffer(D3D12_HEAP_TYPE type, UINT mask, UINT64 size, D3D12_RESOURCE_STATES st) {
    if (ID3D12Resource* r = makeBufferM(type, mask, mask, size, st)) return r;
    if (ID3D12Resource* r = makeBufferM(type, 0, 0, size, st)) return r;
    return makeBufferM(type, mask, 3, size, st);
}

// ------------------------------------------------------------------------------------------------ shaders
const char* kShader = R"(
cbuffer C0 : register(b0) {
    row_major float4x4 VP;
    float4 cam;
    float4 baseColor;
    float4 mrCutNs;
    uint4  texIdx;
};
cbuffer C1 : register(b1) {
    float4 sunDir; float4 sunColor; float4 skyColor; float4 groundColor;
    float4 params;       // x exposure, y light count, z shadow map size (0 = off), w tiles in X
    float4 camFwd;
    float4 splits;
    float4 cascTexel;
    row_major float4x4 cascVP[4];
};
Texture2D g_tex[128] : register(t0);
Texture2DArray<float> g_shadow : register(t128);
StructuredBuffer<float4> g_lights : register(t129);
StructuredBuffer<uint> g_tiles : register(t130);
SamplerState g_smp : register(s0);
SamplerComparisonState g_cmp : register(s1);

struct VSIn  { float3 p : POSITION; float3 n : NORMAL; float2 uv : TEXCOORD0; float4 t : TANGENT; };
struct VSOut { float4 pos : SV_POSITION; float3 wp : TEXCOORD1; float3 n : NORMAL; float2 uv : TEXCOORD0; float4 t : TANGENT; };
struct VSDOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VSOut VSMain(VSIn i) {
    VSOut o;
    o.pos = mul(float4(i.p, 1.0), VP);
    o.wp = i.p; o.n = i.n; o.uv = i.uv; o.t = i.t;
    return o;
}
VSDOut VSDepth(VSIn i) {
    VSDOut o;
    o.pos = mul(float4(i.p, 1.0), VP);
    o.uv = i.uv;
    return o;
}
void PSDepth(VSDOut i) {
    float a = baseColor.a;
    if (texIdx.x != 0xFFFFFFFFu) a *= g_tex[texIdx.x].Sample(g_smp, i.uv).a;
    if (a < mrCutNs.z) discard;
}

static const float PI = 3.14159265;

float3 brdf(float3 N, float3 V, float3 L, float3 diffuseColor, float3 F0, float rough, float3 radiance) {
    float NoL = saturate(dot(N, L));
    if (NoL <= 0.0) return 0;
    float3 H = normalize(V + L);
    float NoV = saturate(dot(N, V)) + 1e-4;
    float NoH = saturate(dot(N, H));
    float VoH = saturate(dot(V, H));
    float a = max(rough * rough, 0.002);
    float a2 = a * a;
    float dd = NoH * NoH * (a2 - 1.0) + 1.0;
    float D = a2 / (PI * dd * dd);
    float k = (rough + 1.0) * (rough + 1.0) / 8.0;
    float G = (NoL / (NoL * (1.0 - k) + k)) * (NoV / (NoV * (1.0 - k) + k));
    float3 F = F0 + (1.0 - F0) * pow(1.0 - VoH, 5.0);
    float3 spec = D * G * F / (4.0 * NoV * NoL + 1e-4);
    float3 diff = (1.0 - F) * diffuseColor / PI;
    return (diff + spec) * radiance * NoL;
}

float3 aces(float3 x) { return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14)); }

float shadowTerm(float3 wp, float3 Ng, float dist) {
    if (params.z <= 0.0 || dist > splits.w) return 1.0;
    uint c = 0;
    if (dist > splits.x) c = 1;
    if (dist > splits.y) c = 2;
    if (dist > splits.z) c = 3;
    float texel = cascTexel[c];
    float NoL = saturate(dot(Ng, normalize(sunDir.xyz)));
    float3 p = wp + Ng * (texel * (1.0 + 2.0 * (1.0 - NoL)));
    float4 sp = mul(float4(p, 1.0), cascVP[c]);
    float2 uv = sp.xy * float2(0.5, -0.5) + 0.5;
    float z = sp.z - 0.0004;
    float inv = 1.0 / params.z;
    float s = 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy) {
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
            s += g_shadow.SampleCmpLevelZero(g_cmp, float3(uv + float2(dx, dy) * inv, c), z);
        }
    }
    return s / 9.0;
}

float3 pointLight(float3 N, float3 V, float3 wp, float3 diffuseColor, float3 F0, float rough, uint li) {
    float4 Lp = g_lights[li * 2];
    float4 Lc = g_lights[li * 2 + 1];
    float3 d = Lp.xyz - wp;
    float d2 = dot(d, d);
    float r = Lp.w;
    float x = saturate(1.0 - (d2 * d2) / (r * r * r * r));
    float att = x * x / (d2 + 1.0);
    if (att <= 0.0) return 0;
    return brdf(N, V, d * rsqrt(d2), diffuseColor, F0, rough, Lc.rgb * att);
}

float4 PSMain(VSOut i, bool front : SV_IsFrontFace) : SV_Target {
    float4 bc = baseColor;
    if (texIdx.x != 0xFFFFFFFFu) bc *= g_tex[texIdx.x].Sample(g_smp, i.uv);
    if (bc.a < mrCutNs.z) discard;

    float metallic = mrCutNs.x, rough = mrCutNs.y;
    if (texIdx.y != 0xFFFFFFFFu) {
        float4 mr = g_tex[texIdx.y].Sample(g_smp, i.uv);
        rough *= mr.g;
        metallic *= mr.b;
    }
    float ao = 1.0;
    if (texIdx.w != 0xFFFFFFFFu) ao = g_tex[texIdx.w].Sample(g_smp, i.uv).r;

    float3 Ng = normalize(i.n);
    if (!front) Ng = -Ng;
    float3 N = Ng;
    if (texIdx.z != 0xFFFFFFFFu && i.t.w != 0.0) {
        float3 T = normalize(i.t.xyz - N * dot(i.t.xyz, N));
        float3 B = cross(N, T) * i.t.w;
        float3 tn = g_tex[texIdx.z].Sample(g_smp, i.uv).xyz * 2.0 - 1.0;
        tn.xy *= mrCutNs.w;
        N = normalize(T * tn.x + B * tn.y + N * tn.z);
    }

    float3 V = normalize(cam.xyz - i.wp);
    float3 F0 = lerp(float3(0.04, 0.04, 0.04), bc.rgb, metallic);
    float3 diffuseColor = bc.rgb * (1.0 - metallic);

    float dist = dot(i.wp - cam.xyz, camFwd.xyz);
    float sh = shadowTerm(i.wp, Ng, dist);
    float3 Lo = brdf(N, V, normalize(sunDir.xyz), diffuseColor, F0, rough, sunColor.rgb) * sh;

    uint2 tp = uint2(i.pos.xy) / 16;
    uint tbase = (tp.y * (uint)params.w + tp.x) * 256;
    uint cnt = g_tiles[tbase];
    for (uint k = 0; k < cnt; ++k) Lo += pointLight(N, V, i.wp, diffuseColor, F0, rough, g_tiles[tbase + 1 + k]);

    float3 hemi = lerp(groundColor.rgb, skyColor.rgb, N.y * 0.5 + 0.5);
    float3 ambient = hemi * (diffuseColor + F0 * (1.0 - rough) * 0.25) * ao;
    float3 col = aces((Lo + ambient) * params.x);
    return float4(pow(col, 1.0 / 2.2), 1.0);
}
)";

const char* kCull = R"(
cbuffer C : register(b0) {
    row_major float4x4 View;
    float2 projScale;
    float2 depthAB;
    uint2 screen; uint tilesX; uint nLights;
};
Texture2D<float> g_depth : register(t0);
StructuredBuffer<float4> g_lights : register(t1);
RWStructuredBuffer<uint> g_tiles : register(u0);
groupshared uint sMin, sMax, sCount;
groupshared uint sList[255];

float3 corner(float x, float y) { return float3(x / projScale.x, y / projScale.y, -1.0); }

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) { sMin = 0xFFFFFFFFu; sMax = 0; sCount = 0; }
    GroupMemoryBarrierWithGroupSync();
    uint2 px = gid.xy * 16 + tid.xy;
    float d = (px.x < screen.x && px.y < screen.y) ? g_depth[px] : 1.0;
    if (d < 1.0) {
        float dist = depthAB.y / (d + depthAB.x);
        uint u = asuint(dist);
        InterlockedMin(sMin, u);
        InterlockedMax(sMax, u);
    }
    GroupMemoryBarrierWithGroupSync();

    float minD = asfloat(sMin), maxD = asfloat(sMax);
    bool empty = (sMax == 0);
    float2 t0 = float2(gid.xy * 16), t1 = t0 + 16.0;
    float x0 = 2.0 * t0.x / screen.x - 1.0, x1 = 2.0 * t1.x / screen.x - 1.0;
    float y1 = 1.0 - 2.0 * t0.y / screen.y, y0 = 1.0 - 2.0 * t1.y / screen.y;
    float3 r00 = corner(x0, y0), r10 = corner(x1, y0), r01 = corner(x0, y1), r11 = corner(x1, y1);
    float3 rc = corner(0.5 * (x0 + x1), 0.5 * (y0 + y1));
    float3 n[4];
    n[0] = normalize(cross(r00, r01));
    n[1] = normalize(cross(r11, r10));
    n[2] = normalize(cross(r10, r00));
    n[3] = normalize(cross(r01, r11));
    [unroll] for (int k = 0; k < 4; ++k) { if (dot(n[k], rc) < 0.0) n[k] = -n[k]; }

    if (!empty) {
        for (uint i = gi; i < nLights; i += 256) {
            float4 L = g_lights[2 * i];
            float3 c = mul(float4(L.xyz, 1.0), View).xyz;
            float r = L.w;
            float dist = -c.z;
            bool inside = (dist + r >= minD) && (dist - r <= maxD);
            [unroll] for (int p = 0; p < 4; ++p) { inside = inside && (dot(n[p], c) >= -r); }
            if (inside) {
                uint slot;
                InterlockedAdd(sCount, 1, slot);
                if (slot < 255) sList[slot] = i;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    uint cnt = empty ? 0 : min(sCount, 255u);
    uint tbase = (gid.y * tilesX + gid.x) * 256;
    if (gi == 0) g_tiles[tbase] = cnt;
    for (uint q = gi; q < cnt; q += 256) g_tiles[tbase + 1 + q] = sList[q];
}
)";

// node 1: pack its colour image (RGBA8, alpha = 1 where this node shaded a pixel) into a linear buffer, 4 bytes per pixel
const char* kPack = R"(
cbuffer C : register(b0) { uint W; uint H; uint p0; uint p1; };
Texture2D<float4> g_color : register(t0);
RWByteAddressBuffer g_out : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    float4 c = g_color[id.xy];
    uint r = (uint)(saturate(c.r) * 255.0 + 0.5), g = (uint)(saturate(c.g) * 255.0 + 0.5), b = (uint)(saturate(c.b) * 255.0 + 0.5), a = (uint)(saturate(c.a) * 255.0 + 0.5);
    g_out.Store((id.y * W + id.x) * 4, r | (g << 8) | (b << 16) | (a << 24));
}
)";

// node 0: merge by coverage. Both nodes ran the depth pre-pass of the WHOLE scene, so every pixel is shaded by exactly the
// node that owns the nearest surface (alpha = 1 there); the other node left it at the clear value (alpha = 0).
const char* kMerge = R"(
cbuffer C : register(b0) { uint W; uint H; uint p0; uint p1; };
Texture2D<float4> g_color : register(t0);
ByteAddressBuffer g_remote : register(t1);
RWTexture2D<float4> g_final : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    float4 c = g_color[id.xy];
    uint r = g_remote.Load((id.y * W + id.x) * 4);
    if (c.a < 0.5 && ((r >> 24) & 255u) > 127u) c = float4((r & 255u) / 255.0, ((r >> 8) & 255u) / 255.0, ((r >> 16) & 255u) / 255.0, 1.0);
    c.a = 1.0;
    g_final[id.xy] = c;
}
)";

struct Pipes {
    ID3D12RootSignature *rs = nullptr, *csRs = nullptr, *packRs = nullptr, *mergeRs = nullptr;
    ID3D12PipelineState* main[2] = {};
    ID3D12PipelineState* depth[2][2] = {};
    ID3D12PipelineState* depthEq[2][2] = {};
    ID3D12PipelineState *cull = nullptr, *pack = nullptr, *merge = nullptr;
};

struct Blobs { ID3DBlob *vsMain = nullptr, *psMain = nullptr, *vsDepth = nullptr, *psDepth = nullptr, *cull = nullptr, *pack = nullptr, *merge = nullptr; };
Blobs g_blobs;

bool compileShaders() {
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<CompileFn>(comp ? GetProcAddress(comp, "D3DCompile") : nullptr);
    if (!compile) { std::printf("d3dcompiler_47.dll not found\n"); return false; }
    auto build = [&](const char* src, const char* entry, const char* target, ID3DBlob** out) -> bool {
        ID3DBlob* err = nullptr;
        if (FAILED(compile(src, std::strlen(src), "scene.hlsl", nullptr, nullptr, entry, target, 1u << 15, 0, out, &err))) {
            std::printf("%s compile: %s\n", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
            return false;
        }
        return true;
    };
    return build(kShader, "VSMain", "vs_5_1", &g_blobs.vsMain) && build(kShader, "PSMain", "ps_5_1", &g_blobs.psMain) && build(kShader, "VSDepth", "vs_5_1", &g_blobs.vsDepth) &&
           build(kShader, "PSDepth", "ps_5_1", &g_blobs.psDepth) && build(kCull, "main", "cs_5_0", &g_blobs.cull) && build(kPack, "main", "cs_5_0", &g_blobs.pack) &&
           build(kMerge, "main", "cs_5_0", &g_blobs.merge);
}

// compute root signature: 32-bit constants + one single-descriptor table per entry (type, base register)
bool makeTableRs(UINT nodeMask, UINT nConst, const std::vector<std::pair<D3D12_DESCRIPTOR_RANGE_TYPE, UINT>>& items, ID3D12RootSignature** out) {
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges(items.size());
    std::vector<D3D12_ROOT_PARAMETER> params(1 + items.size());
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = nConst;
    for (size_t i = 0; i < items.size(); ++i) {
        ranges[i].RangeType = items[i].first;
        ranges[i].NumDescriptors = 1;
        ranges[i].BaseShaderRegister = items[i].second;
        ranges[i].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[1 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
    }
    D3D12_ROOT_SIGNATURE_DESC d{};
    d.NumParameters = static_cast<UINT>(params.size());
    d.pParameters = params.data();
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) { std::printf("root signature: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); return false; }
    CK(g_dev->CreateRootSignature(nodeMask, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(out)));
    return true;
}

bool createPipes(UINT nodeMask, Pipes& P) {
    // graphics root signature: constants, descriptor table (textures + shadow/lights/tiles), per-frame constant buffer
    D3D12_DESCRIPTOR_RANGE range[2]{};
    range[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range[0].NumDescriptors = kMaxTex;
    range[0].BaseShaderRegister = 0;
    range[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    range[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range[1].NumDescriptors = 3;
    range[1].BaseShaderRegister = 128;
    range[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER rp[3]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.ShaderRegister = 0;
    rp[0].Constants.Num32BitValues = 32;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 2;
    rp[1].DescriptorTable.pDescriptorRanges = range;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[2].Descriptor.ShaderRegister = 1;
    rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss[2]{};
    ss[0].Filter = D3D12_FILTER_ANISOTROPIC;
    ss[0].AddressU = ss[0].AddressV = ss[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss[0].MaxAnisotropy = 8;
    ss[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss[0].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    ss[0].MaxLOD = D3D12_FLOAT32_MAX;
    ss[0].ShaderRegister = 0;
    ss[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    ss[1] = ss[0];
    ss[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    ss[1].AddressU = ss[1].AddressV = ss[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss[1].MaxAnisotropy = 1;
    ss[1].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    ss[1].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
    ss[1].ShaderRegister = 1;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 3;
    rsd.pParameters = rp;
    rsd.NumStaticSamplers = 2;
    rsd.pStaticSamplers = ss;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *blob = nullptr, *rerr = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr))) { std::printf("root signature: %s\n", rerr ? static_cast<const char*>(rerr->GetBufferPointer()) : "?"); return false; }
    CK(g_dev->CreateRootSignature(nodeMask, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&P.rs)));

    D3D12_INPUT_ELEMENT_DESC il[4]{};
    il[0] = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[1] = {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[2] = {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[3] = {"TANGENT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};

    // mode 0: colour pass (LESS_EQUAL after the pre-pass), 1: depth only (LESS), 2: depth only, EQUAL, no depth write (calibration)
    auto gfx = [&](ID3DBlob* vs, ID3DBlob* ps, bool twoSided, int mode, ID3D12PipelineState** out) -> bool {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = P.rs;
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        if (ps) pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xFFFFFFFFu;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = twoSided ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
        pd.RasterizerState.FrontCounterClockwise = TRUE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = mode == 2 ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = mode == 0 ? D3D12_COMPARISON_FUNC_LESS_EQUAL : (mode == 1 ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_EQUAL);
        pd.InputLayout = {il, 4};
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = mode == 0 ? 1 : 0;
        if (mode == 0) pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pd.SampleDesc.Count = 1;
        pd.NodeMask = nodeMask;
        CK(g_dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(out)));
        return true;
    };
    for (int ds = 0; ds < 2; ++ds) {
        if (!gfx(g_blobs.vsMain, g_blobs.psMain, ds != 0, 0, &P.main[ds])) return false;
        if (!gfx(g_blobs.vsDepth, nullptr, ds != 0, 1, &P.depth[ds][0])) return false;
        if (!gfx(g_blobs.vsDepth, g_blobs.psDepth, ds != 0, 1, &P.depth[ds][1])) return false;
        if (!gfx(g_blobs.vsDepth, nullptr, ds != 0, 2, &P.depthEq[ds][0])) return false;
        if (!gfx(g_blobs.vsDepth, g_blobs.psDepth, ds != 0, 2, &P.depthEq[ds][1])) return false;
    }

    // compute: light culling (constants + table [t0 depth, t1 lights, u0 tiles]), pack (node 1), merge (node 0)
    D3D12_DESCRIPTOR_RANGE cr[2]{};
    cr[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    cr[0].NumDescriptors = 2;
    cr[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    cr[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    cr[1].NumDescriptors = 1;
    cr[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER cp[2]{};
    cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cp[0].Constants.Num32BitValues = 24;
    cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    cp[1].DescriptorTable.NumDescriptorRanges = 2;
    cp[1].DescriptorTable.pDescriptorRanges = cr;
    D3D12_ROOT_SIGNATURE_DESC csd{};
    csd.NumParameters = 2;
    csd.pParameters = cp;
    if (FAILED(D3D12SerializeRootSignature(&csd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr))) { std::printf("compute root signature: %s\n", rerr ? static_cast<const char*>(rerr->GetBufferPointer()) : "?"); return false; }
    CK(g_dev->CreateRootSignature(nodeMask, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&P.csRs)));
    auto cpso = [&](ID3D12RootSignature* rs, ID3DBlob* cs, ID3D12PipelineState** out) -> bool {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs;
        cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        cd.NodeMask = nodeMask;
        CK(g_dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(out)));
        return true;
    };
    if (!cpso(P.csRs, g_blobs.cull, &P.cull)) return false;
    if (!makeTableRs(nodeMask, 4, {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0}}, &P.packRs)) return false;
    if (!cpso(P.packRs, g_blobs.pack, &P.pack)) return false;
    if (!makeTableRs(nodeMask, 4, {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0}}, &P.mergeRs)) return false;
    if (!cpso(P.mergeRs, g_blobs.merge, &P.merge)) return false;
    return true;
}

// ------------------------------------------------------------------------------------------------ node
struct Node {
    UINT idx = 0, mask = 1;
    ID3D12CommandQueue* q = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fv = 0;
    ID3D12CommandQueue* qCopy = nullptr;   // node 1 only
    ID3D12Fence* fCopy = nullptr;
    UINT64 cv = 0;
    ID3D12CommandAllocator *al[kFrames] = {}, *al2[kFrames] = {}, *alC[kFrames] = {}, *alU = nullptr;
    ID3D12GraphicsCommandList *cl[kFrames] = {}, *cl2[kFrames] = {}, *clC[kFrames] = {}, *clU = nullptr;
    ID3D12DescriptorHeap *rtvHeap = nullptr, *dsvHeap = nullptr, *srvHeap = nullptr;
    UINT rtvInc = 0, dsvInc = 0, srvInc = 0;
    Pipes p;
    ID3D12Resource *vb = nullptr, *ib = nullptr, *depth = nullptr, *color = nullptr, *shadow = nullptr, *tiles = nullptr, *lightBuf = nullptr, *cbBuf = nullptr, *qbuf = nullptr;
    ID3D12Resource *packed[kFrames] = {}, *remote[kFrames] = {}, *finalTex = nullptr;
    ID3D12QueryHeap* qh = nullptr;
    unsigned char* cbMap = nullptr;
    UINT64 tsFreq = 1;
    D3D12_VERTEX_BUFFER_VIEW vbv{};
    D3D12_INDEX_BUFFER_VIEW ibv{};
    ID3D12QueryHeap* gq = nullptr;           // run-time timestamps, one per material group of the frame (dynamic balancing)
    ID3D12Resource* gqbuf = nullptr;
    std::vector<UINT> slotMats[kFrames];     // material of every group of the frame that used this slot
    bool slotValid[kFrames] = {};
    std::vector<ID3D12Resource*> tex;
    std::vector<char> have;
    UINT64 texBytes = 0;
    std::vector<DrawItem> own, all;
    ID3D12QueryHeap* mqh = nullptr;          // calibration only: one timestamp per material group
    ID3D12Resource* mqbuf = nullptr;
    std::vector<DrawItem> calibDraws;
    UINT64 fenceDone[kFrames] = {};

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu(UINT slot) const { D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(slot) * srvInc; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu(UINT slot) const { D3D12_GPU_DESCRIPTOR_HANDLE h = srvHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += static_cast<UINT64>(slot) * srvInc; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE dsvCpu(UINT slot) const { D3D12_CPU_DESCRIPTOR_HANDLE h = dsvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(slot) * dsvInc; return h; }
    void flush() { q->Signal(fence, ++fv); waitF(fence, fv); }
};

bool uploadTexture(Node& n, const ImgData& d, bool srgb, ID3D12Resource*& out, UINT64& bytes) {
    const UINT cnt = static_cast<UINT>(d.mips.size());
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = n.mask; hp.VisibleNodeMask = n.mask;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = static_cast<UINT64>(d.w); td.Height = static_cast<UINT>(d.h); td.DepthOrArraySize = 1; td.MipLevels = static_cast<UINT16>(cnt);
    td.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    CK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&out)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16]{};
    UINT rows[16]{};
    UINT64 rowSize[16]{}, total = 0;
    g_dev->GetCopyableFootprints(&td, 0, cnt, 0, fp, rows, rowSize, &total);
    ID3D12Resource* up = makeSysBuffer(D3D12_HEAP_TYPE_UPLOAD, n.mask, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!up) { std::printf("upload buffer failed (%llu bytes, node %u)\n", static_cast<unsigned long long>(total), n.idx); return false; }
    unsigned char* p = nullptr;
    D3D12_RANGE none{0, 0};
    CK(up->Map(0, &none, reinterpret_cast<void**>(&p)));
    for (UINT m = 0; m < cnt; ++m)
        for (UINT r = 0; r < rows[m]; ++r)
            std::memcpy(p + fp[m].Offset + static_cast<size_t>(r) * fp[m].Footprint.RowPitch, &d.mips[m][static_cast<size_t>(r) * d.mw[m] * 4], static_cast<size_t>(d.mw[m]) * 4);
    up->Unmap(0, nullptr);
    CK(n.alU->Reset());
    CK(n.clU->Reset(n.alU, nullptr));
    for (UINT m = 0; m < cnt; ++m) {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = out; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = m;
        src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp[m];
        n.clU->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    const D3D12_RESOURCE_BARRIER b = trans(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    n.clU->ResourceBarrier(1, &b);
    CK(n.clU->Close());
    ID3D12CommandList* lists[] = {n.clU};
    n.q->ExecuteCommandLists(1, lists);
    n.flush();
    up->Release();
    UINT64 sum = 0;
    for (UINT m = 0; m < cnt; ++m) sum += static_cast<UINT64>(d.mw[m]) * d.mh[m] * 4;
    bytes = sum;
    return true;
}

// uploads the images of `set` that this node does not hold yet and writes their descriptors
std::function<void(size_t)> g_gen;       // creates a stress image on demand (just before its upload)
std::vector<char> g_isStress;            // per image index: generated stress image (freed from host memory right after upload)

bool ensureTextures(Node& n, const std::vector<char>& set, std::vector<ImgData>& imgs, const SceneData& sc) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    for (size_t i = 0; i < set.size(); ++i) {
        if (!set[i] || n.have[i]) continue;
        UINT64 bytes = 0;
        if ((!imgs[i].ok || imgs[i].mips.empty()) && g_gen) g_gen(i);   // stress images are freed after an upload: make again for the second node
        if (!uploadTexture(n, imgs[i], sc.imgSrgb[i] != 0, n.tex[i], bytes)) return false;
        n.texBytes += bytes;
        n.have[i] = 1;
        sv.Format = sc.imgSrgb[i] ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.Texture2D.MipLevels = static_cast<UINT>(imgs[i].mw.size());
        g_dev->CreateShaderResourceView(n.tex[i], &sv, n.srvCpu(static_cast<UINT>(i)));
        if (i < g_isStress.size() && g_isStress[i]) { imgs[i].mips.clear(); imgs[i].mips.shrink_to_fit(); }
    }
    return true;
}

bool createNode(Node& n, UINT idx, const SceneData& sc, UINT lightCount, const std::vector<float>& lightData, UINT shadowRes) {
    n.idx = idx; n.mask = 1u << idx;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; qd.NodeMask = n.mask;
    CK(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&n.q)));
    CK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&n.fence)));
    if (idx == 1) {
        D3D12_COMMAND_QUEUE_DESC cq{};
        cq.Type = D3D12_COMMAND_LIST_TYPE_COPY; cq.NodeMask = n.mask;
        CK(g_dev->CreateCommandQueue(&cq, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&n.qCopy)));
        CK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&n.fCopy)));
    }
    for (UINT i = 0; i < kFrames; ++i) {
        CK(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&n.al[i])));
        CK(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&n.al2[i])));
        CK(g_dev->CreateCommandList(n.mask, D3D12_COMMAND_LIST_TYPE_DIRECT, n.al[i], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&n.cl[i])));
        CK(g_dev->CreateCommandList(n.mask, D3D12_COMMAND_LIST_TYPE_DIRECT, n.al2[i], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&n.cl2[i])));
        n.cl[i]->Close(); n.cl2[i]->Close();
        if (idx == 1) {
            CK(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&n.alC[i])));
            CK(g_dev->CreateCommandList(n.mask, D3D12_COMMAND_LIST_TYPE_COPY, n.alC[i], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&n.clC[i])));
            n.clC[i]->Close();
        }
    }
    CK(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&n.alU)));
    CK(g_dev->CreateCommandList(n.mask, D3D12_COMMAND_LIST_TYPE_DIRECT, n.alU, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&n.clU)));
    n.clU->Close();
    n.q->GetTimestampFrequency(&n.tsFreq);

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NodeMask = n.mask;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    CK(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&n.rtvHeap)));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1 + kCasc;
    CK(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&n.dsvHeap)));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kHeapSlots; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CK(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&n.srvHeap)));
    n.rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    n.dsvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    n.srvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (!createPipes(n.mask, n.p)) return false;

    // render targets, depth, shadow map
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = n.mask; hp.VisibleNodeMask = n.mask;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = g_w; td.Height = g_h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE ccv{};
    ccv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; ccv.Color[0] = 0.45f; ccv.Color[1] = 0.62f; ccv.Color[2] = 0.85f; ccv.Color[3] = 0.0f;
    CK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &ccv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&n.color)));
    g_dev->CreateRenderTargetView(n.color, nullptr, n.rtvHeap->GetCPUDescriptorHandleForHeapStart());
    D3D12_SHADER_RESOURCE_VIEW_DESC csv{};
    csv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; csv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    csv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; csv.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(n.color, &csv, n.srvCpu(kSlotColor));

    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE dcv{};
    dcv.Format = DXGI_FORMAT_D32_FLOAT; dcv.DepthStencil.Depth = 1.0f;
    CK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dcv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&n.depth)));
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g_dev->CreateDepthStencilView(n.depth, &dv, n.dsvCpu(0));
    D3D12_SHADER_RESOURCE_VIEW_DESC dsv2{};
    dsv2.Format = DXGI_FORMAT_R32_FLOAT; dsv2.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    dsv2.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; dsv2.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(n.depth, &dsv2, n.srvCpu(kSlotDepth));

    td.Width = shadowRes; td.Height = shadowRes; td.DepthOrArraySize = kCasc;
    CK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &dcv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&n.shadow)));
    for (UINT c = 0; c < kCasc; ++c) {
        D3D12_DEPTH_STENCIL_VIEW_DESC sdv{};
        sdv.Format = DXGI_FORMAT_D32_FLOAT; sdv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        sdv.Texture2DArray.FirstArraySlice = c; sdv.Texture2DArray.ArraySize = 1;
        g_dev->CreateDepthStencilView(n.shadow, &sdv, n.dsvCpu(1 + c));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC ssv{};
    ssv.Format = DXGI_FORMAT_R32_FLOAT; ssv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    ssv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    ssv.Texture2DArray.MipLevels = 1; ssv.Texture2DArray.ArraySize = kCasc;
    g_dev->CreateShaderResourceView(n.shadow, &ssv, n.srvCpu(kSlotShadow));

    // geometry (replicated on both nodes)
    const UINT64 vbBytes = sc.verts.size() * sizeof(Vertex), ibBytes = sc.idx.size() * sizeof(uint32_t);
    n.vb = makeBufferM(D3D12_HEAP_TYPE_DEFAULT, n.mask, n.mask, vbBytes, D3D12_RESOURCE_STATE_COPY_DEST);
    n.ib = makeBufferM(D3D12_HEAP_TYPE_DEFAULT, n.mask, n.mask, ibBytes, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* up = makeSysBuffer(D3D12_HEAP_TYPE_UPLOAD, n.mask, vbBytes + ibBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!n.vb || !n.ib || !up) { std::printf("geometry buffers failed (node %u)\n", idx); return false; }
    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        CK(up->Map(0, &none, &p));
        std::memcpy(p, sc.verts.data(), vbBytes);
        std::memcpy(static_cast<char*>(p) + vbBytes, sc.idx.data(), ibBytes);
        up->Unmap(0, nullptr);
        CK(n.alU->Reset());
        CK(n.clU->Reset(n.alU, nullptr));
        n.clU->CopyBufferRegion(n.vb, 0, up, 0, vbBytes);
        n.clU->CopyBufferRegion(n.ib, 0, up, vbBytes, ibBytes);
        D3D12_RESOURCE_BARRIER b[2] = {trans(n.vb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER), trans(n.ib, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER)};
        n.clU->ResourceBarrier(2, b);
        CK(n.clU->Close());
        ID3D12CommandList* lists[] = {n.clU};
        n.q->ExecuteCommandLists(1, lists);
        n.flush();
        up->Release();
    }
    n.vbv = {n.vb->GetGPUVirtualAddress(), static_cast<UINT>(vbBytes), sizeof(Vertex)};
    n.ibv = {n.ib->GetGPUVirtualAddress(), static_cast<UINT>(ibBytes), DXGI_FORMAT_R32_UINT};

    // lights, tile lists
    n.lightBuf = makeSysBuffer(D3D12_HEAP_TYPE_UPLOAD, n.mask, static_cast<UINT64>(lightCount) * 32, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!n.lightBuf) { std::printf("light buffer failed (node %u)\n", idx); return false; }
    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        CK(n.lightBuf->Map(0, &none, &p));
        std::memcpy(p, lightData.data(), lightData.size() * sizeof(float));
        n.lightBuf->Unmap(0, nullptr);
        D3D12_SHADER_RESOURCE_VIEW_DESC lv{};
        lv.Format = DXGI_FORMAT_UNKNOWN; lv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        lv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        lv.Buffer.NumElements = lightCount * 2; lv.Buffer.StructureByteStride = 16;
        g_dev->CreateShaderResourceView(n.lightBuf, &lv, n.srvCpu(kSlotLights));
        g_dev->CreateShaderResourceView(n.lightBuf, &lv, n.srvCpu(kSlotLightsC));
    }
    const UINT tilesX = (g_w + 15) / 16, tilesY = (g_h + 15) / 16;
    const UINT64 tileElems = static_cast<UINT64>(tilesX) * tilesY * kTileStride;
    n.tiles = makeBufferM(D3D12_HEAP_TYPE_DEFAULT, n.mask, n.mask, tileElems * 4, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!n.tiles) { std::printf("tile buffer failed (node %u)\n", idx); return false; }
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC tv{};
        tv.Format = DXGI_FORMAT_UNKNOWN; tv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        tv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        tv.Buffer.NumElements = static_cast<UINT>(tileElems); tv.Buffer.StructureByteStride = 4;
        g_dev->CreateShaderResourceView(n.tiles, &tv, n.srvCpu(kSlotTilesSrv));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_UNKNOWN; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = static_cast<UINT>(tileElems); uv.Buffer.StructureByteStride = 4;
        g_dev->CreateUnorderedAccessView(n.tiles, nullptr, &uv, n.srvCpu(kSlotTilesUav));
    }

    // per-frame constants, timestamps
    n.cbBuf = makeSysBuffer(D3D12_HEAP_TYPE_UPLOAD, n.mask, 512 * kFrames, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!n.cbBuf) { std::printf("constant buffer failed (node %u)\n", idx); return false; }
    {
        D3D12_RANGE none{0, 0};
        CK(n.cbBuf->Map(0, &none, reinterpret_cast<void**>(&n.cbMap)));
    }
    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qhd.Count = kQ * kFrames; qhd.NodeMask = n.mask;
    CK(g_dev->CreateQueryHeap(&qhd, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&n.qh)));
    n.qbuf = makeSysBuffer(D3D12_HEAP_TYPE_READBACK, n.mask, kQ * kFrames * 8, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!n.qbuf) { std::printf("query readback buffer failed (node %u)\n", idx); return false; }

    n.tex.assign(sc.imgPath.size(), nullptr);
    n.have.assign(sc.imgPath.size(), 0);
    return true;
}

// node 1: packed colour+depth buffers; node 0: remote buffers (written by node 1) and the final image
bool createExchange(Node& n0, Node& n1) {
    const UINT64 bytes = static_cast<UINT64>(g_w) * g_h * 4;
    for (UINT s = 0; s < kFrames; ++s) {
        n1.packed[s] = makeBufferM(D3D12_HEAP_TYPE_DEFAULT, 2, 2, bytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        n0.remote[s] = makeBufferM(D3D12_HEAP_TYPE_DEFAULT, 1, 3, bytes, D3D12_RESOURCE_STATE_COMMON);
        if (!n1.packed[s] || !n0.remote[s]) { std::printf("exchange buffers failed\n"); return false; }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_TYPELESS; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = static_cast<UINT>(bytes / 4); uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        g_dev->CreateUnorderedAccessView(n1.packed[s], nullptr, &uv, n1.srvCpu(kSlotPacked + s));
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_TYPELESS; sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Buffer.NumElements = static_cast<UINT>(bytes / 4); sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        g_dev->CreateShaderResourceView(n0.remote[s], &sv, n0.srvCpu(kSlotRemote + s));
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = g_w; td.Height = g_h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&n0.finalTex)));
    D3D12_UNORDERED_ACCESS_VIEW_DESC fu{};
    fu.Format = DXGI_FORMAT_R8G8B8A8_UNORM; fu.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev->CreateUnorderedAccessView(n0.finalTex, nullptr, &fu, n0.srvCpu(kSlotFinal));
    return true;
}

// ------------------------------------------------------------------------------------------------ cascades
struct Cascade { F4 vp; float texel; };

void computeCascades(V3 eye, V3 fwd, V3 sun, float fovY, float aspect, const float* splits, int res, float ext, Cascade* out) {
    const float tanH = std::tan(fovY * 0.5f), tanW = tanH * aspect;
    const V3 right = norm(cross(fwd, {0, 1, 0}));
    const V3 upc = cross(right, fwd);
    const V3 lightDir = {-sun.x, -sun.y, -sun.z};
    const V3 up = std::fabs(sun.y) > 0.99f ? V3{1, 0, 0} : V3{0, 1, 0};
    const V3 lz = norm(sun);
    const V3 lx = norm(cross(up, lz));
    const V3 ly = cross(lz, lx);
    for (UINT c = 0; c < kCasc; ++c) {
        const float n = splits[c], f = splits[c + 1];
        V3 pts[8];
        int k = 0;
        for (float d : {n, f})
            for (float sx : {-1.0f, 1.0f})
                for (float sy : {-1.0f, 1.0f}) pts[k++] = eye + fwd * d + right * (sx * d * tanW) + upc * (sy * d * tanH);
        V3 center{0, 0, 0};
        for (const V3& p : pts) center = center + p;
        center = center * 0.125f;
        float radius = 0;
        for (const V3& p : pts) { const V3 d = p - center; radius = std::max(radius, std::sqrt(dot(d, d))); }
        radius = std::ceil(radius * 8.0f) / 8.0f;
        const float texel = 2.0f * radius / static_cast<float>(res);
        const float cx = dot(lx, center), cy = dot(ly, center);
        const float sx = std::floor(cx / texel + 0.5f) * texel, sy = std::floor(cy / texel + 0.5f) * texel;
        const V3 eyeL = center + lx * (sx - cx) + ly * (sy - cy);
        const F4 view = lookToRH(eyeL, lightDir, up);
        const F4 proj = orthoRH(-radius, radius, -radius, radius, -(radius + ext), radius);
        out[c].vp = f4Mul(view, proj);
        out[c].texel = texel;
    }
}

// ------------------------------------------------------------------------------------------------ window and camera
bool g_running = true;
bool g_look = false;
POINT g_lastMouse{};
V3 g_eye{0, 2, 0};
float g_yaw = 0, g_pitch = 0;

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CLOSE: g_running = false; return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        case WM_KEYDOWN: if (w == VK_ESCAPE) g_running = false; return 0;
        case WM_RBUTTONDOWN: g_look = true; SetCapture(h); g_lastMouse = {static_cast<LONG>(static_cast<short>(LOWORD(l))), static_cast<LONG>(static_cast<short>(HIWORD(l)))}; return 0;
        case WM_RBUTTONUP: g_look = false; ReleaseCapture(); return 0;
        case WM_KILLFOCUS: g_look = false; return 0;
        case WM_MOUSEMOVE:
            if (g_look) {
                const POINT p{static_cast<LONG>(static_cast<short>(LOWORD(l))), static_cast<LONG>(static_cast<short>(HIWORD(l)))};
                g_yaw += (p.x - g_lastMouse.x) * 0.0025f;
                g_pitch -= (p.y - g_lastMouse.y) * 0.0025f;
                g_pitch = std::clamp(g_pitch, -1.5f, 1.5f);
                g_lastMouse = p;
            }
            return 0;
        default: break;
    }
    return DefWindowProcW(h, m, w, l);
}

V3 dirOf(float yaw, float pitch) { return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)}; }
V3 forwardDir() { return dirOf(g_yaw, g_pitch); }

struct View { V3 eye; float yaw, pitch; };
struct DrawConsts { float baseColor[4]; float mrCutNs[4]; UINT tex[4]; };
struct FrameCB {
    float sunDir[4], sunColor[4], sky[4], ground[4], params[4], camFwd[4], splits[4], cascTexel[4];
    float cascVP[kCasc][16];
};
struct CullConsts { float view[16]; float projScale[2]; float depthAB[2]; UINT screen[2]; UINT tilesX; UINT nLights; };

struct Scene2 {
    const SceneData* sc = nullptr;
    std::vector<DrawConsts> gm;
    UINT lightCount = 0, shadowRes = 2048;
    bool shadowsOn = true;
    float zNear = 0.1f, zFar = 100.0f, fovY = 1.0471976f, aspect = 1.0f;
    V3 sun{0, 1, 0};
    float splits[5] = {};
};

int drawKey(const SceneData& sc, const DrawItem& d) { const MaterialInfo& m = sc.mats[d.material]; return m.doubleSided * 2 + (m.alphaMode == 1 ? 1 : 0); }

// shadow cascades + depth pre-pass + light culling + PBR main pass of `n` (its own draws) into n.color / n.depth
void recordMain(Node& n, UINT s, const Scene2& S, const F4& view, const F4& proj, const F4& vp, const float camv[4], const Cascade* casc, D3D12_GPU_VIRTUAL_ADDRESS cbAddr, ID3D12GraphicsCommandList* cl, const std::vector<DrawConsts>& gm) {
    const SceneData& sc = *S.sc;
    ID3D12DescriptorHeap* heaps[] = {n.srvHeap};
    auto setQuery = [&](UINT k) { cl->EndQuery(n.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ + k); };
    auto drawDepth = [&](const std::vector<DrawItem>& list) {
        int cur = -1;
        for (const DrawItem& d : list) {
            const MaterialInfo& m = sc.mats[d.material];
            const int ds = m.doubleSided, mk = m.alphaMode == 1 ? 1 : 0;
            if (ds * 2 + mk != cur) { cl->SetPipelineState(n.p.depth[ds][mk]); cur = ds * 2 + mk; }
            if (mk) cl->SetGraphicsRoot32BitConstants(0, 12, &gm[d.material], 20);
            cl->DrawIndexedInstanced(d.indexCount, 1, d.startIndex, d.baseVertex, 0);
        }
    };
    const UINT tilesX = (g_w + 15) / 16, tilesY = (g_h + 15) / 16;

    setQuery(0);
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(n.p.rs);
    cl->SetGraphicsRootDescriptorTable(1, n.srvHeap->GetGPUDescriptorHandleForHeapStart());
    cl->SetGraphicsRootConstantBufferView(2, cbAddr);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->IASetVertexBuffers(0, 1, &n.vbv);
    cl->IASetIndexBuffer(&n.ibv);
    if (S.shadowsOn) {
        const D3D12_RESOURCE_BARRIER b0 = trans(n.shadow, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cl->ResourceBarrier(1, &b0);
        const D3D12_VIEWPORT svp{0, 0, static_cast<float>(S.shadowRes), static_cast<float>(S.shadowRes), 0.0f, 1.0f};
        const D3D12_RECT srect{0, 0, static_cast<LONG>(S.shadowRes), static_cast<LONG>(S.shadowRes)};
        cl->RSSetViewports(1, &svp);
        cl->RSSetScissorRects(1, &srect);
        for (UINT c = 0; c < kCasc; ++c) {
            const D3D12_CPU_DESCRIPTOR_HANDLE dh = n.dsvCpu(1 + c);
            cl->OMSetRenderTargets(0, nullptr, FALSE, &dh);
            cl->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            cl->SetGraphicsRoot32BitConstants(0, 16, &casc[c].vp.m[0][0], 0);
            drawDepth(n.all);   // shadows come from the WHOLE scene (geometry is replicated on both nodes)
        }
        const D3D12_RESOURCE_BARRIER b1 = trans(n.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b1);
    }
    setQuery(1);

    const D3D12_VIEWPORT vpt{0, 0, static_cast<float>(g_w), static_cast<float>(g_h), 0.0f, 1.0f};
    const D3D12_RECT sr{0, 0, static_cast<LONG>(g_w), static_cast<LONG>(g_h)};
    cl->RSSetViewports(1, &vpt);
    cl->RSSetScissorRects(1, &sr);
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = n.dsvCpu(0);
    cl->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
    cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    cl->SetGraphicsRoot32BitConstants(0, 16, &vp.m[0][0], 0);
    drawDepth(n.all);   // pre-pass of the WHOLE scene: fragments hidden behind the other node's objects are rejected by early-Z
    setQuery(2);

    {
        D3D12_RESOURCE_BARRIER cb[2] = {trans(n.depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                        trans(n.tiles, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        cl->ResourceBarrier(2, cb);
        CullConsts cc{};
        std::memcpy(cc.view, &view.m[0][0], 64);
        cc.projScale[0] = proj.m[0][0]; cc.projScale[1] = proj.m[1][1];
        cc.depthAB[0] = S.zFar / (S.zNear - S.zFar); cc.depthAB[1] = S.zNear * S.zFar / (S.zNear - S.zFar);
        cc.screen[0] = g_w; cc.screen[1] = g_h; cc.tilesX = tilesX; cc.nLights = S.lightCount;
        cl->SetPipelineState(n.p.cull);
        cl->SetComputeRootSignature(n.p.csRs);
        cl->SetComputeRoot32BitConstants(0, 24, &cc, 0);
        cl->SetComputeRootDescriptorTable(1, n.srvGpu(kSlotDepth));
        cl->Dispatch(tilesX, tilesY, 1);
        D3D12_RESOURCE_BARRIER ca[2] = {trans(n.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                                        trans(n.tiles, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
        cl->ResourceBarrier(2, ca);
    }
    setQuery(3);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    const float clear[4] = {0.45f, 0.62f, 0.85f, 0.0f};
    cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
    cl->SetGraphicsRootSignature(n.p.rs);
    cl->SetGraphicsRootDescriptorTable(1, n.srvHeap->GetGPUDescriptorHandleForHeapStart());
    cl->SetGraphicsRootConstantBufferView(2, cbAddr);
    cl->SetGraphicsRoot32BitConstants(0, 16, &vp.m[0][0], 0);
    cl->SetGraphicsRoot32BitConstants(0, 4, camv, 16);
    {
        int cur = -1;
        const bool calib = n.mqh != nullptr;
        const std::vector<DrawItem>& list = calib ? n.calibDraws : n.own;
        int lastMat = -1;
        UINT g = 0;
        const bool track = !calib && n.gq != nullptr;
        if (track) n.slotMats[s].clear();
        for (const DrawItem& d : list) {
            const int ds = sc.mats[d.material].doubleSided;
            if (calib && d.material != lastMat) { cl->EndQuery(n.mqh, D3D12_QUERY_TYPE_TIMESTAMP, g++); lastMat = d.material; }
            if (track && d.material != lastMat && g < kGQ - 1) { cl->EndQuery(n.gq, D3D12_QUERY_TYPE_TIMESTAMP, s * kGQ + g++); n.slotMats[s].push_back(static_cast<UINT>(d.material)); lastMat = d.material; }
            if (ds != cur) { cl->SetPipelineState(n.p.main[ds]); cur = ds; }
            cl->SetGraphicsRoot32BitConstants(0, 12, &gm[d.material], 20);
            cl->DrawIndexedInstanced(d.indexCount, 1, d.startIndex, d.baseVertex, 0);
        }
        if (calib) cl->EndQuery(n.mqh, D3D12_QUERY_TYPE_TIMESTAMP, g);
        if (track) {
            cl->EndQuery(n.gq, D3D12_QUERY_TYPE_TIMESTAMP, s * kGQ + g);
            cl->ResolveQueryData(n.gq, D3D12_QUERY_TYPE_TIMESTAMP, s * kGQ, g + 1, n.gqbuf, static_cast<UINT64>(s) * kGQ * 8);
            n.slotValid[s] = true;
        }
    }
    setQuery(4);
}

struct FrameData {
    F4 view, proj, vp;
    float camv[4];
    Cascade casc[kCasc];
    FrameCB fcb;
};

FrameData makeFrame(const Scene2& S, V3 eye, float yaw, float pitch, float sizeXZ, UINT nLights) {
    FrameData fd{};
    const V3 fwdv = dirOf(yaw, pitch);
    fd.view = lookToRH(eye, fwdv, {0, 1, 0});
    fd.proj = perspectiveRH(S.fovY, S.aspect, S.zNear, S.zFar);
    fd.vp = f4Mul(fd.view, fd.proj);
    fd.camv[0] = eye.x; fd.camv[1] = eye.y; fd.camv[2] = eye.z; fd.camv[3] = 0.0f;
    computeCascades(eye, fwdv, S.sun, S.fovY, S.aspect, S.splits, static_cast<int>(S.shadowRes), sizeXZ * 1.5f, fd.casc);
    FrameCB& f = fd.fcb;
    f.sunDir[0] = S.sun.x; f.sunDir[1] = S.sun.y; f.sunDir[2] = S.sun.z;
    f.sunColor[0] = 7.5f; f.sunColor[1] = 7.0f; f.sunColor[2] = 6.2f;
    f.sky[0] = 0.75f; f.sky[1] = 0.85f; f.sky[2] = 1.05f;
    f.ground[0] = 0.30f; f.ground[1] = 0.27f; f.ground[2] = 0.23f;
    f.params[0] = 0.9f; f.params[1] = static_cast<float>(nLights); f.params[2] = S.shadowsOn ? static_cast<float>(S.shadowRes) : 0.0f; f.params[3] = static_cast<float>((g_w + 15) / 16);
    f.camFwd[0] = fwdv.x; f.camFwd[1] = fwdv.y; f.camFwd[2] = fwdv.z;
    for (UINT c = 0; c < kCasc; ++c) {
        f.splits[c] = S.splits[c + 1];
        f.cascTexel[c] = fd.casc[c].texel;
        std::memcpy(f.cascVP[c], &fd.casc[c].vp.m[0][0], 64);
    }
    return fd;
}

int run(int argc, char** argv) {
    std::string scenePath, shot;
    UINT nLights = 512, shadowRes = 2048;
    bool single = false, noShadow = false, swapNodes = false, shareSet = false;
    UINT stressSize = 0;
    int shotFramesArg = 240;
    bool staticOnly = false, fly = false, framesGiven = false;
    double maxRepMB = 1e9;
    float share0 = 0.5f;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--scene") && i + 1 < argc) scenePath = argv[++i];
        else if (!std::strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
        else if (!std::strcmp(argv[i], "--size") && i + 1 < argc) { unsigned w = 0, h = 0; if (std::sscanf(argv[++i], "%ux%u", &w, &h) == 2 && w >= 320 && h >= 200) { g_w = w; g_h = h; } }
        else if (!std::strcmp(argv[i], "--lights") && i + 1 < argc) nLights = static_cast<UINT>(std::clamp(std::atoi(argv[++i]), 1, 4096));
        else if (!std::strcmp(argv[i], "--shadow") && i + 1 < argc) shadowRes = static_cast<UINT>(std::clamp(std::atoi(argv[++i]), 256, 4096));
        else if (!std::strcmp(argv[i], "--share0") && i + 1 < argc) { share0 = std::clamp(static_cast<float>(std::atof(argv[++i])), 0.1f, 0.9f); shareSet = true; }
        else if (!std::strcmp(argv[i], "--single")) single = true;
        else if (!std::strcmp(argv[i], "--noshadow")) noShadow = true;
        else if (!std::strcmp(argv[i], "--stress") && i + 1 < argc) stressSize = static_cast<UINT>(std::clamp(std::atoi(argv[++i]), 0, 8192));
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) { shotFramesArg = std::clamp(std::atoi(argv[++i]), 20, 4000); framesGiven = true; }
        else if (!std::strcmp(argv[i], "--fly")) fly = true;   // with --shot: the camera flies a loop through the 3 views (moving-camera benchmark)
        else if (!std::strcmp(argv[i], "--static")) staticOnly = true;   // no run-time rebalancing (the fixed split of the calibration)
        else if (!std::strcmp(argv[i], "--maxrep") && i + 1 < argc) maxRepMB = std::max(0.0, std::atof(argv[++i]));   // MB of replica textures allowed per node
        else if (!std::strcmp(argv[i], "--swap")) swapNodes = true;   // debugging: exchange the roles of the two nodes
    }
    if (scenePath.empty()) {
        const std::string e = exeDir();
        for (const std::string& c : {e + "assets\\sponza\\Sponza.gltf", e + "..\\assets\\sponza\\Sponza.gltf", std::string("assets\\sponza\\Sponza.gltf")})
            if (fileExists(c)) { scenePath = c; break; }
    }
    if (scenePath.empty()) { std::printf("Sponza.gltf not found. Pass --scene path\\Sponza.gltf\n"); return 1; }

    g_rep = std::fopen((exeDir() + (single ? "dx12_scene_m2_single_report.txt" : "dx12_scene_m2_report.txt")).c_str(), "w");
    rep("CrossFire Reborn: scene stage M2 (%s), %ux%u, %u lights, shadows %s\n", single ? "ONE card (reference)" : "TWO nodes, split by material", g_w, g_h, nLights, noShadow ? "OFF" : "on");

    SceneData sc;
    double t0 = nowSec();
    if (!loadScene(scenePath, sc)) return 1;
    rep("[scene] geometry loaded in %.2f s\n", nowSec() - t0);

    // ---- decode all used images on 4 threads ----
    std::vector<char> used(sc.imgPath.size(), 0);
    for (const auto& mi : sc.mats) for (int k = 0; k < 4; ++k) if (mi.tex[k] >= 0) used[mi.tex[k]] = 1;
    std::vector<ImgData> imgs(sc.imgPath.size());
    std::vector<size_t> todo;
    for (size_t i = 0; i < used.size(); ++i) if (used[i]) todo.push_back(i);
    if (todo.size() > kMaxTex) { std::printf("too many textures (%zu > %u)\n", todo.size(), kMaxTex); return 1; }
    t0 = nowSec();
    {
        std::atomic<size_t> next{0};
        auto worker = [&] {
            for (;;) {
                const size_t k = next.fetch_add(1);
                if (k >= todo.size()) return;
                decodeImage(sc.imgPath[todo[k]], imgs[todo[k]]);
            }
        };
        const unsigned nt = std::max(2u, std::min(4u, std::thread::hardware_concurrency()));
        std::vector<std::thread> th;
        for (unsigned i = 0; i < nt; ++i) th.emplace_back(worker);
        for (auto& t : th) t.join();
    }
    uint64_t decodedBytes = 0;
    for (size_t i : todo) {
        if (!imgs[i].ok) { std::printf("image failed to decode: %s\n", sc.imgPath[i].c_str()); return 1; }
        for (size_t m = 0; m < imgs[i].mips.size(); ++m) decodedBytes += imgs[i].mips[m].size();
    }
    rep("[textures] %zu images decoded with mips in %.2f s (%.0f MB decoded RGBA8 including mips)\n", todo.size(), nowSec() - t0, decodedBytes / 1048576.0);

    // ---- device: the linked adapter (2 nodes) ----
    CK(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&g_fac)));
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (g_fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        ID3D12Device* t = nullptr;
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&t)))) {
            if (t->GetNodeCount() >= 2 || (single && !g_dev)) { g_dev = t; g_adapter = a; if (t->GetNodeCount() >= 2) break; continue; }
            t->Release();
        }
        a->Release();
    }
    if (!g_dev) { std::printf("No D3D12 hardware adapter.\n"); return 1; }
    g_nodeCount = g_dev->GetNodeCount();
    if (!single && g_nodeCount < 2) { std::printf("Two-card mode needs a linked adapter with 2 nodes (enable CrossFire in the AMD driver). Use --single for one card. (SKIP)\n"); return 2; }
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        DXGI_ADAPTER_DESC1 ad{};
        g_adapter->GetDesc1(&ad);
        char name[256];
        WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
        rep("[device] %s, dedicated VRAM %llu MB, nodes (GetNodeCount) = %u\n", name, static_cast<unsigned long long>(ad.DedicatedVideoMemory >> 20), g_nodeCount);
    }
    if (!compileShaders()) return 1;

    // ---- lights ----
    const float ex = sc.bmax[0] - sc.bmin[0], ey = sc.bmax[1] - sc.bmin[1], ez = sc.bmax[2] - sc.bmin[2];
    const float cx = (sc.bmin[0] + sc.bmax[0]) * 0.5f, cz = (sc.bmin[2] + sc.bmax[2]) * 0.5f;
    const float sizeXZ = std::max(ex, ez);
    std::vector<float> lightData(static_cast<size_t>(nLights) * 8, 0.0f);
    {
        uint32_t seed = 12345u;
        auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 16777216.0f; };
        const float radius = std::max(3.0f, sizeXZ * 0.15f);
        const float scale = 700.0f / static_cast<float>(nLights) + 0.6f;
        for (UINT i = 0; i < nLights; ++i) {
            float* l = &lightData[static_cast<size_t>(i) * 8];
            l[0] = sc.bmin[0] + 0.5f + rnd() * (ex - 1.0f);
            l[1] = sc.bmin[1] + 0.3f + rnd() * (ey * 0.7f);
            l[2] = sc.bmin[2] + 0.5f + rnd() * (ez - 1.0f);
            l[3] = radius * (0.7f + 0.6f * rnd());
            float rgb[3];
            hsv(rnd(), 0.55f, 1.0f, rgb);
            l[4] = rgb[0] * scale; l[5] = rgb[1] * scale; l[6] = rgb[2] * scale;
        }
    }

    Scene2 S;
    S.sc = &sc; S.lightCount = nLights; S.shadowRes = shadowRes; S.shadowsOn = !noShadow;
    S.zFar = sizeXZ * 4.0f; S.zNear = std::max(0.02f, sizeXZ * 0.0005f);
    S.aspect = static_cast<float>(g_w) / static_cast<float>(g_h);
    S.sun = norm({0.35f, 0.85f, 0.30f});
    const float spl[5] = {S.zNear, sizeXZ * 0.14f, sizeXZ * 0.35f, sizeXZ * 0.8f, sizeXZ * 1.8f};
    std::memcpy(S.splits, spl, sizeof(spl));
    S.gm.resize(sc.mats.size());
    for (size_t i = 0; i < sc.mats.size(); ++i) {
        const MaterialInfo& m = sc.mats[i];
        std::memcpy(S.gm[i].baseColor, m.color, 16);
        S.gm[i].mrCutNs[0] = m.metallic; S.gm[i].mrCutNs[1] = m.roughness; S.gm[i].mrCutNs[2] = m.cutoff; S.gm[i].mrCutNs[3] = m.normalScale;
        for (int k = 0; k < 4; ++k) S.gm[i].tex[k] = m.tex[k] < 0 ? 0xFFFFFFFFu : static_cast<UINT>(m.tex[k]);
    }
    const View views[3] = {
        {{sc.bmin[0] + ex * 0.12f, sc.bmin[1] + ey * 0.12f, cz}, 0.0f, 0.0f},
        {{cx, sc.bmin[1] + ey * 0.45f, cz - ez * 0.10f}, 1.5707963f, -0.12f},
        {{sc.bmax[0] - ex * 0.12f, sc.bmin[1] + ey * 0.16f, cz + ez * 0.18f}, 3.1415926f + 0.25f, 0.02f}
    };

    // ---- nodes ----
    Node nd[2];
    const UINT nNodes = single ? 1 : 2;
    for (UINT i = 0; i < nNodes; ++i)
        if (!createNode(nd[i], i, sc, nLights, lightData, shadowRes)) return 1;
    if (!single && !createExchange(nd[0], nd[1])) return 1;

    // draw lists sorted by pipeline state
    std::vector<DrawItem> allDraws = sc.draws;
    std::stable_sort(allDraws.begin(), allDraws.end(), [&](const DrawItem& a, const DrawItem& b) { const int ka = drawKey(sc, a), kb = drawKey(sc, b); return ka != kb ? ka < kb : a.material < b.material; });
    for (UINT i = 0; i < nNodes; ++i) nd[i].all = allDraws;
    nd[0].own = allDraws;   // calibration renders everything on node 0

    // alpha-mask base textures: both nodes need them for the shadow pass
    std::vector<char> maskSet(sc.imgPath.size(), 0);
    for (const auto& mi : sc.mats) if (mi.alphaMode == 1 && mi.tex[0] >= 0) maskSet[mi.tex[0]] = 1;
    std::vector<int> matNode(sc.mats.size(), 0);
    std::vector<char> movable(sc.mats.size(), 0);   // textures on both nodes: may change node at run time
    std::vector<double> estMs(sc.mats.size(), 0.0);   // estimated main-pass GPU time of every material (updated from the timestamps)
    const bool dynamic = !single && !staticOnly;

    // ---- memory stress (--stress S): every opaque material gets its OWN unique S x S base-colour texture (synthetic, upscaled from the
    // original). Together they are larger than one card's video memory, so one card has to spill into system memory. ----
    std::vector<int> stressSrc;   // new image index -> original image index
    auto stressBytesOf = [&](UINT sz) { UINT64 b = 0; for (UINT l = sz; l >= 1; l >>= 1) b += static_cast<UINT64>(l) * l * 4; return b; };
    auto eligible = [&](const MaterialInfo& m) { return stressSize > 0 && m.alphaMode != 1 && m.tex[0] >= 0; };
    auto buildGm = [&]() {
        S.gm.resize(sc.mats.size());
        for (size_t i = 0; i < sc.mats.size(); ++i) {
            const MaterialInfo& m = sc.mats[i];
            std::memcpy(S.gm[i].baseColor, m.color, 16);
            S.gm[i].mrCutNs[0] = m.metallic; S.gm[i].mrCutNs[1] = m.roughness; S.gm[i].mrCutNs[2] = m.cutoff; S.gm[i].mrCutNs[3] = m.normalScale;
            for (int k = 0; k < 4; ++k) S.gm[i].tex[k] = m.tex[k] < 0 ? 0xFFFFFFFFu : static_cast<UINT>(m.tex[k]);
        }
    };
    auto applyStress = [&]() {
        size_t count = 0;
        for (size_t m = 0; m < sc.mats.size(); ++m) {
            if (!eligible(sc.mats[m])) continue;
            const int old = sc.mats[m].tex[0];
            const int idx = static_cast<int>(sc.imgPath.size());
            sc.imgPath.push_back(sc.imgPath[old] + "#stress");
            sc.imgSrgb.push_back(1);
            stressSrc.push_back(old);
            sc.mats[m].tex[0] = idx;
            ++count;
        }
        const size_t total = sc.imgPath.size();
        if (total > kMaxTex) { std::printf("too many textures with the stress set (%zu > %u)\n", total, kMaxTex); std::exit(1); }
        imgs.resize(total);
        g_isStress.assign(total, 0);
        for (size_t i = total - count; i < total; ++i) g_isStress[i] = 1;
        maskSet.resize(total, 0);
        for (UINT i = 0; i < nNodes; ++i) { nd[i].tex.resize(total, nullptr); nd[i].have.resize(total, 0); }
        const size_t firstNew = total - count;
        g_gen = [&, firstNew](size_t i) { makeStressImage(imgs[stressSrc[i - firstNew]], static_cast<int>(stressSize), static_cast<uint32_t>(i) * 2654435761u, imgs[i]); };
        // the original base textures that nobody references any more must not stay on node 0
        std::vector<char> ref(total, 0);
        for (const auto& mi : sc.mats) for (int k = 0; k < 4; ++k) if (mi.tex[k] >= 0) ref[mi.tex[k]] = 1;
        for (size_t i = 0; i < firstNew; ++i)
            if (!ref[i] && nd[0].have[i]) {
                UINT64 bytes = 0;
                for (size_t l = 0; l < imgs[i].mw.size(); ++l) bytes += static_cast<UINT64>(imgs[i].mw[l]) * imgs[i].mh[l] * 4;
                nd[0].tex[i]->Release(); nd[0].tex[i] = nullptr; nd[0].have[i] = 0; nd[0].texBytes -= bytes;
            }
        buildGm();
        rep("[stress] %zu opaque materials got a unique %ux%u base-colour texture (%.0f MB each with mips, %.0f MB in total; synthetic upscale of the original)\n",
            count, stressSize, stressSize, stressBytesOf(stressSize) / 1048576.0, count * stressBytesOf(stressSize) / 1048576.0);
    };

    if (!single) {
        // ---- calibration: measured GPU time of the main pass for every material (timestamps around each material's draws) ----
        Node& n0 = nd[0];
        std::vector<char> allSet(sc.imgPath.size(), 0);
        for (size_t i : todo) allSet[i] = 1;
        if (!ensureTextures(n0, allSet, imgs, sc)) return 1;   // temporarily all textures on node 0; node 1's are released afterwards
        n0.calibDraws = allDraws;
        std::stable_sort(n0.calibDraws.begin(), n0.calibDraws.end(), [](const DrawItem& a, const DrawItem& b) { return a.material < b.material; });
        std::vector<UINT> groupMat;
        for (size_t i = 0; i < n0.calibDraws.size(); ++i)
            if (i == 0 || n0.calibDraws[i].material != n0.calibDraws[i - 1].material) groupMat.push_back(static_cast<UINT>(n0.calibDraws[i].material));
        const UINT G = static_cast<UINT>(groupMat.size());
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = G + 1; qd.NodeMask = 1;
        CK(g_dev->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&n0.mqh)));
        n0.mqbuf = makeSysBuffer(D3D12_HEAP_TYPE_READBACK, 1, (G + 1) * 8, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!n0.mqbuf) { std::printf("calibration readback failed\n"); return 1; }
        // calibration views: 12 deterministic camera poses that are NOT the 3 benchmark views (so the benchmark is held out)
        std::vector<View> calViews;
        for (int i = 0; i < 12; ++i) {
            auto fr = [&](double k) { const double x = i * k; return static_cast<float>(x - std::floor(x)); };
            View cv;
            cv.eye = {sc.bmin[0] + ex * (0.10f + 0.80f * fr(0.381966)), sc.bmin[1] + ey * (0.08f + 0.30f * fr(0.7548777)), cz + ez * (-0.32f + 0.64f * fr(0.618034))};
            cv.yaw = 6.2831853f * fr(0.3247179);
            cv.pitch = -0.15f + 0.22f * fr(0.5698403);
            calViews.push_back(cv);
        }
        const size_t V = calViews.size(), M = sc.mats.size();
        std::vector<std::vector<double>> matMsV(V, std::vector<double>(M, 0.0));
        const int reps = 5;
        for (size_t v = 0; v < V; ++v) {
            const FrameData fd = makeFrame(S, calViews[v].eye, calViews[v].yaw, calViews[v].pitch, sizeXZ, nLights);
            std::memcpy(n0.cbMap, &fd.fcb, sizeof(FrameCB));
            for (int rp = 0; rp < reps; ++rp) {
                if (FAILED(n0.al[0]->Reset()) || FAILED(n0.cl[0]->Reset(n0.al[0], nullptr))) return 1;
                ID3D12GraphicsCommandList* cl = n0.cl[0];
                recordMain(n0, 0, S, fd.view, fd.proj, fd.vp, fd.camv, fd.casc, n0.cbBuf->GetGPUVirtualAddress(), cl, S.gm);
                cl->ResolveQueryData(n0.mqh, D3D12_QUERY_TYPE_TIMESTAMP, 0, G + 1, n0.mqbuf, 0);
                cl->Close();
                ID3D12CommandList* ls[] = {cl};
                n0.q->ExecuteCommandLists(1, ls);
                n0.flush();
                if (rp == 0) continue;   // warm-up
                UINT64* ts = nullptr;
                D3D12_RANGE rr{0, (G + 1) * 8};
                if (FAILED(n0.mqbuf->Map(0, &rr, reinterpret_cast<void**>(&ts)))) return 1;
                for (UINT g = 0; g < G; ++g) matMsV[v][groupMat[g]] += static_cast<double>(ts[g + 1] - ts[g]) * 1000.0 / static_cast<double>(n0.tsFreq) / (reps - 1);
                n0.mqbuf->Unmap(0, nullptr);
            }
        }
        n0.mqh->Release(); n0.mqh = nullptr;
        n0.mqbuf->Release(); n0.mqbuf = nullptr;
        n0.calibDraws.clear();
        std::vector<double> matMs(M, 0.0);
        double total = 0;
        for (size_t v = 0; v < V; ++v) for (size_t m = 0; m < M; ++m) matMs[m] += matMsV[v][m] / static_cast<double>(V);
        for (double x : matMs) total += x;

        // assignment: node 0 also pays for the merge and the copy to the swap chain (~0.25 ms). Objective = mean over the calibration
        // views of the slower node's time. Start from the greedy balance of the averages, then local search (moves and swaps) with restarts.
        const double extra0 = 0.25;
        // texture memory per material (with the stress textures planned for it) and the per-node cap
        std::vector<double> matMB(M, 0.0);
        double maskMB = 0;
        for (size_t i = 0; i < maskSet.size(); ++i) if (maskSet[i]) for (size_t l = 0; l < imgs[i].mw.size(); ++l) maskMB += static_cast<double>(imgs[i].mw[l]) * imgs[i].mh[l] * 4 / 1048576.0;
        for (size_t m = 0; m < M; ++m) {
            const MaterialInfo& mi = sc.mats[m];
            for (int k = 0; k < 4; ++k) {
                if (mi.tex[k] < 0) continue;
                bool dup = false;
                for (int q = 0; q < k; ++q) if (mi.tex[q] == mi.tex[k]) dup = true;
                if (dup) continue;
                if (k == 0 && eligible(mi)) { matMB[m] += stressBytesOf(stressSize) / 1048576.0; continue; }
                for (size_t l = 0; l < imgs[mi.tex[k]].mw.size(); ++l) matMB[m] += static_cast<double>(imgs[mi.tex[k]].mw[l]) * imgs[mi.tex[k]].mh[l] * 4 / 1048576.0;
            }
        }
        double capMB = 1e9;
        {
            IDXGIAdapter3* a3 = nullptr;
            DXGI_QUERY_VIDEO_MEMORY_INFO qmi{};
            if (SUCCEEDED(g_adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3))) && a3 && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &qmi)))
                capMB = static_cast<double>(qmi.Budget >> 20) - 380.0;   // shadow maps, depth, tiles, geometry, slack
        }
        auto cost = [&](const std::vector<int>& as) {
            double mem[2] = {maskMB, maskMB};
            for (size_t m = 0; m < M; ++m) mem[as[m]] += matMB[m];
            double f = 1.0e4 * (std::max(0.0, mem[0] - capMB) + std::max(0.0, mem[1] - capMB));   // never exceed a node's video memory if avoidable
            double fv = 0;
            for (size_t v = 0; v < V; ++v) {
                double c0 = extra0, c1 = 0;
                for (size_t m = 0; m < M; ++m) (as[m] == 0 ? c0 : c1) += matMsV[v][m];
                fv += std::max(c0, c1);
            }
            return f + fv / static_cast<double>(V);
        };
        auto localSearch = [&](std::vector<int>& as) {
            double best = cost(as);
            for (bool improved = true; improved;) {
                improved = false;
                for (size_t i = 0; i < M; ++i) {
                    as[i] ^= 1;
                    const double f = cost(as);
                    if (f + 1e-9 < best) { best = f; improved = true; } else as[i] ^= 1;
                }
                for (size_t i = 0; i < M; ++i)
                    for (size_t j = i + 1; j < M; ++j) {
                        if (as[i] == as[j]) continue;
                        std::swap(as[i], as[j]);
                        const double f = cost(as);
                        if (f + 1e-9 < best) { best = f; improved = true; } else std::swap(as[i], as[j]);
                    }
            }
            return best;
        };
        std::vector<int> order(M);
        for (size_t i = 0; i < M; ++i) order[i] = static_cast<int>(i);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return matMs[a] > matMs[b]; });
        double c[2] = {0, 0};
        for (int m : order) {   // greedy start
            const int to = (c[0] * (1.0 - share0) <= c[1] * share0) ? 0 : 1;
            matNode[m] = to;
            c[to] += matMs[m];
        }
        double bestF;
        if (shareSet) {
            bestF = cost(matNode);
            rep("[split] --share0 %.2f: plain greedy balance of the averaged material times\n", share0);
        } else {
            std::vector<int> bestAs = matNode;
            bestF = localSearch(bestAs);
            uint32_t seed = 987654321u;
            for (int r = 0; r < 80; ++r) {
                std::vector<int> as(M);
                for (size_t i = 0; i < M; ++i) { seed = seed * 1664525u + 1013904223u; as[i] = (seed >> 16) & 1; }
                const double f = localSearch(as);
                if (f < bestF) { bestF = f; bestAs = as; }
            }
            matNode = bestAs;
        }
        if (swapNodes) for (int& m : matNode) m ^= 1;
        c[0] = c[1] = 0;
        for (size_t m = 0; m < M; ++m) c[matNode[m]] += matMs[m];
        int cntMat[2] = {0, 0};
        for (int m : matNode) ++cntMat[m];
        rep("[split] calibration on %zu held-out camera poses (measured main-pass GPU time per material): %.2f ms in total on average; node 0 gets %d materials = %.2f ms (%.1f%%), node 1 gets %d materials = %.2f ms (%.1f%%); predicted frame time of the slower node, averaged over the poses: %.2f ms\n",
            V, total, cntMat[0], c[0], 100.0 * c[0] / std::max(total, 1e-9), cntMat[1], c[1], 100.0 * c[1] / std::max(total, 1e-9), bestF);
        estMs = matMs;
        // replicas for dynamic balancing: a material whose textures ALSO fit on the other node may be moved between the nodes at run time.
        // The heaviest materials get replicas first, while both nodes stay within their video-memory budget.
        if (dynamic) {
            double usage[2] = {maskMB, maskMB};
            for (size_t m = 0; m < M; ++m) usage[matNode[m]] += matMB[m];
            std::vector<int> byCost(M);
            for (size_t i = 0; i < M; ++i) byCost[i] = static_cast<int>(i);
            std::sort(byCost.begin(), byCost.end(), [&](int a, int b) { return matMs[a] > matMs[b]; });
            double repMB = 0;
            size_t nMov = 0;
            for (int m : byCost) {
                if (matMs[m] < 0.05) continue;
                const int o = 1 - matNode[m];
                if (usage[o] + matMB[m] <= capMB - 100.0 && repMB + matMB[m] <= maxRepMB) { movable[m] = 1; usage[o] += matMB[m]; repMB += matMB[m]; ++nMov; }
            }
            rep("[dynamic] %zu of %zu materials get a replica on the other node (%.0f MB of replica textures); expected texture memory in use: node 0 %.0f MB, node 1 %.0f MB (cap %.0f MB)\n", nMov, M, repMB, usage[0], usage[1], capMB);
        }
        nd[0].own.clear();
        for (const DrawItem& d : allDraws) { if (matNode[d.material] == 0) nd[0].own.push_back(d); else nd[1].own.push_back(d); }
        // release the textures of node 1's materials from node 0
        std::vector<char> keep0 = maskSet;
        for (size_t m = 0; m < sc.mats.size(); ++m)
            if (matNode[m] == 0 || movable[m]) for (int k = 0; k < 4; ++k) if (sc.mats[m].tex[k] >= 0) keep0[sc.mats[m].tex[k]] = 1;
        for (size_t i : todo) {
            if (keep0[i] || !n0.have[i]) continue;
            UINT64 bytes = 0;
            for (size_t m = 0; m < imgs[i].mw.size(); ++m) bytes += static_cast<UINT64>(imgs[i].mw[m]) * imgs[i].mh[m] * 4;
            n0.tex[i]->Release(); n0.tex[i] = nullptr; n0.have[i] = 0; n0.texBytes -= bytes;
        }
    }

    if (stressSize > 0) applyStress();

    // ---- textures: each node uploads only the images of ITS materials (+ the shared alpha-mask base textures) ----
    t0 = nowSec();
    for (UINT i = 0; i < nNodes; ++i) {
        std::vector<char> set = maskSet;
        for (size_t m = 0; m < sc.mats.size(); ++m)
            if (single || matNode[m] == static_cast<int>(i) || movable[m])
                for (int k = 0; k < 4; ++k) if (sc.mats[m].tex[k] >= 0) set[sc.mats[m].tex[k]] = 1;
        if (!ensureTextures(nd[i], set, imgs, sc)) return 1;
    }
    {
        UINT64 maskBytes = 0;
        for (size_t i = 0; i < maskSet.size(); ++i) if (maskSet[i] && imgs[i].ok) { for (size_t m = 0; m < imgs[i].mw.size(); ++m) maskBytes += static_cast<UINT64>(imgs[i].mw[m]) * imgs[i].mh[m] * 4; }
        rep("[textures] uploaded in %.2f s. Node 0 holds %.0f MB of textures%s", nowSec() - t0, nd[0].texBytes / 1048576.0, single ? "\n" : "");
        if (!single) {
            std::vector<char> refd(sc.imgPath.size(), 0);
            for (const auto& mi : sc.mats) for (int k = 0; k < 4; ++k) if (mi.tex[k] >= 0) refd[mi.tex[k]] = 1;
            UINT64 uniqueBytes = 0;
            for (size_t i = 0; i < refd.size(); ++i) if (refd[i]) for (size_t l = 0; l < imgs[i].mw.size(); ++l) uniqueBytes += static_cast<UINT64>(imgs[i].mw[l]) * imgs[i].mh[l] * 4;
            rep(", node 1 holds %.0f MB (together %.0f MB, which includes %.0f MB of textures that exist on both nodes: the alpha-mask base textures and the replicas for dynamic balancing). One card would need %.0f MB for the same set.\n",
                nd[1].texBytes / 1048576.0, (nd[0].texBytes + nd[1].texBytes) / 1048576.0, (nd[0].texBytes + nd[1].texBytes - uniqueBytes) / 1048576.0, uniqueBytes / 1048576.0);
            (void)maskBytes;
        }
    }
    for (auto& im : imgs) { im.mips.clear(); im.mips.shrink_to_fit(); }
    rep("[draws] node 0 shades %zu draw items, node 1 shades %zu draw items; shadow passes render all %zu on each node\n", nd[0].own.size(), nd[1].own.size(), allDraws.size());
    const double extra0Dyn = 0.25;   // node 0 also pays for the merge and the copy to the swap chain
    long long dynRebalances = 0, dynMoved = 0;
    if (dynamic) {
        for (UINT i = 0; i < nNodes; ++i) {
            D3D12_QUERY_HEAP_DESC qhd{};
            qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qhd.Count = kGQ * kFrames; qhd.NodeMask = nd[i].mask;
            if (FAILED(g_dev->CreateQueryHeap(&qhd, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&nd[i].gq)))) { std::printf("material timestamp heap failed\n"); return 1; }
            nd[i].gqbuf = makeSysBuffer(D3D12_HEAP_TYPE_READBACK, nd[i].mask, static_cast<UINT64>(kGQ) * kFrames * 8, D3D12_RESOURCE_STATE_COPY_DEST);
            if (!nd[i].gqbuf) { std::printf("material timestamp readback failed\n"); return 1; }
        }
    }

    // ---- window + swap chain (node 0) ----
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"CfrSceneM2";
    RegisterClassExW(&wc);
    const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX;
    RECT rc{0, 0, static_cast<LONG>(g_w), static_cast<LONG>(g_h)};
    AdjustWindowRect(&rc, style, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CrossFire Reborn: scene M2", style, 20, 10, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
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
    sd.Width = g_w; sd.Height = g_h;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(g_fac->CreateSwapChainForHwnd(nd[0].q, hwnd, &sd, nullptr, nullptr, &sc1))) { std::printf("swap chain failed\n"); return 1; }
    IDXGISwapChain3* swap = nullptr;
    if (FAILED(sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swap)))) return 1;
    g_fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    ID3D12Resource* back[kFrames] = {};
    for (UINT i = 0; i < kFrames; ++i)
        if (FAILED(swap->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&back[i])))) return 1;

    IDXGIAdapter3* ad3 = nullptr;
    g_adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3));
    auto vramMB = [&](UINT node, UINT64& usage, UINT64& budget) {
        usage = budget = 0;
        DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
        if (ad3 && SUCCEEDED(ad3->QueryVideoMemoryInfo(node, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) { usage = mi.CurrentUsage >> 20; budget = mi.Budget >> 20; }
    };
    {
        UINT64 u0, b0, u1 = 0, b1 = 0;
        vramMB(0, u0, b0);
        if (!single) vramMB(1, u1, b1);
        rep("[gpu] video memory in use after loading: node 0 %llu MB (budget %llu MB)", static_cast<unsigned long long>(u0), static_cast<unsigned long long>(b0));
        if (!single) rep(", node 1 %llu MB (budget %llu MB)", static_cast<unsigned long long>(u1), static_cast<unsigned long long>(b1));
        rep("\n");
    }

    ID3D12Resource* readback = nullptr;
    UINT64 rbTotal = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT rbFp{};
    if (!shot.empty()) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        bd.Width = g_w; bd.Height = g_h; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; bd.SampleDesc.Count = 1;
        UINT rows = 0; UINT64 rowSize = 0;
        g_dev->GetCopyableFootprints(&bd, 0, 1, 0, &rbFp, &rows, &rowSize, &rbTotal);
        readback = makeBufferM(D3D12_HEAP_TYPE_READBACK, 1, 1, rbTotal, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!readback) { std::printf("readback buffer failed\n"); return 1; }
    }

    // ---- frame loop ----
    struct SlotInfo { int view = -1; int frame = -1; };
    SlotInfo slotInfo[kFrames];
    const int shotWarm = 30, shotFrames = (fly && !framesGiven) ? 900 : shotFramesArg;
    const int nViews = fly ? 1 : 3;
    const UINT tilesX = (g_w + 15) / 16;
    int viewNo = 0, viewFrame = 0;
    UINT64 frameNo = 0;
    double lastT = nowSec(), statT = lastT, shotStart = 0, shotSecsSum = 0;
    int statFrames = 0;
    double stg[2][3][6] = {};    // [node][view][stage]
    int stgN[3] = {0, 0, 0};
    double last[2][6] = {};
    bool done = false;
    g_eye = views[0].eye; g_yaw = 0; g_pitch = 0;
    const float moveSpeed = sizeXZ * 0.08f;

    while (g_running && !done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (!g_running) break;
        const double t = nowSec();
        const float dt = static_cast<float>(std::min(0.1, t - lastT));
        lastT = t;
        if (!shot.empty()) {
            if (fly) {
                const float tt = static_cast<float>(viewFrame) / 300.0f;   // 300 frames per segment between two views
                const int i0 = static_cast<int>(tt) % 3, i1 = (i0 + 1) % 3;
                float u = tt - std::floor(tt);
                u = u * u * (3.0f - 2.0f * u);
                g_eye = views[i0].eye + (views[i1].eye - views[i0].eye) * u;
                float dy = views[i1].yaw - views[i0].yaw;
                while (dy > 3.1415926f) dy -= 6.2831853f;
                while (dy < -3.1415926f) dy += 6.2831853f;
                g_yaw = views[i0].yaw + dy * u;
                g_pitch = views[i0].pitch + (views[i1].pitch - views[i0].pitch) * u;
            } else {
                g_eye = views[viewNo].eye; g_yaw = views[viewNo].yaw; g_pitch = views[viewNo].pitch;
            }
        } else if (GetForegroundWindow() == hwnd) {
            const V3 f = forwardDir();
            const V3 r = norm(cross(f, {0, 1, 0}));
            const float s = moveSpeed * dt * ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 4.0f : 1.0f);
            auto down = [](int k) { return (GetAsyncKeyState(k) & 0x8000) != 0; };
            if (down('W')) g_eye = g_eye + f * s;
            if (down('S')) g_eye = g_eye - f * s;
            if (down('D')) g_eye = g_eye + V3{r.x, 0, r.z} * s;
            if (down('A')) g_eye = g_eye - V3{r.x, 0, r.z} * s;
            if (down(VK_SPACE)) g_eye.y += s;
            if (down('C')) g_eye.y -= s;
        }

        const UINT s = static_cast<UINT>(frameNo % kFrames);
        const UINT bb = swap->GetCurrentBackBufferIndex();
        for (UINT i = 0; i < nNodes; ++i) waitF(nd[i].fence, nd[i].fenceDone[s]);

        // GPU timestamps of the previous frame that used this slot
        if (slotInfo[s].frame >= 0) {
            for (UINT i = 0; i < nNodes; ++i) {
                UINT64* ts = nullptr;
                D3D12_RANGE rr{static_cast<SIZE_T>(s * kQ * 8), static_cast<SIZE_T>((s * kQ + 7) * 8)};
                if (FAILED(nd[i].qbuf->Map(0, &rr, reinterpret_cast<void**>(&ts)))) continue;
                const UINT64* q = ts + s * kQ;
                double ms[6] = {};
                const int nst = i == 0 ? 6 : 5;
                for (int k = 0; k < nst; ++k) ms[k] = static_cast<double>(q[k + 1] - q[k]) * 1000.0 / static_cast<double>(nd[i].tsFreq);
                nd[i].qbuf->Unmap(0, nullptr);
                for (int k = 0; k < 6; ++k) last[i][k] = ms[k];
                if (!shot.empty() && slotInfo[s].view >= 0 && slotInfo[s].frame >= shotWarm && slotInfo[s].frame < shotWarm + shotFrames) {
                    for (int k = 0; k < 6; ++k) stg[i][slotInfo[s].view][k] += ms[k];
                    if (i == 0) ++stgN[slotInfo[s].view];
                }
            }
        }
        slotInfo[s] = {shot.empty() ? 0 : viewNo, viewFrame};

        if (dynamic) {
            // 1. timing of every material, measured on the GPU by the node that drew it three frames ago -> running estimate
            for (UINT i = 0; i < nNodes; ++i) {
                Node& nn = nd[i];
                if (!nn.slotValid[s]) continue;
                nn.slotValid[s] = false;
                const size_t cnt = nn.slotMats[s].size();
                UINT64* ts = nullptr;
                D3D12_RANGE rr{static_cast<SIZE_T>(s) * kGQ * 8, (static_cast<SIZE_T>(s) * kGQ + cnt + 1) * 8};
                if (FAILED(nn.gqbuf->Map(0, &rr, reinterpret_cast<void**>(&ts)))) continue;
                const UINT64* q = ts + static_cast<size_t>(s) * kGQ;
                for (size_t g = 0; g < cnt; ++g) {
                    const double ms = static_cast<double>(q[g + 1] - q[g]) * 1000.0 / static_cast<double>(nn.tsFreq);
                    double& e = estMs[nn.slotMats[s][g]];
                    e = 0.5 * e + 0.5 * ms;
                }
                nn.gqbuf->Unmap(0, nullptr);
            }
            // 2. move materials (only those with textures on both nodes) when that lowers the predicted time of the slower node by more than 0.15 ms
            const size_t Mn = sc.mats.size();
            auto costOf = [&](const std::vector<int>& as) {
                double c0 = extra0Dyn, c1 = 0;
                for (size_t m = 0; m < Mn; ++m) (as[m] == 0 ? c0 : c1) += estMs[m];
                return std::max(c0, c1);
            };
            std::vector<int> as = matNode;
            const double cur = costOf(as);
            double best = cur;
            for (bool improved = true; improved;) {
                improved = false;
                for (size_t m = 0; m < Mn; ++m) {
                    if (!movable[m]) continue;
                    as[m] ^= 1;
                    const double f = costOf(as);
                    if (f + 1e-9 < best) { best = f; improved = true; } else as[m] ^= 1;
                }
                for (size_t a = 0; a < Mn; ++a)
                    for (size_t b = a + 1; b < Mn; ++b) {
                        if (!movable[a] || !movable[b] || as[a] == as[b]) continue;
                        std::swap(as[a], as[b]);
                        const double f = costOf(as);
                        if (f + 1e-9 < best) { best = f; improved = true; } else std::swap(as[a], as[b]);
                    }
            }
            if (best + 0.15 < cur) {
                for (size_t m = 0; m < Mn; ++m) if (as[m] != matNode[m]) ++dynMoved;
                ++dynRebalances;
                matNode = as;
                nd[0].own.clear(); nd[1].own.clear();
                for (const DrawItem& d : allDraws) nd[matNode[d.material]].own.push_back(d);
            }
        }

        const FrameData fd = makeFrame(S, g_eye, g_yaw, g_pitch, sizeXZ, nLights);
        const F4 view = fd.view, proj = fd.proj, vp = fd.vp;
        const float* camv = fd.camv;
        const Cascade* casc = fd.casc;
        for (UINT i = 0; i < nNodes; ++i) std::memcpy(nd[i].cbMap + s * 512, &fd.fcb, sizeof(FrameCB));

        // ---------------- node 1: its objects, then pack and push to node 0 ----------------
        if (!single) {
            Node& n1 = nd[1];
            ID3D12GraphicsCommandList* cl = n1.cl[s];
            if (FAILED(n1.al[s]->Reset()) || FAILED(cl->Reset(n1.al[s], nullptr))) return 1;
            recordMain(n1, s, S, view, proj, vp, camv, casc, n1.cbBuf->GetGPUVirtualAddress() + s * 512, cl, S.gm);
            D3D12_RESOURCE_BARRIER b1[2] = {trans(n1.color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                            trans(n1.packed[s], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
            cl->ResourceBarrier(2, b1);
            ID3D12DescriptorHeap* heaps[] = {n1.srvHeap};
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetPipelineState(n1.p.pack);
            cl->SetComputeRootSignature(n1.p.packRs);
            const UINT pc[4] = {g_w, g_h, 0, 0};
            cl->SetComputeRoot32BitConstants(0, 4, pc, 0);
            cl->SetComputeRootDescriptorTable(1, n1.srvGpu(kSlotColor));
            cl->SetComputeRootDescriptorTable(2, n1.srvGpu(kSlotPacked + s));
            cl->Dispatch((g_w + 15) / 16, (g_h + 15) / 16, 1);
            D3D12_RESOURCE_BARRIER b2[2] = {trans(n1.packed[s], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
                                            trans(n1.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
            cl->ResourceBarrier(2, b2);
            cl->EndQuery(n1.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ + 5);
            cl->ResolveQueryData(n1.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ, 6, n1.qbuf, s * kQ * 8);
            cl->Close();
            ID3D12CommandList* ls[] = {cl};
            n1.q->ExecuteCommandLists(1, ls);
            n1.q->Signal(n1.fence, ++n1.fv);
            n1.fenceDone[s] = n1.fv;

            if (FAILED(n1.alC[s]->Reset()) || FAILED(n1.clC[s]->Reset(n1.alC[s], nullptr))) return 1;
            n1.clC[s]->CopyBufferRegion(nd[0].remote[s], 0, n1.packed[s], 0, static_cast<UINT64>(g_w) * g_h * 4);
            n1.clC[s]->Close();
            n1.qCopy->Wait(n1.fence, n1.fv);
            ID3D12CommandList* cls[] = {n1.clC[s]};
            n1.qCopy->ExecuteCommandLists(1, cls);
            n1.qCopy->Signal(n1.fCopy, ++n1.cv);
        }

        // ---------------- node 0: its objects, wait for node 1's push, merge by depth, present ----------------
        {
            Node& n0 = nd[0];
            ID3D12GraphicsCommandList* cl = n0.cl[s];
            if (FAILED(n0.al[s]->Reset()) || FAILED(cl->Reset(n0.al[s], nullptr))) return 1;
            recordMain(n0, s, S, view, proj, vp, camv, casc, n0.cbBuf->GetGPUVirtualAddress() + s * 512, cl, S.gm);
            if (!single) {
                const D3D12_RESOURCE_BARRIER b = trans(n0.color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                cl->ResourceBarrier(1, &b);
                cl->Close();
                ID3D12CommandList* lsA[] = {cl};
                n0.q->ExecuteCommandLists(1, lsA);
                n0.q->Wait(nd[1].fCopy, nd[1].cv);   // node 1's colour+depth has arrived in node 0's memory
                ID3D12GraphicsCommandList* c2 = n0.cl2[s];
                if (FAILED(n0.al2[s]->Reset()) || FAILED(c2->Reset(n0.al2[s], nullptr))) return 1;
                cl = c2;
                ID3D12DescriptorHeap* heaps[] = {n0.srvHeap};
                cl->SetDescriptorHeaps(1, heaps);
                cl->EndQuery(n0.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ + 5);   // start of the merge (after the wait)
                cl->SetPipelineState(n0.p.merge);
                cl->SetComputeRootSignature(n0.p.mergeRs);
                const UINT pc[4] = {g_w, g_h, 0, 0};
                cl->SetComputeRoot32BitConstants(0, 4, pc, 0);
                cl->SetComputeRootDescriptorTable(1, n0.srvGpu(kSlotColor));
                cl->SetComputeRootDescriptorTable(2, n0.srvGpu(kSlotRemote + s));
                cl->SetComputeRootDescriptorTable(3, n0.srvGpu(kSlotFinal));
                cl->Dispatch((g_w + 15) / 16, (g_h + 15) / 16, 1);
                cl->EndQuery(n0.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ + 6);
            }
            const bool capture = !shot.empty() && viewFrame == shotWarm + shotFrames;
            ID3D12Resource* srcImg = single ? n0.color : n0.finalTex;
            if (single) {
                const D3D12_RESOURCE_BARRIER b = trans(n0.color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
                cl->ResourceBarrier(1, &b);
            } else {
                const D3D12_RESOURCE_BARRIER b = trans(n0.finalTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                cl->ResourceBarrier(1, &b);
            }
            const D3D12_RESOURCE_BARRIER bd = trans(back[bb], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->ResourceBarrier(1, &bd);
            cl->CopyResource(back[bb], srcImg);
            if (capture) {
                const D3D12_RESOURCE_BARRIER bs = trans(back[bb], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                cl->ResourceBarrier(1, &bs);
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = rbFp;
                src.pResource = back[bb]; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
                cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                const D3D12_RESOURCE_BARRIER bp = trans(back[bb], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
                cl->ResourceBarrier(1, &bp);
            } else {
                const D3D12_RESOURCE_BARRIER bp = trans(back[bb], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
                cl->ResourceBarrier(1, &bp);
            }
            if (single) {
                const D3D12_RESOURCE_BARRIER b = trans(n0.color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ResourceBarrier(1, &b);
                cl->EndQuery(n0.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ + 5);
                cl->EndQuery(n0.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ + 6);
            } else {
                D3D12_RESOURCE_BARRIER b[2] = {trans(n0.finalTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                               trans(n0.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
                cl->ResourceBarrier(2, b);
            }
            cl->ResolveQueryData(n0.qh, D3D12_QUERY_TYPE_TIMESTAMP, s * kQ, 7, n0.qbuf, s * kQ * 8);
            cl->Close();
            ID3D12CommandList* ls[] = {cl};
            n0.q->ExecuteCommandLists(1, ls);
            swap->Present(shot.empty() ? 1 : 0, (shot.empty() || !tearing) ? 0 : DXGI_PRESENT_ALLOW_TEARING);
            n0.q->Signal(n0.fence, ++n0.fv);
            n0.fenceDone[s] = n0.fv;
        }
        ++frameNo;
        ++viewFrame;
        ++statFrames;

        if (!shot.empty()) {
            if (viewFrame == shotWarm) { for (UINT i = 0; i < nNodes; ++i) nd[i].flush(); shotStart = nowSec(); }
            if (viewFrame > shotWarm + shotFrames) {
                // the capture frame has been submitted: wait for everything, save the picture, go to the next view
                for (UINT i = 0; i < nNodes; ++i) nd[i].flush();
                const double secs = nowSec() - shotStart;
                shotSecsSum += secs;
                rep("[bench] view %d: %d frames in %.3f s = %.1f FPS (%.2f ms/frame)\n", viewNo + 1, shotFrames + 1, secs, (shotFrames + 1) / secs, secs * 1000.0 / (shotFrames + 1));
                void* p = nullptr;
                D3D12_RANGE rr{0, static_cast<SIZE_T>(rbTotal)};
                readback->Map(0, &rr, &p);
                std::vector<unsigned char> img(static_cast<size_t>(g_w) * g_h * 4);
                for (UINT y = 0; y < g_h; ++y) std::memcpy(&img[static_cast<size_t>(y) * g_w * 4], static_cast<unsigned char*>(p) + rbFp.Offset + static_cast<size_t>(y) * rbFp.Footprint.RowPitch, static_cast<size_t>(g_w) * 4);
                readback->Unmap(0, nullptr);
                for (size_t i = 3; i < img.size(); i += 4) img[i] = 255;
                std::string base = shot;
                if (base.size() > 4 && base.compare(base.size() - 4, 4, ".png") == 0) base.resize(base.size() - 4);
                const std::string file = base + "_" + std::to_string(viewNo + 1) + ".png";
                stbi_write_png(file.c_str(), static_cast<int>(g_w), static_cast<int>(g_h), 4, img.data(), static_cast<int>(g_w) * 4);
                rep("[shot] saved %s\n", file.c_str());
                ++viewNo;
                viewFrame = 0;
                for (UINT i = 0; i < kFrames; ++i) slotInfo[i] = {-1, -1};
                if (viewNo >= nViews) {
                    double totFps = 0;
                    (void)totFps;
                    for (int v = 0; v < 3; ++v) {
                        if (stgN[v] == 0) continue;
                        rep("[gpu ms] view %d node 0: shadow %.2f | pre-pass %.2f | culling %.2f | main %.2f | wait for node 1 %.2f | merge+copy %.2f\n", v + 1,
                            stg[0][v][0] / stgN[v], stg[0][v][1] / stgN[v], stg[0][v][2] / stgN[v], stg[0][v][3] / stgN[v], stg[0][v][4] / stgN[v], stg[0][v][5] / stgN[v]);
                        if (!single)
                            rep("[gpu ms] view %d node 1: shadow %.2f | pre-pass %.2f | culling %.2f | main %.2f | pack %.2f\n", v + 1,
                                stg[1][v][0] / stgN[v], stg[1][v][1] / stgN[v], stg[1][v][2] / stgN[v], stg[1][v][3] / stgN[v], stg[1][v][4] / stgN[v]);
                    }
                    const int frames = nViews * (shotFrames + 1);
                    rep("[bench] average over 3 views: %.1f FPS (%.2f ms/frame), %ux%u, %u lights, %s\n", frames / shotSecsSum, shotSecsSum * 1000.0 / frames, g_w, g_h, nLights,
                        single ? "ONE card" : (dynamic ? "TWO nodes, DYNAMIC balance" : "TWO nodes, static split"));
                    if (dynamic) rep("[dynamic] %lld rebalances in %d frames, %.2f materials moved per rebalance on average\n", dynRebalances, frames, dynRebalances ? static_cast<double>(dynMoved) / dynRebalances : 0.0);
                    done = true;
                }
            }
        } else if (t - statT >= 0.5) {
            const double fps = statFrames / (t - statT);
            UINT64 u0, b0, u1 = 0, b1 = 0;
            vramMB(0, u0, b0);
            if (!single) vramMB(1, u1, b1);
            wchar_t title[360];
            std::swprintf(title, 360, L"M2 %ls | %.1f FPS (%.1f ms) | main n0 %.1f / n1 %.1f ms | n0 waits %.1f ms, merge %.1f ms | VRAM n0 %llu MB, n1 %llu MB",
                          single ? L"ONE card" : L"TWO cards", fps, 1000.0 / std::max(fps, 0.001), last[0][3], last[1][3], last[0][4], last[0][5], static_cast<unsigned long long>(u0), static_cast<unsigned long long>(u1));
            SetWindowTextW(hwnd, title);
            statT = t;
            statFrames = 0;
        }
    }
    for (UINT i = 0; i < nNodes; ++i) nd[i].flush();
    if (g_rep) std::fclose(g_rep);
    return 0;
}
} // namespace

int main(int argc, char** argv) { return run(argc, argv); }
