// CrossFire Reborn: scene stage M0 (single card, node 0).
// A real glTF 2.0 scene (Sponza) drawn with a classic rasterization pipeline: vertex/index buffers, depth test,
// per-material tint, free camera. No textures yet (stage M1) and no second node yet (stage M2).
// It also reports what the driver really supports (ResourceBindingTier etc.) on this machine, including the
// linked-adapter case (GetNodeCount() == 2).
//
//   CrossFireDx12SceneM0.exe [--scene path\Sponza.gltf] [--size 1280x720] [--shot out.png]
//   Controls: hold right mouse button + move = look, W A S D = move, Space / C = up / down, Shift = fast, Esc = quit.
//   --shot: renders 240 frames without a frame limit, prints the average FPS, saves a screenshot and exits.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>

#define TINYGLTF_IMPLEMENTATION
#define TINYGLTF_NO_STB_IMAGE
#define TINYGLTF_NO_STB_IMAGE_WRITE
#define TINYGLTF_NO_EXTERNAL_IMAGE
#include "tiny_gltf.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

// ------------------------------------------------------------------------------------------------ small helpers
FILE* g_rep = nullptr;
void rep(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    std::vprintf(fmt, a);
    va_end(a);
    if (g_rep) {
        va_start(a, fmt);
        std::vfprintf(g_rep, fmt, a);
        va_end(a);
    }
}
void fail(const char* what, HRESULT h, int line) { std::printf("FAILED %s -> 0x%08lx (line %d)\n", what, static_cast<unsigned long>(h), line); }
#define CK(x) do { HRESULT h_ = (x); if (FAILED(h_)) { fail(#x, h_, __LINE__); return false; } } while (0)

// ------------------------------------------------------------------------------------------------ scene data
struct Vertex { float p[3]; float n[3]; float uv[2]; };
struct DrawItem { UINT indexCount; UINT startIndex; INT baseVertex; int material; };
struct MaterialInfo { float color[4]; int baseTex; int alphaMode; std::string name; };   // alphaMode 0 opaque, 1 mask, 2 blend
struct SceneData {
    std::vector<Vertex> verts;
    std::vector<uint32_t> idx;
    std::vector<DrawItem> draws;
    std::vector<MaterialInfo> mats;
    float bmin[3] = {1e30f, 1e30f, 1e30f};
    float bmax[3] = {-1e30f, -1e30f, -1e30f};
    uint64_t tris = 0;
    int skipped = 0;
};

// column-major 4x4 in double (glTF convention), column-vector transforms
struct M4 { double c[16]; };
M4 m4Identity() { M4 m{}; m.c[0] = m.c[5] = m.c[10] = m.c[15] = 1; return m; }
M4 m4Mul(const M4& a, const M4& b) {
    M4 r{};
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; ++row) {
            double s = 0;
            for (int k = 0; k < 4; ++k) s += a.c[k * 4 + row] * b.c[col * 4 + k];
            r.c[col * 4 + row] = s;
        }
    return r;
}
M4 nodeMatrix(const tinygltf::Node& n) {
    M4 m = m4Identity();
    if (n.matrix.size() == 16) {
        for (int i = 0; i < 16; ++i) m.c[i] = n.matrix[i];
        return m;
    }
    double t[3] = {0, 0, 0}, s[3] = {1, 1, 1}, q[4] = {0, 0, 0, 1};
    if (n.translation.size() == 3) for (int i = 0; i < 3; ++i) t[i] = n.translation[i];
    if (n.scale.size() == 3) for (int i = 0; i < 3; ++i) s[i] = n.scale[i];
    if (n.rotation.size() == 4) for (int i = 0; i < 4; ++i) q[i] = n.rotation[i];
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    for (int col = 0; col < 3; ++col)
        for (int row = 0; row < 3; ++row) m.c[col * 4 + row] = r[row][col] * s[col];
    m.c[12] = t[0]; m.c[13] = t[1]; m.c[14] = t[2];
    return m;
}

