// CrossFire Reborn: scene stage M1 (single card, node 0).
// M0 + real materials: every Sponza texture is decoded (stb_image, 4 threads), gets a full mip chain, is uploaded to the
// card and sampled through one bindless descriptor table (ResourceBindingTier 3). The pixel shader is a forward PBR
// shader: GGX specular, Smith-Schlick geometry term, Schlick Fresnel, normal maps (glTF tangents), alpha-mask materials,
// one sun, a hemisphere ambient term and 16 point lights evaluated per pixel. No shadows yet (stage M3).
// This is the honest "one card" baseline for the later two-card stages.
//
//   CrossFireDx12SceneM1.exe [--scene path\Sponza.gltf] [--size 1280x720] [--shot out.png]
//   Controls: hold right mouse button + move = look, W A S D = move, Space / C = up / down, Shift = fast, Esc = quit.
//   --shot: for each of 3 fixed camera views renders 30 warm-up + 240 timed frames without a frame limit, prints the
//           FPS of every view, saves out_1.png .. out_3.png and exits.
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
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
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

double nowSec() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

// ------------------------------------------------------------------------------------------------ scene data
struct Vertex { float p[3]; float n[3]; float uv[2]; float t[4]; };   // 48 bytes; t.w == 0 means "no tangent"
struct DrawItem { UINT indexCount; UINT startIndex; INT baseVertex; int material; };
struct MaterialInfo {
    float color[4];
    int tex[4];          // image index: base colour, metallic-roughness, normal, occlusion (-1 = none)
    float metallic, roughness, cutoff, normalScale;
    int alphaMode;       // 0 opaque, 1 mask, 2 blend
    int doubleSided;
    std::string name;
};
struct SceneData {
    std::vector<Vertex> verts;
    std::vector<uint32_t> idx;
    std::vector<DrawItem> draws;
    std::vector<MaterialInfo> mats;
    std::vector<std::string> imgPath;
    std::vector<int> imgSrgb;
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
    const unsigned char* gb = nullptr; size_t gs = 0, gc = 0; int gcomp = 0, gtype = 0; bool gnorm = false;
    bool haveG = false;
    auto itG = pr.attributes.find("TANGENT");
    if (itG != pr.attributes.end() && accessorPtr(m, itG->second, gb, gs, gc, gcomp, gtype, gnorm) && gcomp == TINYGLTF_COMPONENT_TYPE_FLOAT && gtype == TINYGLTF_TYPE_VEC4 && gc >= pc) haveG = true;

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
        if (haveG) {
            float g[4];
            std::memcpy(g, gb + i * gs, 16);
            // tangents transform like positions (upper 3x3), the handedness sign stays
            const double tx = w.c[0] * g[0] + w.c[4] * g[1] + w.c[8] * g[2];
            const double ty = w.c[1] * g[0] + w.c[5] * g[1] + w.c[9] * g[2];
            const double tz = w.c[2] * g[0] + w.c[6] * g[1] + w.c[10] * g[2];
            const double tl = std::sqrt(tx * tx + ty * ty + tz * tz);
            if (tl > 1e-12) { v.t[0] = static_cast<float>(tx / tl); v.t[1] = static_cast<float>(ty / tl); v.t[2] = static_cast<float>(tz / tl); v.t[3] = static_cast<float>(g[3] * flip); }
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

    const std::string dir = path.substr(0, path.find_last_of("/\\") + 1);
    sc.imgPath.resize(model.images.size());
    sc.imgSrgb.assign(model.images.size(), 0);
    for (size_t i = 0; i < model.images.size(); ++i) sc.imgPath[i] = model.images[i].uri.empty() ? std::string() : dir + model.images[i].uri;
    auto imgOf = [&](int texIndex) -> int {
        if (texIndex < 0 || texIndex >= static_cast<int>(model.textures.size())) return -1;
        const int s = model.textures[texIndex].source;
        return (s >= 0 && s < static_cast<int>(model.images.size()) && !sc.imgPath[s].empty()) ? s : -1;
    };
    for (const auto& mt : model.materials) {
        MaterialInfo mi{};
        const auto& pbr = mt.pbrMetallicRoughness;
        for (int i = 0; i < 4; ++i) mi.color[i] = pbr.baseColorFactor.size() == 4 ? static_cast<float>(pbr.baseColorFactor[i]) : 1.0f;
        mi.tex[0] = imgOf(pbr.baseColorTexture.index);
        mi.tex[1] = imgOf(pbr.metallicRoughnessTexture.index);
        mi.tex[2] = imgOf(mt.normalTexture.index);
        mi.tex[3] = imgOf(mt.occlusionTexture.index);
        if (mi.tex[0] >= 0) sc.imgSrgb[mi.tex[0]] = 1;
        mi.metallic = static_cast<float>(pbr.metallicFactor);
        mi.roughness = static_cast<float>(pbr.roughnessFactor);
        mi.alphaMode = mt.alphaMode == "MASK" ? 1 : (mt.alphaMode == "BLEND" ? 2 : 0);
        mi.cutoff = mi.alphaMode == 1 ? static_cast<float>(mt.alphaCutoff) : 0.0f;
        mi.normalScale = static_cast<float>(mt.normalTexture.scale);
        mi.doubleSided = mt.doubleSided ? 1 : 0;
        mi.name = mt.name;
        sc.mats.push_back(mi);
    }
    if (sc.mats.empty()) { MaterialInfo d{}; d.color[0] = d.color[1] = d.color[2] = d.color[3] = 1; d.tex[0] = d.tex[1] = d.tex[2] = d.tex[3] = -1; d.metallic = 0; d.roughness = 1; d.normalScale = 1; sc.mats.push_back(d); }

    uint64_t texBytes = 0; int texFiles = 0;
    for (const auto& p : sc.imgPath) {
        if (p.empty()) continue;
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &fa)) { texBytes += (static_cast<uint64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow; ++texFiles; }
    }
    int nMask = 0, nBlend = 0;
    for (const auto& mi : sc.mats) { nMask += mi.alphaMode == 1; nBlend += mi.alphaMode == 2; }
    rep("[scene] %s\n", path.c_str());
    rep("[scene] nodes %zu, meshes %zu, draw items %zu (skipped %d), vertices %zu, triangles %llu\n", model.nodes.size(), model.meshes.size(), sc.draws.size(), sc.skipped, sc.verts.size(), static_cast<unsigned long long>(sc.tris));
    rep("[scene] materials %zu (alpha-mask %d, alpha-blend %d), image files %d (%.1f MB compressed on disk)\n", sc.mats.size(), nMask, nBlend, texFiles, texBytes / 1048576.0);
    rep("[scene] bounds x %.2f..%.2f  y %.2f..%.2f  z %.2f..%.2f\n", sc.bmin[0], sc.bmax[0], sc.bmin[1], sc.bmax[1], sc.bmin[2], sc.bmax[2]);
    return !sc.draws.empty();
}

