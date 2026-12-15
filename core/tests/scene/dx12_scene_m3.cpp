// CrossFire Reborn: scene stage M3 (single card, node 0): a game-like load for the later two-card stages.
//   * 4-cascade shadow map for the sun (2048^2 per cascade, 3x3 hardware-PCF taps, normal-offset bias, texel-snapped cascades);
//   * Forward+: depth pre-pass, then a compute pass that culls N point lights into 16x16-pixel tiles, then the PBR forward
//     pass reads only the lights of its own tile (default 512 lights);
//   * GPU timestamps per stage (shadow / pre-pass / light culling / main pass).
// Everything runs on node 0 in one thread. This is the one-card baseline that M2 (split by material over two nodes) is
// compared against.
//
//   CrossFireDx12SceneM3.exe [--scene path\Sponza.gltf] [--size 1920x1080] [--lights N] [--shadow R] [--noshadow] [--brute] [--shot out.png]
//   Controls: hold right mouse button + move = look, W A S D = move, Space / C = up / down, Shift = fast, Esc = quit.
//   --brute : every pixel loops over ALL lights (no tiles); used to prove that the tiled result is the same picture.
//   --shot  : for each of 3 fixed camera views renders 30 warm-up + 240 timed frames without a frame limit, prints FPS and GPU
//             milliseconds per stage, saves out_1.png .. out_3.png and exits.
#include "scene_common.h"

namespace {

constexpr UINT kFrames = 3;
constexpr UINT kMaxTex = 128;
constexpr UINT kCasc = 4;
constexpr UINT kTileStride = 256;   // uints per tile: [0] = count, [1..255] = light indices
// descriptor heap layout
constexpr UINT kSlotShadow = 128, kSlotLights = 129, kSlotTilesSrv = 130, kSlotDepth = 131, kSlotLightsC = 132, kSlotTilesUav = 133, kHeapSlots = 140;
constexpr UINT kQ = 8;              // timestamp slots per frame

IDXGIFactory4* g_fac = nullptr;
IDXGIAdapter1* g_adapter = nullptr;
ID3D12Device* g_dev = nullptr;
ID3D12CommandQueue* g_q = nullptr;
ID3D12Fence* g_fence = nullptr;
HANDLE g_ev = nullptr;
UINT64 g_fv = 0;
UINT g_nodeCount = 1;
UINT g_w = 1920, g_h = 1080;

void waitFence(UINT64 v) {
    if (g_fence->GetCompletedValue() < v) {
        g_fence->SetEventOnCompletion(v, g_ev);
        WaitForSingleObject(g_ev, INFINITE);
    }
}
void flush() { g_q->Signal(g_fence, ++g_fv); waitFence(g_fv); }

ID3D12Resource* makeBuffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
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

D3D12_RESOURCE_BARRIER trans(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}

void featureReport() {
    DXGI_ADAPTER_DESC1 ad{};
    g_adapter->GetDesc1(&ad);
    char name[256];
    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
    rep("[device] %s, dedicated VRAM %llu MB, nodes (GetNodeCount) = %u\n", name, static_cast<unsigned long long>(ad.DedicatedVideoMemory >> 20), g_nodeCount);
    D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
    if (SUCCEEDED(g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))))
        rep("[feature] ResourceBindingTier = %d   TiledResourcesTier = %d   ResourceHeapTier = %d   CrossNodeSharingTier = %d\n",
            static_cast<int>(o.ResourceBindingTier), static_cast<int>(o.TiledResourcesTier), static_cast<int>(o.ResourceHeapTier), static_cast<int>(o.CrossNodeSharingTier));
}

bool initDevice() {
    CK(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&g_fac)));
    IDXGIAdapter1* first = nullptr;
    ID3D12Device* firstDev = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (g_fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        ID3D12Device* t = nullptr;
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&t)))) {
            if (t->GetNodeCount() >= 2) { g_dev = t; g_adapter = a; break; }
            if (!first) { first = a; firstDev = t; continue; }
            t->Release();
        }
        a->Release();
    }
    if (!g_dev) { g_dev = firstDev; g_adapter = first; }
    if (!g_dev) { std::printf("no D3D12 hardware adapter\n"); return false; }
    g_nodeCount = g_dev->GetNodeCount();
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.NodeMask = 1;
    CK(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_q)));
    CK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence)));
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return true;
}