bool accessorPtr(const tinygltf::Model& m, int accIdx, const unsigned char*& base, size_t& stride, size_t& count, int& comp, int& type, bool& normalized) {
    if (accIdx < 0 || accIdx >= static_cast<int>(m.accessors.size())) return false;
    const auto& a = m.accessors[accIdx];
    if (a.bufferView < 0) return false;
    const auto& bv = m.bufferViews[a.bufferView];
    const auto& buf = m.buffers[bv.buffer];
    const int bs = a.ByteStride(bv);
    stride = bs > 0 ? static_cast<size_t>(bs) : static_cast<size_t>(tinygltf::GetComponentSizeInBytes(a.componentType) * tinygltf::GetNumComponentsInType(a.type));
    base = buf.data.data() + bv.byteOffset + a.byteOffset;
    count = a.count;
    comp = a.componentType;
    type = a.type;
    normalized = a.normalized;
    return true;
}

void addPrimitive(const tinygltf::Model& m, const tinygltf::Primitive& pr, const M4& w, SceneData& sc) {
    if (pr.mode != TINYGLTF_MODE_TRIANGLES) { ++sc.skipped; return; }
    auto itP = pr.attributes.find("POSITION");
    if (itP == pr.attributes.end()) { ++sc.skipped; return; }
    const unsigned char* pb; size_t ps, pc; int pcomp, ptype; bool pnorm;
    if (!accessorPtr(m, itP->second, pb, ps, pc, pcomp, ptype, pnorm) || pcomp != TINYGLTF_COMPONENT_TYPE_FLOAT || ptype != TINYGLTF_TYPE_VEC3) { ++sc.skipped; return; }
    const unsigned char* nb = nullptr; size_t ns = 0, nc = 0; int ncomp = 0, ntype = 0; bool nnorm = false;
    bool haveN = false;
    auto itN = pr.attributes.find("NORMAL");
    if (itN != pr.attributes.end() && accessorPtr(m, itN->second, nb, ns, nc, ncomp, ntype, nnorm) && ncomp == TINYGLTF_COMPONENT_TYPE_FLOAT && ntype == TINYGLTF_TYPE_VEC3 && nc >= pc) haveN = true;
    const unsigned char* tb = nullptr; size_t ts = 0, tc = 0; int tcomp = 0, ttype = 0; bool tnorm = false;
    bool haveT = false;
    auto itT = pr.attributes.find("TEXCOORD_0");
    if (itT != pr.attributes.end() && accessorPtr(m, itT->second, tb, ts, tc, tcomp, ttype, tnorm) && ttype == TINYGLTF_TYPE_VEC2 && tc >= pc) haveT = true;

    // normal matrix = cofactor of the upper 3x3 (equals det * inverse transpose; re-normalised below)
    const double a00 = w.c[0], a10 = w.c[1], a20 = w.c[2], a01 = w.c[4], a11 = w.c[5], a21 = w.c[6], a02 = w.c[8], a12 = w.c[9], a22 = w.c[10];
    double nm[3][3] = {{a11 * a22 - a12 * a21, a12 * a20 - a10 * a22, a10 * a21 - a11 * a20},
                       {a02 * a21 - a01 * a22, a00 * a22 - a02 * a20, a01 * a20 - a00 * a21},
                       {a01 * a12 - a02 * a11, a02 * a10 - a00 * a12, a00 * a11 - a01 * a10}};
    const double det = a00 * nm[0][0] + a01 * nm[0][1] + a02 * nm[0][2];
    const double flip = det < 0 ? -1.0 : 1.0;   // mirrored node: keep normals outward

    const INT baseVertex = static_cast<INT>(sc.verts.size());
    for (size_t i = 0; i < pc; ++i) {
        float p[3];
        std::memcpy(p, pb + i * ps, 12);
        Vertex v{};
        v.p[0] = static_cast<float>(w.c[0] * p[0] + w.c[4] * p[1] + w.c[8] * p[2] + w.c[12]);
        v.p[1] = static_cast<float>(w.c[1] * p[0] + w.c[5] * p[1] + w.c[9] * p[2] + w.c[13]);
        v.p[2] = static_cast<float>(w.c[2] * p[0] + w.c[6] * p[1] + w.c[10] * p[2] + w.c[14]);
        float n[3] = {0, 1, 0};
        if (haveN) std::memcpy(n, nb + i * ns, 12);
        double x = nm[0][0] * n[0] + nm[0][1] * n[1] + nm[0][2] * n[2];
        double y = nm[1][0] * n[0] + nm[1][1] * n[1] + nm[1][2] * n[2];
        double z = nm[2][0] * n[0] + nm[2][1] * n[1] + nm[2][2] * n[2];
        const double len = std::sqrt(x * x + y * y + z * z);
        if (len > 1e-12) { x = flip * x / len; y = flip * y / len; z = flip * z / len; }
        v.n[0] = static_cast<float>(x); v.n[1] = static_cast<float>(y); v.n[2] = static_cast<float>(z);
        if (haveT) {
            if (tcomp == TINYGLTF_COMPONENT_TYPE_FLOAT) std::memcpy(v.uv, tb + i * ts, 8);
            else if (tcomp == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT && tnorm) { uint16_t u[2]; std::memcpy(u, tb + i * ts, 4); v.uv[0] = u[0] / 65535.0f; v.uv[1] = u[1] / 65535.0f; }
            else if (tcomp == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE && tnorm) { v.uv[0] = tb[i * ts] / 255.0f; v.uv[1] = tb[i * ts + 1] / 255.0f; }
        }
        for (int k = 0; k < 3; ++k) { sc.bmin[k] = std::min(sc.bmin[k], v.p[k]); sc.bmax[k] = std::max(sc.bmax[k], v.p[k]); }
        sc.verts.push_back(v);
    }

    const UINT startIndex = static_cast<UINT>(sc.idx.size());
    if (pr.indices >= 0) {
        const unsigned char* ib; size_t is, ic; int icomp, itype; bool inorm;
        if (!accessorPtr(m, pr.indices, ib, is, ic, icomp, itype, inorm)) { sc.verts.resize(baseVertex); ++sc.skipped; return; }
        for (size_t i = 0; i < ic; ++i) {
            uint32_t v = 0;
            if (icomp == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) std::memcpy(&v, ib + i * is, 4);
            else if (icomp == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) { uint16_t s; std::memcpy(&s, ib + i * is, 2); v = s; }
            else if (icomp == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) v = ib[i * is];
            sc.idx.push_back(v);
        }
    } else {
        for (size_t i = 0; i < pc; ++i) sc.idx.push_back(static_cast<uint32_t>(i));
    }
    const UINT indexCount = static_cast<UINT>(sc.idx.size()) - startIndex;
    if (indexCount < 3) { ++sc.skipped; return; }
    sc.tris += indexCount / 3;
    sc.draws.push_back({indexCount, startIndex, baseVertex, pr.material < 0 ? 0 : pr.material});
}