// ------------------------------------------------------------------------------------------------ image decoding and mips
struct ImgData {
    int w = 0, h = 0;
    std::vector<std::vector<unsigned char>> mips;   // RGBA8, level 0..N-1
    std::vector<int> mw, mh;
    bool ok = false;
};

void decodeImage(const std::string& path, ImgData& d) {
    int w = 0, h = 0, c = 0;
    unsigned char* px = stbi_load(path.c_str(), &w, &h, &c, 4);
    if (!px) return;
    d.w = w; d.h = h;
    d.mips.emplace_back(px, px + static_cast<size_t>(w) * h * 4);
    d.mw.push_back(w); d.mh.push_back(h);
    stbi_image_free(px);
    int cw = w, ch = h;
    while (cw > 1 || ch > 1) {
        const int nw = std::max(1, cw / 2), nh = std::max(1, ch / 2);
        const std::vector<unsigned char>& src = d.mips.back();
        std::vector<unsigned char> dst(static_cast<size_t>(nw) * nh * 4);
        for (int y = 0; y < nh; ++y) {
            const int y0 = std::min(2 * y, ch - 1), y1 = std::min(2 * y + 1, ch - 1);
            for (int x = 0; x < nw; ++x) {
                const int x0 = std::min(2 * x, cw - 1), x1 = std::min(2 * x + 1, cw - 1);
                for (int k = 0; k < 4; ++k) {
                    const int s = src[(static_cast<size_t>(y0) * cw + x0) * 4 + k] + src[(static_cast<size_t>(y0) * cw + x1) * 4 + k] +
                                  src[(static_cast<size_t>(y1) * cw + x0) * 4 + k] + src[(static_cast<size_t>(y1) * cw + x1) * 4 + k];
                    dst[(static_cast<size_t>(y) * nw + x) * 4 + k] = static_cast<unsigned char>((s + 2) / 4);
                }
            }
        }
        d.mips.push_back(std::move(dst));
        d.mw.push_back(nw); d.mh.push_back(nh);
        cw = nw; ch = nh;
    }
    d.ok = true;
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

// ------------------------------------------------------------------------------------------------ D3D12 state
constexpr UINT kFrames = 3;
constexpr UINT kMaxTex = 128;
constexpr UINT kLights = 16;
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
    qd.NodeMask = 1;   // everything in M1 lives on node 0
    CK(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_q)));
    CK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence)));
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return true;
}