// ------------------------------------------------------------------------------------------------ shaders
const char* kShader = R"(
cbuffer C0 : register(b0) {
    row_major float4x4 VP;
    float4 cam;
    float4 baseColor;
    float4 mrCutNs;      // metallic, roughness, alpha cutoff, normal scale
    uint4  texIdx;       // base colour, metallic-roughness, normal, occlusion (0xFFFFFFFF = none)
};
cbuffer C1 : register(b1) {
    float4 sunDir;       // xyz = direction towards the sun, w = 1 means "brute force over all lights"
    float4 sunColor; float4 skyColor; float4 groundColor;
    float4 params;       // x exposure, y light count, z shadow map size (0 = shadows off), w tiles in X
    float4 camFwd;
    float4 splits;       // far distance of each cascade
    float4 cascTexel;    // world size of one shadow texel per cascade
    row_major float4x4 cascVP[4];
};
Texture2D g_tex[128] : register(t0);
Texture2DArray<float> g_shadow : register(t128);
StructuredBuffer<float4> g_lights : register(t129);   // per light: [2i] position + radius, [2i+1] radiance
StructuredBuffer<uint> g_tiles : register(t130);      // per tile: [0] count, [1..] light indices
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
void PSDepth(VSDOut i) {   // alpha-mask materials only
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

    if (sunDir.w > 0.5) {   // brute force: all lights
        uint nl = (uint)params.y;
        for (uint li = 0; li < nl; ++li) Lo += pointLight(N, V, i.wp, diffuseColor, F0, rough, li);
    } else {
        uint2 tp = uint2(i.pos.xy) / 16;
        uint tbase = (tp.y * (uint)params.w + tp.x) * 256;
        uint cnt = g_tiles[tbase];
        for (uint k = 0; k < cnt; ++k) Lo += pointLight(N, V, i.wp, diffuseColor, F0, rough, g_tiles[tbase + 1 + k]);
    }
    float3 hemi = lerp(groundColor.rgb, skyColor.rgb, N.y * 0.5 + 0.5);
    float3 ambient = hemi * (diffuseColor + F0 * (1.0 - rough) * 0.25) * ao;
    float3 col = aces((Lo + ambient) * params.x);
    return float4(pow(col, 1.0 / 2.2), 1.0);
}
)";