void walk(const tinygltf::Model& m, int nodeIdx, const M4& parent, SceneData& sc) {
    const auto& n = m.nodes[nodeIdx];
    const M4 w = m4Mul(parent, nodeMatrix(n));
    if (n.mesh >= 0) for (const auto& pr : m.meshes[n.mesh].primitives) addPrimitive(m, pr, w, sc);
    for (int c : n.children) walk(m, c, w, sc);
}

bool loadScene(const std::string& path, SceneData& sc) {
    tinygltf::TinyGLTF loader;
    loader.SetImageLoader([](tinygltf::Image*, const int, std::string*, std::string*, int, int, const unsigned char*, int, void*) { return true; }, nullptr);
    tinygltf::Model model;
    std::string err, warn;
    if (!loader.LoadASCIIFromFile(&model, &err, &warn, path)) { std::printf("glTF load failed: %s\n", err.c_str()); return false; }
    if (!warn.empty()) std::printf("glTF warnings: %.300s\n", warn.c_str());
    const int sceneIdx = model.defaultScene >= 0 ? model.defaultScene : 0;
    if (sceneIdx >= static_cast<int>(model.scenes.size())) { std::printf("glTF has no scene\n"); return false; }
    for (int root : model.scenes[sceneIdx].nodes) walk(model, root, m4Identity(), sc);
    for (const auto& mt : model.materials) {
        MaterialInfo mi{};
        const auto& f = mt.pbrMetallicRoughness.baseColorFactor;
        for (int i = 0; i < 4; ++i) mi.color[i] = f.size() == 4 ? static_cast<float>(f[i]) : 1.0f;
        mi.baseTex = mt.pbrMetallicRoughness.baseColorTexture.index;
        mi.alphaMode = mt.alphaMode == "MASK" ? 1 : (mt.alphaMode == "BLEND" ? 2 : 0);
        mi.name = mt.name;
        sc.mats.push_back(mi);
    }
    if (sc.mats.empty()) sc.mats.push_back({{1, 1, 1, 1}, -1, 0, "default"});
    // texture inventory (stage M1 input): file count and compressed size on disk
    uint64_t texBytes = 0; int texFiles = 0;
    std::string dir = path.substr(0, path.find_last_of("/\\") + 1);
    for (const auto& im : model.images) {
        if (im.uri.empty()) continue;
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExA((dir + im.uri).c_str(), GetFileExInfoStandard, &fa)) { texBytes += (static_cast<uint64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow; ++texFiles; }
    }
    int nMask = 0, nBlend = 0;
    for (const auto& mi : sc.mats) { nMask += mi.alphaMode == 1; nBlend += mi.alphaMode == 2; }
    rep("[scene] %s\n", path.c_str());
    rep("[scene] nodes %zu, meshes %zu, draw items %zu (skipped %d), vertices %zu, triangles %llu\n", model.nodes.size(), model.meshes.size(), sc.draws.size(), sc.skipped, sc.verts.size(), static_cast<unsigned long long>(sc.tris));
    rep("[scene] materials %zu (alpha-mask %d, alpha-blend %d), image files %d (%.1f MB compressed on disk)\n", sc.mats.size(), nMask, nBlend, texFiles, texBytes / 1048576.0);
    rep("[scene] bounds x %.2f..%.2f  y %.2f..%.2f  z %.2f..%.2f\n", sc.bmin[0], sc.bmax[0], sc.bmin[1], sc.bmax[1], sc.bmin[2], sc.bmax[2]);
    return !sc.draws.empty();
}