const char* kShader = R"(
cbuffer C0 : register(b0) {
    row_major float4x4 VP;
    float4 cam;
    float4 baseColor;
    float4 mrCutNs;      // metallic, roughness, alpha cutoff, normal scale
    uint4  texIdx;       // base colour, metallic-roughness, normal, occlusion (0xFFFFFFFF = none)
};
cbuffer C1 : register(b1) {
    float4 sunDir; float4 sunColor; float4 skyColor; float4 groundColor; float4 params;   // params.x = exposure, params.y = light count
    float4 lpos[16];    // xyz position, w radius
    float4 lcol[16];    // rgb radiance
};
Texture2D g_tex[128] : register(t0);
SamplerState g_smp : register(s0);

struct VSIn  { float3 p : POSITION; float3 n : NORMAL; float2 uv : TEXCOORD0; float4 t : TANGENT; };
struct VSOut { float4 pos : SV_POSITION; float3 wp : TEXCOORD1; float3 n : NORMAL; float2 uv : TEXCOORD0; float4 t : TANGENT; };

VSOut VSMain(VSIn i) {
    VSOut o;
    o.pos = mul(float4(i.p, 1.0), VP);
    o.wp = i.p; o.n = i.n; o.uv = i.uv; o.t = i.t;
    return o;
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

    float3 N = normalize(i.n);
    if (!front) N = -N;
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

    float3 Lo = brdf(N, V, normalize(sunDir.xyz), diffuseColor, F0, rough, sunColor.rgb);
    uint nl = (uint)params.y;
    for (uint li = 0; li < nl; ++li) {
        float3 d = lpos[li].xyz - i.wp;
        float d2 = dot(d, d);
        float r = lpos[li].w;
        float x = saturate(1.0 - (d2 * d2) / (r * r * r * r));
        float att = x * x / (d2 + 1.0);
        Lo += brdf(N, V, d * rsqrt(d2), diffuseColor, F0, rough, lcol[li].rgb * att);
    }
    float3 hemi = lerp(groundColor.rgb, skyColor.rgb, N.y * 0.5 + 0.5);
    float3 ambient = hemi * (diffuseColor + F0 * (1.0 - rough) * 0.25) * ao;
    float3 col = aces((Lo + ambient) * params.x);
    return float4(pow(col, 1.0 / 2.2), 1.0);
}
)";

ID3D12RootSignature* g_rs = nullptr;
ID3D12PipelineState* g_pso[2] = {};   // 0: back faces culled, 1: double sided

bool makePipelines() {
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<CompileFn>(comp ? GetProcAddress(comp, "D3DCompile") : nullptr);
    if (!compile) { std::printf("d3dcompiler_47.dll not found\n"); return false; }
    ID3DBlob *vs = nullptr, *ps = nullptr, *err = nullptr;
    if (FAILED(compile(kShader, std::strlen(kShader), "scene.hlsl", nullptr, nullptr, "VSMain", "vs_5_1", 1u << 15, 0, &vs, &err))) { std::printf("VS compile: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); return false; }
    if (FAILED(compile(kShader, std::strlen(kShader), "scene.hlsl", nullptr, nullptr, "PSMain", "ps_5_1", 1u << 15, 0, &ps, &err))) { std::printf("PS compile: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); return false; }

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = kMaxTex;
    range.BaseShaderRegister = 0;
    range.RegisterSpace = 0;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER rp[3]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.ShaderRegister = 0;
    rp[0].Constants.Num32BitValues = 32;   // VP 16 + camera 4 + base colour 4 + metallic/roughness/cutoff/normalScale 4 + texture indices 4
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 1;
    rp[1].DescriptorTable.pDescriptorRanges = &range;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[2].Descriptor.ShaderRegister = 1;
    rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_ANISOTROPIC;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.MaxAnisotropy = 8;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    ss.MinLOD = 0; ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderRegister = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 3;
    rsd.pParameters = rp;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &ss;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *blob = nullptr, *rerr = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr))) { std::printf("root signature: %s\n", rerr ? static_cast<const char*>(rerr->GetBufferPointer()) : "?"); return false; }
    CK(g_dev->CreateRootSignature(1, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&g_rs)));

    D3D12_INPUT_ELEMENT_DESC il[4]{};
    il[0] = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[1] = {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[2] = {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    il[3] = {"TANGENT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};

    for (int v = 0; v < 2; ++v) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_rs;
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xFFFFFFFFu;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = v == 0 ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
        pd.RasterizerState.FrontCounterClockwise = TRUE;   // glTF: counter-clockwise front faces
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        pd.InputLayout = {il, 4};
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pd.SampleDesc.Count = 1;
        pd.NodeMask = 1;
        CK(g_dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&g_pso[v])));
    }
    return true;
}