const char* kCull = R"(
cbuffer C : register(b0) {
    row_major float4x4 View;
    float2 projScale;     // P00, P11
    float2 depthAB;       // linear distance = B / (depth + A)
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
    n[0] = normalize(cross(r00, r01));   // left
    n[1] = normalize(cross(r11, r10));   // right
    n[2] = normalize(cross(r10, r00));   // bottom
    n[3] = normalize(cross(r01, r11));   // top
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

ID3D12RootSignature* g_rs = nullptr;
ID3D12RootSignature* g_csRs = nullptr;
ID3D12PipelineState* g_psoMain[2] = {};       // [double sided]
ID3D12PipelineState* g_psoDepth[2][2] = {};   // [double sided][alpha mask]
ID3D12PipelineState* g_psoCull = nullptr;

bool makePipelines() {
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
    ID3DBlob *vsMain = nullptr, *psMain = nullptr, *vsDepth = nullptr, *psDepth = nullptr, *cs = nullptr;
    if (!build(kShader, "VSMain", "vs_5_1", &vsMain) || !build(kShader, "PSMain", "ps_5_1", &psMain) || !build(kShader, "VSDepth", "vs_5_1", &vsDepth) ||
        !build(kShader, "PSDepth", "ps_5_1", &psDepth) || !build(kCull, "main", "cs_5_0", &cs)) return false;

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
    CK(g_dev->CreateRootSignature(1, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&g_rs)));

    D3D12_INPUT_ELEMENT_DESC il[4]{};
    il[0] = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[1] = {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[2] = {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[3] = {"TANGENT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};

    auto gfx = [&](ID3DBlob* vs, ID3DBlob* ps, bool twoSided, bool colour, ID3D12PipelineState** out) -> bool {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_rs;
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        if (ps) pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xFFFFFFFFu;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = twoSided ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
        pd.RasterizerState.FrontCounterClockwise = TRUE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = colour ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_LESS;
        pd.InputLayout = {il, 4};
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = colour ? 1 : 0;
        if (colour) pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pd.SampleDesc.Count = 1;
        pd.NodeMask = 1;
        CK(g_dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(out)));
        return true;
    };
    for (int ds = 0; ds < 2; ++ds) {
        if (!gfx(vsMain, psMain, ds != 0, true, &g_psoMain[ds])) return false;
        if (!gfx(vsDepth, nullptr, ds != 0, false, &g_psoDepth[ds][0])) return false;
        if (!gfx(vsDepth, psDepth, ds != 0, false, &g_psoDepth[ds][1])) return false;
    }

    // compute root signature for the light culling pass
    D3D12_DESCRIPTOR_RANGE cr[2]{};
    cr[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    cr[0].NumDescriptors = 2;
    cr[0].BaseShaderRegister = 0;
    cr[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    cr[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    cr[1].NumDescriptors = 1;
    cr[1].BaseShaderRegister = 0;
    cr[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER cp[2]{};
    cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cp[0].Constants.ShaderRegister = 0;
    cp[0].Constants.Num32BitValues = 24;
    cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    cp[1].DescriptorTable.NumDescriptorRanges = 2;
    cp[1].DescriptorTable.pDescriptorRanges = cr;
    D3D12_ROOT_SIGNATURE_DESC csd{};
    csd.NumParameters = 2;
    csd.pParameters = cp;
    if (FAILED(D3D12SerializeRootSignature(&csd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr))) { std::printf("compute root signature: %s\n", rerr ? static_cast<const char*>(rerr->GetBufferPointer()) : "?"); return false; }
    CK(g_dev->CreateRootSignature(1, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&g_csRs)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = g_csRs;
    cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    cd.NodeMask = 1;
    CK(g_dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&g_psoCull)));
    return true;
}

bool uploadTexture(ID3D12CommandAllocator* al, ID3D12GraphicsCommandList* cl, const ImgData& d, bool srgb, ID3D12Resource*& out, UINT64& bytes) {
    const UINT n = static_cast<UINT>(d.mips.size());
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = static_cast<UINT64>(d.w); td.Height = static_cast<UINT>(d.h); td.DepthOrArraySize = 1; td.MipLevels = static_cast<UINT16>(n);
    td.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    CK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&out)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16]{};
    UINT rows[16]{};
    UINT64 rowSize[16]{}, total = 0;
    g_dev->GetCopyableFootprints(&td, 0, n, 0, fp, rows, rowSize, &total);
    ID3D12Resource* up = makeBuffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!up) { std::printf("upload buffer failed (%llu bytes)\n", static_cast<unsigned long long>(total)); return false; }
    unsigned char* p = nullptr;
    D3D12_RANGE none{0, 0};
    CK(up->Map(0, &none, reinterpret_cast<void**>(&p)));
    for (UINT m = 0; m < n; ++m)
        for (UINT r = 0; r < rows[m]; ++r)
            std::memcpy(p + fp[m].Offset + static_cast<size_t>(r) * fp[m].Footprint.RowPitch, &d.mips[m][static_cast<size_t>(r) * d.mw[m] * 4], static_cast<size_t>(d.mw[m]) * 4);
    up->Unmap(0, nullptr);
    CK(al->Reset());
    CK(cl->Reset(al, nullptr));
    for (UINT m = 0; m < n; ++m) {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = out; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = m;
        src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp[m];
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    const D3D12_RESOURCE_BARRIER b = trans(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cl->ResourceBarrier(1, &b);
    CK(cl->Close());
    ID3D12CommandList* lists[] = {cl};
    g_q->ExecuteCommandLists(1, lists);
    flush();
    up->Release();
    UINT64 sum = 0;
    for (UINT m = 0; m < n; ++m) sum += static_cast<UINT64>(d.mw[m]) * d.mh[m] * 4;
    bytes = sum;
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

V3 forwardDir() { return {std::cos(g_pitch) * std::cos(g_yaw), std::sin(g_pitch), std::cos(g_pitch) * std::sin(g_yaw)}; }

struct View { V3 eye; float yaw, pitch; };
struct DrawConsts { float baseColor[4]; float mrCutNs[4]; UINT tex[4]; };
struct FrameCB {
    float sunDir[4], sunColor[4], sky[4], ground[4], params[4], camFwd[4], splits[4], cascTexel[4];
    float cascVP[kCasc][16];
};
struct CullConsts { float view[16]; float projScale[2]; float depthAB[2]; UINT screen[2]; UINT tilesX; UINT nLights; };
struct SlotInfo { int view = -1; int frame = -1; };

int run(int argc, char** argv) {
    std::string scenePath, shot;
    UINT nLights = 512, shadowRes = 2048;
    bool noShadow = false, brute = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--scene") && i + 1 < argc) scenePath = argv[++i];
        else if (!std::strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
        else if (!std::strcmp(argv[i], "--size") && i + 1 < argc) { unsigned w = 0, h = 0; if (std::sscanf(argv[++i], "%ux%u", &w, &h) == 2 && w >= 320 && h >= 200) { g_w = w; g_h = h; } }
        else if (!std::strcmp(argv[i], "--lights") && i + 1 < argc) nLights = static_cast<UINT>(std::clamp(std::atoi(argv[++i]), 0, 4096));
        else if (!std::strcmp(argv[i], "--shadow") && i + 1 < argc) shadowRes = static_cast<UINT>(std::clamp(std::atoi(argv[++i]), 256, 4096));
        else if (!std::strcmp(argv[i], "--noshadow")) noShadow = true;
        else if (!std::strcmp(argv[i], "--brute")) brute = true;
    }
    if (scenePath.empty()) {
        const std::string e = exeDir();
        for (const std::string& c : {e + "assets\\sponza\\Sponza.gltf", e + "..\\assets\\sponza\\Sponza.gltf", std::string("assets\\sponza\\Sponza.gltf")})
            if (fileExists(c)) { scenePath = c; break; }
    }
    if (scenePath.empty()) { std::printf("Sponza.gltf not found. Pass --scene path\\Sponza.gltf\n"); return 1; }

    g_rep = std::fopen((exeDir() + "dx12_scene_m3_report.txt").c_str(), "w");
    rep("CrossFire Reborn: scene stage M3 (single card, node 0), %ux%u, %u lights, shadows %s (%u^2 x %u cascades)%s\n", g_w, g_h, nLights,
        noShadow ? "OFF" : "on", shadowRes, kCasc, brute ? ", BRUTE FORCE lights" : "");

    SceneData sc;
    double t0 = nowSec();
    if (!loadScene(scenePath, sc)) return 1;
    rep("[scene] geometry loaded in %.2f s\n", nowSec() - t0);
    auto drawKey = [&](const DrawItem& d) { const MaterialInfo& m = sc.mats[d.material]; return m.doubleSided * 2 + (m.alphaMode == 1 ? 1 : 0); };
    std::stable_sort(sc.draws.begin(), sc.draws.end(), [&](const DrawItem& a, const DrawItem& b) { return drawKey(a) < drawKey(b); });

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

    if (!initDevice()) return 1;
    featureReport();
    if (!makePipelines()) return 1;

    // ---- window + swap chain ----
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"CfrSceneM3";
    RegisterClassExW(&wc);
    const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX;
    RECT rc{0, 0, static_cast<LONG>(g_w), static_cast<LONG>(g_h)};
    AdjustWindowRect(&rc, style, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CrossFire Reborn: scene M3", style, 20, 10, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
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
    if (FAILED(g_fac->CreateSwapChainForHwnd(g_q, hwnd, &sd, nullptr, nullptr, &sc1))) { std::printf("swap chain failed\n"); return 1; }
    IDXGISwapChain3* swap = nullptr;
    if (FAILED(sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swap)))) return 1;
    g_fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    ID3D12DescriptorHeap *rtvHeap = nullptr, *dsvHeap = nullptr, *srvHeap = nullptr;
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = kFrames; hd.NodeMask = 1;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtvHeap)))) return 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1 + kCasc;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&dsvHeap)))) return 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kHeapSlots; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&srvHeap)))) return 1;
    }
    const UINT rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT dsvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const UINT srvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto srvCpu = [&](UINT slot) { D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(slot) * srvInc; return h; };
    auto dsvCpu = [&](UINT slot) { D3D12_CPU_DESCRIPTOR_HANDLE h = dsvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(slot) * dsvInc; return h; };

    ID3D12Resource* back[kFrames] = {};
    for (UINT i = 0; i < kFrames; ++i) {
        if (FAILED(swap->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&back[i])))) return 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(i) * rtvInc;
        g_dev->CreateRenderTargetView(back[i], nullptr, h);
    }

    // ---- main depth (typeless: DSV for rendering, SRV for the culling pass) and the cascaded shadow map ----
    ID3D12Resource *depth = nullptr, *shadow = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = g_w; td.Height = g_h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R32_TYPELESS; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT; cv.DepthStencil.Depth = 1.0f;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&depth)))) { std::printf("depth buffer failed\n"); return 1; }
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        g_dev->CreateDepthStencilView(depth, &dv, dsvCpu(0));
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(depth, &sv, srvCpu(kSlotDepth));

        td.Width = shadowRes; td.Height = shadowRes; td.DepthOrArraySize = kCasc;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&shadow)))) { std::printf("shadow map failed\n"); return 1; }
        for (UINT c = 0; c < kCasc; ++c) {
            D3D12_DEPTH_STENCIL_VIEW_DESC sdv{};
            sdv.Format = DXGI_FORMAT_D32_FLOAT; sdv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            sdv.Texture2DArray.FirstArraySlice = c; sdv.Texture2DArray.ArraySize = 1;
            g_dev->CreateDepthStencilView(shadow, &sdv, dsvCpu(1 + c));
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC ssv{};
        ssv.Format = DXGI_FORMAT_R32_FLOAT; ssv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        ssv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        ssv.Texture2DArray.MipLevels = 1; ssv.Texture2DArray.ArraySize = kCasc;
        g_dev->CreateShaderResourceView(shadow, &ssv, srvCpu(kSlotShadow));
    }

    ID3D12CommandAllocator* al[kFrames] = {};
    for (UINT i = 0; i < kFrames; ++i)
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&al[i])))) return 1;
    ID3D12GraphicsCommandList* cl = nullptr;
    if (FAILED(g_dev->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl)))) return 1;
    cl->Close();

    // ---- geometry upload ----
    const UINT64 vbBytes = sc.verts.size() * sizeof(Vertex), ibBytes = sc.idx.size() * sizeof(uint32_t);
    ID3D12Resource* vb = makeBuffer(D3D12_HEAP_TYPE_DEFAULT, vbBytes, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* ib = makeBuffer(D3D12_HEAP_TYPE_DEFAULT, ibBytes, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* up = makeBuffer(D3D12_HEAP_TYPE_UPLOAD, vbBytes + ibBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!vb || !ib || !up) { std::printf("geometry buffers failed\n"); return 1; }
    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        up->Map(0, &none, &p);
        std::memcpy(p, sc.verts.data(), vbBytes);
        std::memcpy(static_cast<char*>(p) + vbBytes, sc.idx.data(), ibBytes);
        up->Unmap(0, nullptr);
        al[0]->Reset();
        cl->Reset(al[0], nullptr);
        cl->CopyBufferRegion(vb, 0, up, 0, vbBytes);
        cl->CopyBufferRegion(ib, 0, up, vbBytes, ibBytes);
        D3D12_RESOURCE_BARRIER b[2] = {trans(vb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER), trans(ib, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER)};
        cl->ResourceBarrier(2, b);
        cl->Close();
        ID3D12CommandList* lists[] = {cl};
        g_q->ExecuteCommandLists(1, lists);
        flush();
        up->Release();
    }
    D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), static_cast<UINT>(vbBytes), sizeof(Vertex)};
    D3D12_INDEX_BUFFER_VIEW ibv{ib->GetGPUVirtualAddress(), static_cast<UINT>(ibBytes), DXGI_FORMAT_R32_UINT};
    rep("[gpu] vertex buffer %.1f MB, index buffer %.1f MB\n", vbBytes / 1048576.0, ibBytes / 1048576.0);

    // ---- texture upload + descriptors (slot = image index) ----
    t0 = nowSec();
    std::vector<ID3D12Resource*> texRes(sc.imgPath.size(), nullptr);
    UINT64 texGpuBytes = 0;
    {
        ID3D12CommandAllocator* upAl = nullptr;
        ID3D12GraphicsCommandList* upCl = nullptr;
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&upAl)))) return 1;
        if (FAILED(g_dev->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_DIRECT, upAl, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&upCl)))) return 1;
        upCl->Close();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        for (UINT s = 0; s < kMaxTex; ++s) {
            sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sv.Texture2D.MipLevels = 1;
            g_dev->CreateShaderResourceView(nullptr, &sv, srvCpu(s));
        }
        for (size_t i : todo) {
            UINT64 bytes = 0;
            if (!uploadTexture(upAl, upCl, imgs[i], sc.imgSrgb[i] != 0, texRes[i], bytes)) return 1;
            texGpuBytes += bytes;
            sv.Format = sc.imgSrgb[i] ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
            sv.Texture2D.MipLevels = static_cast<UINT>(imgs[i].mips.size());
            g_dev->CreateShaderResourceView(texRes[i], &sv, srvCpu(static_cast<UINT>(i)));
            imgs[i].mips.clear();
            imgs[i].mips.shrink_to_fit();
        }
    }
    rep("[textures] uploaded to node 0 in %.2f s: %.0f MB of texture memory (RGBA8 with mips)\n", nowSec() - t0, texGpuBytes / 1048576.0);

    // ---- per-material constants ----
    std::vector<DrawConsts> gm(sc.mats.size());
    for (size_t i = 0; i < sc.mats.size(); ++i) {
        const MaterialInfo& m = sc.mats[i];
        std::memcpy(gm[i].baseColor, m.color, 16);
        gm[i].mrCutNs[0] = m.metallic; gm[i].mrCutNs[1] = m.roughness; gm[i].mrCutNs[2] = m.cutoff; gm[i].mrCutNs[3] = m.normalScale;
        for (int k = 0; k < 4; ++k) gm[i].tex[k] = m.tex[k] < 0 ? 0xFFFFFFFFu : static_cast<UINT>(m.tex[k]);
    }

    // ---- lights (deterministic pseudo-random set) and the tile list buffer ----
    const float ex = sc.bmax[0] - sc.bmin[0], ey = sc.bmax[1] - sc.bmin[1], ez = sc.bmax[2] - sc.bmin[2];
    const float cx = (sc.bmin[0] + sc.bmax[0]) * 0.5f, cz = (sc.bmin[2] + sc.bmax[2]) * 0.5f;
    const float sizeXZ = std::max(ex, ez);
    const UINT tilesX = (g_w + 15) / 16, tilesY = (g_h + 15) / 16;
    const UINT lightCount = std::max(1u, nLights);
    {
        ID3D12Resource* lightBuf = makeBuffer(D3D12_HEAP_TYPE_UPLOAD, static_cast<UINT64>(lightCount) * 32, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!lightBuf) return 1;
        std::vector<float> ld(static_cast<size_t>(lightCount) * 8, 0.0f);
        uint32_t seed = 12345u;
        auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 16777216.0f; };
        const float radius = std::max(3.0f, sizeXZ * 0.15f);
        const float scale = 700.0f / static_cast<float>(lightCount) + 0.6f;
        for (UINT i = 0; i < nLights; ++i) {
            float* l = &ld[static_cast<size_t>(i) * 8];
            l[0] = sc.bmin[0] + 0.5f + rnd() * (ex - 1.0f);
            l[1] = sc.bmin[1] + 0.3f + rnd() * (ey * 0.7f);
            l[2] = sc.bmin[2] + 0.5f + rnd() * (ez - 1.0f);
            l[3] = radius * (0.7f + 0.6f * rnd());
            float rgb[3];
            hsv(rnd(), 0.55f, 1.0f, rgb);
            l[4] = rgb[0] * scale; l[5] = rgb[1] * scale; l[6] = rgb[2] * scale;
        }
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        lightBuf->Map(0, &none, &p);
        std::memcpy(p, ld.data(), ld.size() * sizeof(float));
        lightBuf->Unmap(0, nullptr);
        D3D12_SHADER_RESOURCE_VIEW_DESC lv{};
        lv.Format = DXGI_FORMAT_UNKNOWN; lv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        lv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        lv.Buffer.NumElements = lightCount * 2; lv.Buffer.StructureByteStride = 16;
        g_dev->CreateShaderResourceView(lightBuf, &lv, srvCpu(kSlotLights));
        g_dev->CreateShaderResourceView(lightBuf, &lv, srvCpu(kSlotLightsC));
    }
    const UINT64 tileElems = static_cast<UINT64>(tilesX) * tilesY * kTileStride;
    ID3D12Resource* tiles = makeBuffer(D3D12_HEAP_TYPE_DEFAULT, tileElems * 4, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!tiles) { std::printf("tile buffer failed\n"); return 1; }
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC tv{};
        tv.Format = DXGI_FORMAT_UNKNOWN; tv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        tv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        tv.Buffer.NumElements = static_cast<UINT>(tileElems); tv.Buffer.StructureByteStride = 4;
        g_dev->CreateShaderResourceView(tiles, &tv, srvCpu(kSlotTilesSrv));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_UNKNOWN; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = static_cast<UINT>(tileElems); uv.Buffer.StructureByteStride = 4;
        g_dev->CreateUnorderedAccessView(tiles, nullptr, &uv, srvCpu(kSlotTilesUav));
    }
    rep("[lights] %u point lights, %ux%u tiles of 16x16 pixels (%.1f MB of tile lists), shadow map %.0f MB\n", lightCount, tilesX, tilesY, tileElems * 4 / 1048576.0,
        noShadow ? 0.0 : static_cast<double>(shadowRes) * shadowRes * 4 * kCasc / 1048576.0);

    // ---- per-frame constants, timestamps ----
    ID3D12Resource* cbBuf = makeBuffer(D3D12_HEAP_TYPE_UPLOAD, 512 * kFrames, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!cbBuf) return 1;
    unsigned char* cbMap = nullptr;
    {
        D3D12_RANGE none{0, 0};
        cbBuf->Map(0, &none, reinterpret_cast<void**>(&cbMap));
    }
    ID3D12QueryHeap* qh = nullptr;
    {
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = kQ * kFrames; qd.NodeMask = 1;
        if (FAILED(g_dev->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&qh)))) { std::printf("query heap failed\n"); return 1; }
    }
    ID3D12Resource* qbuf = makeBuffer(D3D12_HEAP_TYPE_READBACK, kQ * kFrames * 8, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!qbuf) return 1;
    UINT64 tsFreq = 1;
    g_q->GetTimestampFrequency(&tsFreq);

    const float zFar = sizeXZ * 4.0f, zNear = std::max(0.02f, sizeXZ * 0.0005f);
    const float moveSpeed = sizeXZ * 0.08f;
    const float fovY = 1.0471976f;
    const float aspect = static_cast<float>(g_w) / static_cast<float>(g_h);
    const V3 sun = norm({0.35f, 0.85f, 0.30f});
    const float splitsArr[5] = {zNear, sizeXZ * 0.14f, sizeXZ * 0.35f, sizeXZ * 0.8f, sizeXZ * 1.8f};
    const View views[3] = {
        {{sc.bmin[0] + ex * 0.12f, sc.bmin[1] + ey * 0.12f, cz}, 0.0f, 0.0f},
        {{cx, sc.bmin[1] + ey * 0.45f, cz - ez * 0.10f}, 1.5707963f, -0.12f},
        {{sc.bmax[0] - ex * 0.12f, sc.bmin[1] + ey * 0.16f, cz + ez * 0.18f}, 3.1415926f + 0.25f, 0.02f}
    };
    g_eye = views[0].eye; g_yaw = 0; g_pitch = 0;

    IDXGIAdapter3* ad3 = nullptr;
    g_adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3));
    if (ad3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
        ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi);
        rep("[gpu] video memory in use on node 0 after loading: %llu MB (budget %llu MB)\n", static_cast<unsigned long long>(mi.CurrentUsage >> 20), static_cast<unsigned long long>(mi.Budget >> 20));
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
        readback = makeBuffer(D3D12_HEAP_TYPE_READBACK, rbTotal, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!readback) { std::printf("readback buffer failed\n"); return 1; }
    }

    UINT64 frameFence[kFrames] = {};
    SlotInfo slotInfo[kFrames];
    const int shotWarm = 30, shotFrames = 240;
    int viewNo = 0, viewFrame = 0;
    double lastT = nowSec(), statT = lastT, shotStart = 0, shotSecsSum = 0;
    int statFrames = 0;
    double stage[4] = {0, 0, 0, 0}, stageView[3][4] = {};
    int stageN[3] = {0, 0, 0};
    double lastStage[4] = {0, 0, 0, 0};
    bool done = false;
    const bool shadowsOn = !noShadow;

    while (g_running && !done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (!g_running) break;
        const double t = nowSec();
        const float dt = static_cast<float>(std::min(0.1, t - lastT));
        lastT = t;

        if (!shot.empty()) {
            g_eye = views[viewNo].eye; g_yaw = views[viewNo].yaw; g_pitch = views[viewNo].pitch;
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

        const UINT bi = swap->GetCurrentBackBufferIndex();
        waitFence(frameFence[bi]);

        // read the GPU timestamps of the frame that used this slot before
        if (slotInfo[bi].view >= -1 && slotInfo[bi].frame >= 0) {
            UINT64* ts = nullptr;
            D3D12_RANGE rr{static_cast<SIZE_T>(bi * kQ * 8), static_cast<SIZE_T>((bi * kQ + 5) * 8)};
            if (SUCCEEDED(qbuf->Map(0, &rr, reinterpret_cast<void**>(&ts)))) {
                const UINT64* q = ts + bi * kQ;
                double ms[4];
                for (int k = 0; k < 4; ++k) ms[k] = static_cast<double>(q[k + 1] - q[k]) * 1000.0 / static_cast<double>(tsFreq);
                qbuf->Unmap(0, nullptr);
                for (int k = 0; k < 4; ++k) lastStage[k] = ms[k];
                if (!shot.empty() && slotInfo[bi].view >= 0 && slotInfo[bi].frame >= shotWarm && slotInfo[bi].frame < shotWarm + shotFrames) {
                    for (int k = 0; k < 4; ++k) stageView[slotInfo[bi].view][k] += ms[k];
                    ++stageN[slotInfo[bi].view];
                }
            }
        }
        slotInfo[bi] = {shot.empty() ? 0 : viewNo, viewFrame};

        al[bi]->Reset();
        cl->Reset(al[bi], g_psoMain[0]);

        const F4 view = lookToRH(g_eye, forwardDir(), {0, 1, 0});
        const F4 proj = perspectiveRH(fovY, aspect, zNear, zFar);
        const F4 vp = f4Mul(view, proj);
        const float camv[4] = {g_eye.x, g_eye.y, g_eye.z, 0.0f};

        Cascade casc[kCasc];
        computeCascades(g_eye, forwardDir(), sun, fovY, aspect, splitsArr, static_cast<int>(shadowRes), sizeXZ * 1.5f, casc);

        // per-frame constant buffer (one 512-byte slot per frame in flight)
        FrameCB fcb{};
        fcb.sunDir[0] = sun.x; fcb.sunDir[1] = sun.y; fcb.sunDir[2] = sun.z; fcb.sunDir[3] = brute ? 1.0f : 0.0f;
        fcb.sunColor[0] = 7.5f; fcb.sunColor[1] = 7.0f; fcb.sunColor[2] = 6.2f;
        fcb.sky[0] = 0.75f; fcb.sky[1] = 0.85f; fcb.sky[2] = 1.05f;
        fcb.ground[0] = 0.30f; fcb.ground[1] = 0.27f; fcb.ground[2] = 0.23f;
        fcb.params[0] = 0.9f; fcb.params[1] = static_cast<float>(lightCount); fcb.params[2] = shadowsOn ? static_cast<float>(shadowRes) : 0.0f; fcb.params[3] = static_cast<float>(tilesX);
        const V3 fwdv = forwardDir();
        fcb.camFwd[0] = fwdv.x; fcb.camFwd[1] = fwdv.y; fcb.camFwd[2] = fwdv.z;
        for (UINT c = 0; c < kCasc; ++c) {
            fcb.splits[c] = splitsArr[c + 1];
            fcb.cascTexel[c] = casc[c].texel;
            std::memcpy(fcb.cascVP[c], &casc[c].vp.m[0][0], 64);
        }
        std::memcpy(cbMap + bi * 512, &fcb, sizeof(fcb));
        const D3D12_GPU_VIRTUAL_ADDRESS cbAddr = cbBuf->GetGPUVirtualAddress() + bi * 512;

        auto setQuery = [&](UINT k) { cl->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, bi * kQ + k); };
        ID3D12DescriptorHeap* heaps[] = {srvHeap};

        auto drawDepth = [&]() {
            int cur = -1;
            for (const DrawItem& d : sc.draws) {
                const MaterialInfo& m = sc.mats[d.material];
                const int ds = m.doubleSided, mk = m.alphaMode == 1 ? 1 : 0;
                if (ds * 2 + mk != cur) { cl->SetPipelineState(g_psoDepth[ds][mk]); cur = ds * 2 + mk; }
                if (mk) cl->SetGraphicsRoot32BitConstants(0, 12, &gm[d.material], 20);
                cl->DrawIndexedInstanced(d.indexCount, 1, d.startIndex, d.baseVertex, 0);
            }
        };

        setQuery(0);
        // ---- 1. cascaded shadow map ----
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootSignature(g_rs);
        cl->SetGraphicsRootDescriptorTable(1, srvHeap->GetGPUDescriptorHandleForHeapStart());
        cl->SetGraphicsRootConstantBufferView(2, cbAddr);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->IASetVertexBuffers(0, 1, &vbv);
        cl->IASetIndexBuffer(&ibv);
        if (shadowsOn) {
            const D3D12_RESOURCE_BARRIER b0 = trans(shadow, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            cl->ResourceBarrier(1, &b0);
            const D3D12_VIEWPORT svp{0, 0, static_cast<float>(shadowRes), static_cast<float>(shadowRes), 0.0f, 1.0f};
            const D3D12_RECT srect{0, 0, static_cast<LONG>(shadowRes), static_cast<LONG>(shadowRes)};
            cl->RSSetViewports(1, &svp);
            cl->RSSetScissorRects(1, &srect);
            for (UINT c = 0; c < kCasc; ++c) {
                const D3D12_CPU_DESCRIPTOR_HANDLE dh = dsvCpu(1 + c);
                cl->OMSetRenderTargets(0, nullptr, FALSE, &dh);
                cl->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                cl->SetGraphicsRoot32BitConstants(0, 16, &casc[c].vp.m[0][0], 0);
                drawDepth();
            }
            const D3D12_RESOURCE_BARRIER b1 = trans(shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b1);
        }
        setQuery(1);

        // ---- 2. depth pre-pass from the camera ----
        const D3D12_VIEWPORT vpt{0, 0, static_cast<float>(g_w), static_cast<float>(g_h), 0.0f, 1.0f};
        const D3D12_RECT sr{0, 0, static_cast<LONG>(g_w), static_cast<LONG>(g_h)};
        cl->RSSetViewports(1, &vpt);
        cl->RSSetScissorRects(1, &sr);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvCpu(0);
        cl->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        cl->SetGraphicsRoot32BitConstants(0, 16, &vp.m[0][0], 0);
        drawDepth();
        setQuery(2);

        // ---- 3. light culling into tiles (compute) ----
        if (!brute) {
            D3D12_RESOURCE_BARRIER cb[2] = {trans(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                            trans(tiles, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
            cl->ResourceBarrier(2, cb);
            CullConsts cc{};
            std::memcpy(cc.view, &view.m[0][0], 64);
            cc.projScale[0] = proj.m[0][0]; cc.projScale[1] = proj.m[1][1];
            cc.depthAB[0] = zFar / (zNear - zFar); cc.depthAB[1] = zNear * zFar / (zNear - zFar);
            cc.screen[0] = g_w; cc.screen[1] = g_h; cc.tilesX = tilesX; cc.nLights = lightCount;
            cl->SetPipelineState(g_psoCull);
            cl->SetComputeRootSignature(g_csRs);
            D3D12_GPU_DESCRIPTOR_HANDLE gh = srvHeap->GetGPUDescriptorHandleForHeapStart();
            gh.ptr += static_cast<UINT64>(kSlotDepth) * srvInc;
            cl->SetComputeRoot32BitConstants(0, 24, &cc, 0);
            cl->SetComputeRootDescriptorTable(1, gh);
            cl->Dispatch(tilesX, tilesY, 1);
            D3D12_RESOURCE_BARRIER ca[2] = {trans(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                                            trans(tiles, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
            cl->ResourceBarrier(2, ca);
        }
        setQuery(3);

        // ---- 4. main PBR pass ----
        const D3D12_RESOURCE_BARRIER toRt = trans(back[bi], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->ResourceBarrier(1, &toRt);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(bi) * rtvInc;
        const float clear[4] = {0.45f, 0.62f, 0.85f, 1.0f};
        cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
        cl->SetGraphicsRootSignature(g_rs);
        cl->SetGraphicsRootDescriptorTable(1, srvHeap->GetGPUDescriptorHandleForHeapStart());
        cl->SetGraphicsRootConstantBufferView(2, cbAddr);
        cl->SetGraphicsRoot32BitConstants(0, 16, &vp.m[0][0], 0);
        cl->SetGraphicsRoot32BitConstants(0, 4, camv, 16);
        {
            int cur = -1;
            for (const DrawItem& d : sc.draws) {
                const int ds = sc.mats[d.material].doubleSided;
                if (ds != cur) { cl->SetPipelineState(g_psoMain[ds]); cur = ds; }
                cl->SetGraphicsRoot32BitConstants(0, 12, &gm[d.material], 20);
                cl->DrawIndexedInstanced(d.indexCount, 1, d.startIndex, d.baseVertex, 0);
            }
        }
        setQuery(4);
        cl->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, bi * kQ, 5, qbuf, bi * kQ * 8);

        const bool capture = !shot.empty() && viewFrame == shotWarm + shotFrames;
        D3D12_RESOURCE_BARRIER endB = trans(back[bi], D3D12_RESOURCE_STATE_RENDER_TARGET, capture ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_PRESENT);
        cl->ResourceBarrier(1, &endB);
        if (capture) {
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = rbFp;
            src.pResource = back[bi]; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            const D3D12_RESOURCE_BARRIER back2 = trans(back[bi], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
            cl->ResourceBarrier(1, &back2);
        }
        cl->Close();
        ID3D12CommandList* lists[] = {cl};
        g_q->ExecuteCommandLists(1, lists);
        swap->Present(shot.empty() ? 1 : 0, (shot.empty() || !tearing) ? 0 : DXGI_PRESENT_ALLOW_TEARING);
        g_q->Signal(g_fence, ++g_fv);
        frameFence[bi] = g_fv;
        ++viewFrame;
        ++statFrames;

        if (!shot.empty()) {
            if (viewFrame == shotWarm) { flush(); shotStart = nowSec(); }
            if (capture) {
                flush();
                const double secs = nowSec() - shotStart;
                shotSecsSum += secs;
                // the last frames of this view have not been read back yet: read them now
                rep("[bench] view %d: %d frames in %.3f s = %.1f FPS (%.2f ms/frame)\n", viewNo + 1, shotFrames, secs, shotFrames / secs, secs * 1000.0 / shotFrames);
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
                for (UINT i = 0; i < kFrames; ++i) slotInfo[i] = {-1, -1};   // frames of the finished view are not attributed to the next one
                if (viewNo >= 3) {
                    double sum[4] = {0, 0, 0, 0};
                    int n = 0;
                    for (int v = 0; v < 3; ++v) {
                        if (stageN[v] > 0) rep("[gpu ms] view %d: shadow %.2f | pre-pass %.2f | light culling %.2f | main pass %.2f | total %.2f  (%d frames)\n", v + 1,
                                               stageView[v][0] / stageN[v], stageView[v][1] / stageN[v], stageView[v][2] / stageN[v], stageView[v][3] / stageN[v],
                                               (stageView[v][0] + stageView[v][1] + stageView[v][2] + stageView[v][3]) / stageN[v], stageN[v]);
                        for (int k = 0; k < 4; ++k) sum[k] += stageView[v][k];
                        n += stageN[v];
                    }
                    if (n > 0) rep("[gpu ms] average: shadow %.2f | pre-pass %.2f | light culling %.2f | main pass %.2f | total %.2f\n", sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, (sum[0] + sum[1] + sum[2] + sum[3]) / n);
                    rep("[bench] average over 3 views: %.1f FPS (%.2f ms/frame), %zu draws, %.2f M triangles, %ux%u, %u lights%s, shadows %s\n",
                        3.0 * shotFrames / shotSecsSum, shotSecsSum * 1000.0 / (3.0 * shotFrames), sc.draws.size(), sc.tris / 1.0e6, g_w, g_h, lightCount, brute ? " (brute force)" : " (tiled)", noShadow ? "off" : "on");
                    done = true;
                }
            }
        } else if (t - statT >= 0.5) {
            DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
            if (ad3) ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi);
            const double fps = statFrames / (t - statT);
            wchar_t title[320];
            std::swprintf(title, 320, L"M3 | %.1f FPS (%.1f ms) | GPU ms: shadow %.1f pre %.1f cull %.1f main %.1f | %u lights | VRAM %llu/%llu MB",
                          fps, 1000.0 / std::max(fps, 0.001), lastStage[0], lastStage[1], lastStage[2], lastStage[3], lightCount,
                          static_cast<unsigned long long>(mi.CurrentUsage >> 20), static_cast<unsigned long long>(mi.Budget >> 20));
            SetWindowTextW(hwnd, title);
            statT = t;
            statFrames = 0;
        }
    }
    flush();
    if (g_rep) std::fclose(g_rep);
    return 0;
}
} // namespace

int main(int argc, char** argv) { return run(argc, argv); }