// ------------------------------------------------------------------------------------------------ math for the GPU (row vectors)
struct F4 { float m[4][4]; };
F4 f4Mul(const F4& a, const F4& b) {
    F4 r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a.m[i][k] * b.m[k][j];
            r.m[i][j] = s;
        }
    return r;
}
struct V3 { float x, y, z; };
V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 norm(V3 a) { const float l = std::sqrt(dot(a, a)); return l > 1e-12f ? V3{a.x / l, a.y / l, a.z / l} : V3{0, 0, 0}; }
F4 lookToRH(V3 eye, V3 dir, V3 up) {
    const V3 z = norm({-dir.x, -dir.y, -dir.z});
    const V3 x = norm(cross(up, z));
    const V3 y = cross(z, x);
    F4 r{};
    r.m[0][0] = x.x; r.m[0][1] = y.x; r.m[0][2] = z.x;
    r.m[1][0] = x.y; r.m[1][1] = y.y; r.m[1][2] = z.y;
    r.m[2][0] = x.z; r.m[2][1] = y.z; r.m[2][2] = z.z;
    r.m[3][0] = -dot(x, eye); r.m[3][1] = -dot(y, eye); r.m[3][2] = -dot(z, eye); r.m[3][3] = 1;
    return r;
}
F4 perspectiveRH(float fovY, float aspect, float zn, float zf) {
    const float h = 1.0f / std::tan(fovY * 0.5f), w = h / aspect;
    F4 r{};
    r.m[0][0] = w; r.m[1][1] = h;
    r.m[2][2] = zf / (zn - zf); r.m[2][3] = -1;
    r.m[3][2] = zn * zf / (zn - zf);
    return r;
}
void hsv(float h, float s, float v, float* rgb) {
    const float c = v * s, hp = std::fmod(h, 1.0f) * 6.0f, x = c * (1 - std::fabs(std::fmod(hp, 2.0f) - 1));
    float r = 0, g = 0, b = 0;
    if (hp < 1) { r = c; g = x; } else if (hp < 2) { r = x; g = c; } else if (hp < 3) { g = c; b = x; }
    else if (hp < 4) { g = x; b = c; } else if (hp < 5) { r = x; b = c; } else { r = c; b = x; }
    const float m = v - c;
    rgb[0] = r + m; rgb[1] = g + m; rgb[2] = b + m;
}

// ------------------------------------------------------------------------------------------------ D3D12 state
constexpr UINT kFrames = 3;
IDXGIFactory4* g_fac = nullptr;
IDXGIAdapter1* g_adapter = nullptr;
ID3D12Device* g_dev = nullptr;
ID3D12CommandQueue* g_q = nullptr;
ID3D12Fence* g_fence = nullptr;
HANDLE g_ev = nullptr;
UINT64 g_fv = 0;
UINT g_nodeCount = 1;
UINT g_w = 1280, g_h = 720;

void waitFence(UINT64 v) {
    if (g_fence->GetCompletedValue() < v) {
        g_fence->SetEventOnCompletion(v, g_ev);
        WaitForSingleObject(g_ev, INFINITE);
    }
}
void flush() { g_q->Signal(g_fence, ++g_fv); waitFence(g_fv); }