// uploads one decoded image (all mip levels) into its own texture on node 0; returns the texture and its size in bytes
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
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = out;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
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

struct View { V3 eye; float yaw, pitch; };
struct DrawConsts { float baseColor[4]; float mrCutNs[4]; UINT tex[4]; };
struct LightsCB { float sunDir[4], sunColor[4], sky[4], ground[4], params[4], lpos[kLights][4], lcol[kLights][4]; };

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

    g_rep = std::fopen((exeDir() + "dx12_scene_m1_report.txt").c_str(), "w");
    rep("CrossFire Reborn: scene stage M1 (single card, node 0), %ux%u\n", g_w, g_h);

    SceneData sc;
    double t0 = nowSec();
    if (!loadScene(scenePath, sc)) return 1;
    rep("[scene] geometry loaded in %.2f s\n", nowSec() - t0);
    // draws with the same culling state are drawn together
    std::stable_sort(sc.draws.begin(), sc.draws.end(), [&](const DrawItem& a, const DrawItem& b) { return sc.mats[a.material].doubleSided < sc.mats[b.material].doubleSided; });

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
    wc.lpszClassName = L"CfrSceneM1";
    RegisterClassExW(&wc);
    const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX;
    RECT rc{0, 0, static_cast<LONG>(g_w), static_cast<LONG>(g_h)};
    AdjustWindowRect(&rc, style, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CrossFire Reborn: scene M1", style, 60, 40, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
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
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&dsvHeap)))) return 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kMaxTex; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&srvHeap)))) return 1;
    }
    const UINT rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT srvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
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
        sv.Texture2D.MostDetailedMip = 0;
        sv.Texture2D.ResourceMinLODClamp = 0.0f;
        const D3D12_CPU_DESCRIPTOR_HANDLE h0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT s = 0; s < kMaxTex; ++s) {   // null descriptors in the unused slots
            sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sv.Texture2D.MipLevels = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE h = h0;
            h.ptr += static_cast<SIZE_T>(s) * srvInc;
            g_dev->CreateShaderResourceView(nullptr, &sv, h);
        }
        for (size_t i : todo) {
            UINT64 bytes = 0;
            if (!uploadTexture(upAl, upCl, imgs[i], sc.imgSrgb[i] != 0, texRes[i], bytes)) return 1;
            texGpuBytes += bytes;
            sv.Format = sc.imgSrgb[i] ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
            sv.Texture2D.MipLevels = static_cast<UINT>(imgs[i].mips.size());
            D3D12_CPU_DESCRIPTOR_HANDLE h = h0;
            h.ptr += static_cast<SIZE_T>(i) * srvInc;
            g_dev->CreateShaderResourceView(texRes[i], &sv, h);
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

    // ---- camera, light set ----
    const float ex = sc.bmax[0] - sc.bmin[0], ey = sc.bmax[1] - sc.bmin[1], ez = sc.bmax[2] - sc.bmin[2];
    const float cx = (sc.bmin[0] + sc.bmax[0]) * 0.5f, cz = (sc.bmin[2] + sc.bmax[2]) * 0.5f;
    const float sizeXZ = std::max(ex, ez);
    g_eye = {sc.bmin[0] + ex * 0.12f, sc.bmin[1] + ey * 0.12f, cz};
    g_yaw = 0; g_pitch = 0;
    const float moveSpeed = sizeXZ * 0.08f;
    const float zFar = sizeXZ * 4.0f, zNear = std::max(0.02f, sizeXZ * 0.0005f);
    const View views[3] = {
        {{sc.bmin[0] + ex * 0.12f, sc.bmin[1] + ey * 0.12f, cz}, 0.0f, 0.0f},                       // down the central aisle
        {{cx, sc.bmin[1] + ey * 0.45f, cz - ez * 0.10f}, 1.5707963f, -0.12f},                        // upper floor, toward a side wall
        {{sc.bmax[0] - ex * 0.12f, sc.bmin[1] + ey * 0.16f, cz + ez * 0.18f}, 3.1415926f + 0.25f, 0.02f}  // from the far end, back down the aisle
    };

    ID3D12Resource* lightBuf = makeBuffer(D3D12_HEAP_TYPE_UPLOAD, 1024, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!lightBuf) return 1;
    {
        LightsCB lc{};
        const V3 sun = norm({0.35f, 0.85f, 0.30f});
        lc.sunDir[0] = sun.x; lc.sunDir[1] = sun.y; lc.sunDir[2] = sun.z;
        lc.sunColor[0] = 7.5f; lc.sunColor[1] = 7.0f; lc.sunColor[2] = 6.2f;
        lc.sky[0] = 0.75f; lc.sky[1] = 0.85f; lc.sky[2] = 1.05f;
        lc.ground[0] = 0.30f; lc.ground[1] = 0.27f; lc.ground[2] = 0.23f;
        lc.params[0] = 0.9f; lc.params[1] = static_cast<float>(kLights);
        for (UINT i = 0; i < kLights; ++i) {
            const float t = static_cast<float>(i % 8) / 7.0f;
            lc.lpos[i][0] = sc.bmin[0] + ex * (0.12f + 0.76f * t);
            lc.lpos[i][1] = sc.bmin[1] + ey * 0.28f;
            lc.lpos[i][2] = i < 8 ? cz - ez * 0.22f : cz + ez * 0.22f;
            lc.lpos[i][3] = ex * 0.20f;
            const bool warm = (i & 1) == 0;
            lc.lcol[i][0] = warm ? 26.0f : 9.0f;
            lc.lcol[i][1] = warm ? 15.0f : 15.0f;
            lc.lcol[i][2] = warm ? 7.0f : 26.0f;
        }
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        lightBuf->Map(0, &none, &p);
        std::memcpy(p, &lc, sizeof(lc));
        lightBuf->Unmap(0, nullptr);
    }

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
    const int shotWarm = 30, shotFrames = 240;
    int viewNo = 0, viewFrame = 0;
    double lastT = nowSec(), statT = lastT, shotStart = 0, shotSecsSum = 0;
    int statFrames = 0;
    bool done = false;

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
        cl->Reset(al[bi], g_pso[0]);

        const F4 view = lookToRH(g_eye, forwardDir(), {0, 1, 0});
        const F4 proj = perspectiveRH(1.0471976f, static_cast<float>(g_w) / static_cast<float>(g_h), zNear, zFar);
        const F4 vp = f4Mul(view, proj);
        const float camv[4] = {g_eye.x, g_eye.y, g_eye.z, 0.0f};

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
        ID3D12DescriptorHeap* heaps[] = {srvHeap};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootSignature(g_rs);
        cl->SetGraphicsRootDescriptorTable(1, srvHeap->GetGPUDescriptorHandleForHeapStart());
        cl->SetGraphicsRootConstantBufferView(2, lightBuf->GetGPUVirtualAddress());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->IASetVertexBuffers(0, 1, &vbv);
        cl->IASetIndexBuffer(&ibv);
        cl->SetGraphicsRoot32BitConstants(0, 16, &vp.m[0][0], 0);
        cl->SetGraphicsRoot32BitConstants(0, 4, camv, 16);
        int curCull = 0;
        for (const DrawItem& d : sc.draws) {
            const int cull = sc.mats[d.material].doubleSided;
            if (cull != curCull) { cl->SetPipelineState(g_pso[cull]); curCull = cull; }
            cl->SetGraphicsRoot32BitConstants(0, 12, &gm[d.material], 20);
            cl->DrawIndexedInstanced(d.indexCount, 1, d.startIndex, d.baseVertex, 0);
        }

        const bool capture = !shot.empty() && viewFrame == shotWarm + shotFrames;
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
        ++viewFrame;
        ++statFrames;

        if (!shot.empty()) {
            if (viewFrame == shotWarm) { flush(); shotStart = nowSec(); }
            if (capture) {
                flush();
                const double secs = nowSec() - shotStart;
                shotSecsSum += secs;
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
                if (viewNo >= 3) {
                    rep("[bench] average over 3 views: %.1f FPS (%.2f ms/frame), %zu draws, %.2f M triangles, %ux%u, no frame limit, %u point lights + sun\n",
                        3.0 * shotFrames / shotSecsSum, shotSecsSum * 1000.0 / (3.0 * shotFrames), sc.draws.size(), sc.tris / 1.0e6, g_w, g_h, kLights);
                    done = true;
                }
            }
        } else if (t - statT >= 0.5) {
            DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
            if (ad3) ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi);
            const double fps = statFrames / (t - statT);
            wchar_t title[256];
            std::swprintf(title, 256, L"M1 Sponza PBR | %.1f FPS (%.2f ms) | draws %zu, %.2fM tris | textures %.0f MB | VRAM %llu/%llu MB",
                          fps, 1000.0 / std::max(fps, 0.001), sc.draws.size(), sc.tris / 1.0e6, texGpuBytes / 1048576.0,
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