ID3D12Resource* makeBuffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) return nullptr;
    return r;
}

void featureReport() {
    DXGI_ADAPTER_DESC1 ad{};
    g_adapter->GetDesc1(&ad);
    char name[256];
    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
    rep("[device] %s, dedicated VRAM %llu MB, LUID %08lx:%08lx, nodes (GetNodeCount) = %u\n", name, static_cast<unsigned long long>(ad.DedicatedVideoMemory >> 20),
        static_cast<unsigned long>(ad.AdapterLuid.HighPart), static_cast<unsigned long>(ad.AdapterLuid.LowPart), g_nodeCount);
    LARGE_INTEGER drv{};
    if (SUCCEEDED(g_adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv)))
        rep("[device] user-mode driver version %u.%u.%u.%u\n", static_cast<unsigned>(HIWORD(drv.HighPart)), static_cast<unsigned>(LOWORD(drv.HighPart)), static_cast<unsigned>(HIWORD(drv.LowPart)), static_cast<unsigned>(LOWORD(drv.LowPart)));
    D3D_FEATURE_LEVEL lv[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1};
    D3D12_FEATURE_DATA_FEATURE_LEVELS fl{};
    fl.NumFeatureLevels = 4; fl.pFeatureLevelsRequested = lv;
    if (SUCCEEDED(g_dev->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
        rep("[feature] max feature level 0x%x (11_0=0xb000, 11_1=0xb100, 12_0=0xc000, 12_1=0xc100)\n", static_cast<unsigned>(fl.MaxSupportedFeatureLevel));
    D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
    if (SUCCEEDED(g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o)))) {
        rep("[feature] ResourceBindingTier = %d (1/2/3)   TiledResourcesTier = %d   ResourceHeapTier = %d   CrossNodeSharingTier = %d\n",
            static_cast<int>(o.ResourceBindingTier), static_cast<int>(o.TiledResourcesTier), static_cast<int>(o.ResourceHeapTier), static_cast<int>(o.CrossNodeSharingTier));
        rep("[feature] ConservativeRasterizationTier = %d   ROVsSupported = %d   TypedUAVLoadAdditionalFormats = %d   VPAndRTArrayIndexFromAnyShaderFeedingRasterizer = %d\n",
            static_cast<int>(o.ConservativeRasterizationTier), o.ROVsSupported ? 1 : 0, o.TypedUAVLoadAdditionalFormats ? 1 : 0, o.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation ? 1 : 0);
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
    if (SUCCEEDED(g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))))
        rep("[feature] WaveOps = %d (lanes %u..%u)   Int64ShaderOps = %d\n", o1.WaveOps ? 1 : 0, o1.WaveLaneCountMin, o1.WaveLaneCountMax, o1.Int64ShaderOps ? 1 : 0);
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3{};
    if (SUCCEEDED(g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3))))
        rep("[feature] CopyQueueTimestampQueriesSupported = %d   WriteBufferImmediateSupportFlags = 0x%x\n", o3.CopyQueueTimestampQueriesSupported ? 1 : 0, static_cast<unsigned>(o3.WriteBufferImmediateSupportFlags));
    for (UINT n = 0; n < g_nodeCount; ++n) {
        D3D12_FEATURE_DATA_ARCHITECTURE ar{};
        ar.NodeIndex = n;
        if (SUCCEEDED(g_dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &ar, sizeof(ar))))
            rep("[feature] node %u: TileBasedRenderer = %d, UMA = %d, CacheCoherentUMA = %d\n", n, ar.TileBasedRenderer ? 1 : 0, ar.UMA ? 1 : 0, ar.CacheCoherentUMA ? 1 : 0);
    }
    int sm = 0;
    for (int v = 0x65; v >= 0x50; --v) {
        if ((v & 0xF) > 9) continue;
        D3D12_FEATURE_DATA_SHADER_MODEL s{};
        s.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(v);
        if (SUCCEEDED(g_dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &s, sizeof(s)))) { sm = static_cast<int>(s.HighestShaderModel); break; }
    }
    rep("[feature] highest shader model reported by the driver: %d.%d\n", sm >> 4, sm & 15);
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
            if (t->GetNodeCount() >= 2) { g_dev = t; g_adapter = a; break; }   // linked adapter (CrossFire on): prefer it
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
    qd.NodeMask = 1;   // everything in M0 lives on node 0
    CK(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_q)));
    CK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence)));
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return true;
}

const char* kShader = R"(
cbuffer C : register(b0) { row_major float4x4 VP; float4 tint; };
struct VSIn  { float3 p : POSITION; float3 n : NORMAL; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_POSITION; float3 n : NORMAL; float2 uv : TEXCOORD0; };
VSOut VSMain(VSIn i) {
    VSOut o;
    o.pos = mul(float4(i.p, 1.0), VP);
    o.n = i.n;
    o.uv = i.uv;
    return o;
}
float4 PSMain(VSOut i) : SV_Target {
    float3 n = normalize(i.n);
    float3 L = normalize(float3(0.40, 0.85, 0.30));
    float d = saturate(dot(n, L));
    float hemi = 0.5 + 0.5 * n.y;
    float3 col = tint.rgb * (0.30 * hemi + 0.80 * d);
    return float4(pow(col, 1.0 / 2.2), 1.0);
}
)";

ID3D12RootSignature* g_rs = nullptr;
ID3D12PipelineState* g_pso = nullptr;

bool makePipeline() {
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<CompileFn>(comp ? GetProcAddress(comp, "D3DCompile") : nullptr);
    if (!compile) { std::printf("d3dcompiler_47.dll not found\n"); return false; }
    ID3DBlob *vs = nullptr, *ps = nullptr, *err = nullptr;
    if (FAILED(compile(kShader, std::strlen(kShader), "scene.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs, &err))) { std::printf("VS compile: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); return false; }
    if (FAILED(compile(kShader, std::strlen(kShader), "scene.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps, &err))) { std::printf("PS compile: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); return false; }

    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp.Constants.ShaderRegister = 0;
    rp.Constants.Num32BitValues = 20;   // 16 (view-projection) + 4 (material tint)
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 1;
    rsd.pParameters = &rp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *blob = nullptr, *rerr = nullptr;
    CK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr));
    CK(g_dev->CreateRootSignature(1, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&g_rs)));

    D3D12_INPUT_ELEMENT_DESC il[3]{};
    il[0] = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[1] = {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[2] = {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_rs;
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pd.RasterizerState.FrontCounterClockwise = TRUE;   // glTF: counter-clockwise front faces
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pd.InputLayout = {il, 3};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;
    pd.NodeMask = 1;
    CK(g_dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&g_pso)));
    return true;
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

std::string exeDir() {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p);
    return s.substr(0, s.find_last_of("\\/") + 1);
}
bool fileExists(const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
double nowSec() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

int run(int argc, char** argv) {
    std::string scenePath, shot;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--scene") && i + 1 < argc) scenePath = argv[++i];
        else if (!std::strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
        else if (!std::strcmp(argv[i], "--size") && i + 1 < argc) { unsigned w = 0, h = 0; if (std::sscanf(argv[++i], "%ux%u", &w, &h) == 2 && w >= 320 && h >= 200) { g_w = w; g_h = h; } }
    }
    if (scenePath.empty()) {
        const std::string e = exeDir();
        for (const std::string& c : {e + "assets\\sponza\\Sponza.gltf", e + "..\\assets\\sponza\\Sponza.gltf", std::string("assets\\sponza\\Sponza.gltf")})
            if (fileExists(c)) { scenePath = c; break; }
    }
    if (scenePath.empty()) { std::printf("Sponza.gltf not found. Pass --scene path\\Sponza.gltf\n"); return 1; }

    g_rep = std::fopen((exeDir() + "dx12_scene_m0_report.txt").c_str(), "w");
    rep("CrossFire Reborn: scene stage M0 (single card, node 0)\n");

    SceneData sc;
    const double t0 = nowSec();
    if (!loadScene(scenePath, sc)) return 1;
    rep("[scene] loaded in %.2f s\n", nowSec() - t0);

    if (!initDevice()) return 1;
    featureReport();
    if (!makePipeline()) return 1;

    // ---- window + swap chain ----
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"CfrSceneM0";
    RegisterClassExW(&wc);
    const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX;
    RECT rc{0, 0, static_cast<LONG>(g_w), static_cast<LONG>(g_h)};
    AdjustWindowRect(&rc, style, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CrossFire Reborn: scene M0", style, 60, 40, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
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

    ID3D12DescriptorHeap *rtvHeap = nullptr, *dsvHeap = nullptr;
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = kFrames; hd.NodeMask = 1;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtvHeap)))) return 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&dsvHeap)))) return 1;
    }
    const UINT rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ID3D12Resource* back[kFrames] = {};
    for (UINT i = 0; i < kFrames; ++i) {
        if (FAILED(swap->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&back[i])))) return 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(i) * rtvInc;
        g_dev->CreateRenderTargetView(back[i], nullptr, h);
    }
    ID3D12Resource* depth = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = g_w; td.Height = g_h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_D32_FLOAT; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT; cv.DepthStencil.Depth = 1.0f;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&depth)))) { std::printf("depth buffer failed\n"); return 1; }
        g_dev->CreateDepthStencilView(depth, nullptr, dsvHeap->GetCPUDescriptorHandleForHeapStart());
    }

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
    }
    ID3D12CommandAllocator* al[kFrames] = {};
    for (UINT i = 0; i < kFrames; ++i)
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&al[i])))) return 1;
    ID3D12GraphicsCommandList* cl = nullptr;
    if (FAILED(g_dev->CreateCommandList(1, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl)))) return 1;
    {
        cl->CopyBufferRegion(vb, 0, up, 0, vbBytes);
        cl->CopyBufferRegion(ib, 0, up, vbBytes, ibBytes);
        D3D12_RESOURCE_BARRIER b[2]{};
        for (int i = 0; i < 2; ++i) {
            b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        b[0].Transition.pResource = vb; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        b[1].Transition.pResource = ib; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_INDEX_BUFFER;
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

    // per-material tint (stage M0 has no textures): distinct colours make the material split visible
    std::vector<float> tint(sc.mats.size() * 4);
    for (size_t i = 0; i < sc.mats.size(); ++i) {
        hsv(static_cast<float>(std::fmod(i * 0.61803398875, 1.0)), 0.45f, 0.92f, &tint[i * 4]);
        tint[i * 4 + 3] = 1;
    }

    // ---- camera start: inside the model, at eye height, looking along its longest horizontal axis ----
    const float cx = (sc.bmin[0] + sc.bmax[0]) * 0.5f, cz = (sc.bmin[2] + sc.bmax[2]) * 0.5f;
    const float ex = sc.bmax[0] - sc.bmin[0], ez = sc.bmax[2] - sc.bmin[2];
    const float sizeXZ = std::max(ex, ez);
    g_eye = {cx, sc.bmin[1] + (sc.bmax[1] - sc.bmin[1]) * 0.12f, cz};
    if (ex >= ez) { g_eye.x = sc.bmin[0] + ex * 0.12f; g_yaw = 0; } else { g_eye.z = sc.bmin[2] + ez * 0.12f; g_yaw = 1.5707963f; }
    const float moveSpeed = sizeXZ * 0.08f;   // units per second (Sponza: about 3 m/s)
    const float zFar = sizeXZ * 4.0f, zNear = std::max(0.02f, sizeXZ * 0.0005f);

    IDXGIAdapter3* ad3 = nullptr;
    g_adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3));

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
    const int shotWarm = 30, shotFrames = 240;
    int frameNo = 0;
    double lastT = nowSec(), statT = lastT, shotStart = 0;
    int statFrames = 0;
    bool done = false;

    while (g_running && !done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (!g_running) break;
        const double t = nowSec();
        const float dt = static_cast<float>(std::min(0.1, t - lastT));
        lastT = t;

        if (shot.empty() && GetForegroundWindow() == hwnd) {
            const V3 f = forwardDir();
            const V3 r = norm(cross(f, {0, 1, 0}));
            float s = moveSpeed * dt * ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 4.0f : 1.0f);
            auto down = [](int k) { return (GetAsyncKeyState(k) & 0x8000) != 0; };
            if (down('W')) { g_eye.x += f.x * s; g_eye.y += f.y * s; g_eye.z += f.z * s; }
            if (down('S')) { g_eye.x -= f.x * s; g_eye.y -= f.y * s; g_eye.z -= f.z * s; }
            if (down('D')) { g_eye.x += r.x * s; g_eye.z += r.z * s; }
            if (down('A')) { g_eye.x -= r.x * s; g_eye.z -= r.z * s; }
            if (down(VK_SPACE)) g_eye.y += s;
            if (down('C')) g_eye.y -= s;
        }

        const UINT bi = swap->GetCurrentBackBufferIndex();
        waitFence(frameFence[bi]);
        al[bi]->Reset();
        cl->Reset(al[bi], g_pso);

        const F4 view = lookToRH(g_eye, forwardDir(), {0, 1, 0});
        const F4 proj = perspectiveRH(1.0471976f, static_cast<float>(g_w) / static_cast<float>(g_h), zNear, zFar);
        const F4 vp = f4Mul(view, proj);

        D3D12_RESOURCE_BARRIER bar{};
        bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar.Transition.pResource = back[bi];
        bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cl->ResourceBarrier(1, &bar);

        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(bi) * rtvInc;
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        const float clear[4] = {0.45f, 0.62f, 0.85f, 1.0f};
        cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
        cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        D3D12_VIEWPORT vpt{0, 0, static_cast<float>(g_w), static_cast<float>(g_h), 0.0f, 1.0f};
        D3D12_RECT sr{0, 0, static_cast<LONG>(g_w), static_cast<LONG>(g_h)};
        cl->RSSetViewports(1, &vpt);
        cl->RSSetScissorRects(1, &sr);
        cl->SetGraphicsRootSignature(g_rs);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->IASetVertexBuffers(0, 1, &vbv);
        cl->IASetIndexBuffer(&ibv);
        cl->SetGraphicsRoot32BitConstants(0, 16, &vp.m[0][0], 0);
        for (const DrawItem& d : sc.draws) {
            cl->SetGraphicsRoot32BitConstants(0, 4, &tint[static_cast<size_t>(d.material) * 4], 16);
            cl->DrawIndexedInstanced(d.indexCount, 1, d.startIndex, d.baseVertex, 0);
        }

        const bool capture = !shot.empty() && frameNo == shotWarm + shotFrames;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bar.Transition.StateAfter = capture ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_PRESENT;
        cl->ResourceBarrier(1, &bar);
        if (capture) {
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = rbFp;
            src.pResource = back[bi]; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            cl->ResourceBarrier(1, &bar);
        }
        cl->Close();
        ID3D12CommandList* lists[] = {cl};
        g_q->ExecuteCommandLists(1, lists);
        swap->Present(shot.empty() ? 1 : 0, (shot.empty() || !tearing) ? 0 : DXGI_PRESENT_ALLOW_TEARING);
        g_q->Signal(g_fence, ++g_fv);
        frameFence[bi] = g_fv;
        ++frameNo;
        ++statFrames;

        if (!shot.empty()) {
            if (frameNo == shotWarm) { flush(); shotStart = nowSec(); }
            if (capture) {
                flush();
                const double secs = nowSec() - shotStart;
                rep("[bench] %d frames in %.3f s = %.1f FPS (%.2f ms/frame), %zu draws, %.2f M triangles, %ux%u, no frame limit\n", shotFrames, secs, shotFrames / secs, secs * 1000.0 / shotFrames, sc.draws.size(), sc.tris / 1.0e6, g_w, g_h);
                void* p = nullptr;
                D3D12_RANGE rr{0, static_cast<SIZE_T>(rbTotal)};
                readback->Map(0, &rr, &p);
                std::vector<unsigned char> img(static_cast<size_t>(g_w) * g_h * 4);
                for (UINT y = 0; y < g_h; ++y) std::memcpy(&img[static_cast<size_t>(y) * g_w * 4], static_cast<unsigned char*>(p) + rbFp.Offset + static_cast<size_t>(y) * rbFp.Footprint.RowPitch, static_cast<size_t>(g_w) * 4);
                readback->Unmap(0, nullptr);
                for (size_t i = 3; i < img.size(); i += 4) img[i] = 255;
                stbi_write_png(shot.c_str(), static_cast<int>(g_w), static_cast<int>(g_h), 4, img.data(), static_cast<int>(g_w) * 4);
                rep("[shot] saved %s\n", shot.c_str());
                done = true;
            }
        } else if (t - statT >= 0.5) {
            DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
            if (ad3) ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi);
            const double fps = statFrames / (t - statT);
            wchar_t title[256];
            std::swprintf(title, 256, L"M0 Sponza | %.1f FPS (%.2f ms) | draws %zu, %.2fM tris | VRAM %llu/%llu MB | cam %.1f %.1f %.1f",
                          fps, 1000.0 / std::max(fps, 0.001), sc.draws.size(), sc.tris / 1.0e6, static_cast<unsigned long long>(mi.CurrentUsage >> 20),
                          static_cast<unsigned long long>(mi.Budget >> 20), g_eye.x, g_eye.y, g_eye.z);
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
