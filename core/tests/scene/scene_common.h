// CrossFire Reborn: code shared by the scene stages (M3 and later): glTF loading, image decoding with mips, helpers, math.
// Include from exactly one translation unit (it contains the tinygltf / stb implementations).
#pragma once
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
#include <functional>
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
std::string exeDir() {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p);
    return s.substr(0, s.find_last_of("\\/") + 1);
}
bool fileExists(const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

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

// Memory stress test: a size x size RGBA8 image with a full mip chain made from the base level of `src` (bilinear upscale plus a small
// deterministic per-pixel pattern, so every copy is unique). It is synthetic: it exercises texture MEMORY and bandwidth, not image quality.
void makeStressImage(const ImgData& src, int size, uint32_t seed, ImgData& d) {
    d.mips.clear(); d.mw.clear(); d.mh.clear();
    d.w = d.h = size;
    const int sw = src.mw[0], sh = src.mh[0];
    const std::vector<unsigned char>& sp = src.mips[0];
    std::vector<unsigned char> base(static_cast<size_t>(size) * size * 4);
    for (int y = 0; y < size; ++y) {
        const float fy = (y + 0.5f) * sh / size - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, sh - 1), y1 = std::min(y0 + 1, sh - 1);
        const float ty = std::clamp(fy - y0, 0.0f, 1.0f);
        for (int x = 0; x < size; ++x) {
            const float fx = (x + 0.5f) * sw / size - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, sw - 1), x1 = std::min(x0 + 1, sw - 1);
            const float tx = std::clamp(fx - x0, 0.0f, 1.0f);
            uint32_t h = (static_cast<uint32_t>(x) * 73856093u) ^ (static_cast<uint32_t>(y) * 19349663u) ^ seed;
            h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
            const int noise = static_cast<int>(h & 7u) - 3;
            for (int k = 0; k < 4; ++k) {
                const float a = sp[(static_cast<size_t>(y0) * sw + x0) * 4 + k] * (1 - tx) + sp[(static_cast<size_t>(y0) * sw + x1) * 4 + k] * tx;
                const float b = sp[(static_cast<size_t>(y1) * sw + x0) * 4 + k] * (1 - tx) + sp[(static_cast<size_t>(y1) * sw + x1) * 4 + k] * tx;
                float v = a * (1 - ty) + b * ty;
                if (k < 3) v += noise;
                base[(static_cast<size_t>(y) * size + x) * 4 + k] = static_cast<unsigned char>(std::clamp(v + 0.5f, 0.0f, 255.0f));
            }
        }
    }
    d.mips.push_back(std::move(base));
    d.mw.push_back(size); d.mh.push_back(size);
    int cw = size, ch = size;
    while (cw > 1 || ch > 1) {
        const int nw = std::max(1, cw / 2), nh = std::max(1, ch / 2);
        const std::vector<unsigned char>& sr = d.mips.back();
        std::vector<unsigned char> dst(static_cast<size_t>(nw) * nh * 4);
        for (int y = 0; y < nh; ++y) {
            const int y0 = std::min(2 * y, ch - 1), y1 = std::min(2 * y + 1, ch - 1);
            for (int x = 0; x < nw; ++x) {
                const int x0 = std::min(2 * x, cw - 1), x1 = std::min(2 * x + 1, cw - 1);
                for (int k = 0; k < 4; ++k) {
                    const int t = sr[(static_cast<size_t>(y0) * cw + x0) * 4 + k] + sr[(static_cast<size_t>(y0) * cw + x1) * 4 + k] +
                                  sr[(static_cast<size_t>(y1) * cw + x0) * 4 + k] + sr[(static_cast<size_t>(y1) * cw + x1) * 4 + k];
                    dst[(static_cast<size_t>(y) * nw + x) * 4 + k] = static_cast<unsigned char>((t + 2) / 4);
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
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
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
// right-handed orthographic projection, depth 0..1 (DirectXMath XMMatrixOrthographicOffCenterRH)
F4 orthoRH(float l, float r, float b, float t, float zn, float zf) {
    F4 m{};
    m.m[0][0] = 2.0f / (r - l);
    m.m[1][1] = 2.0f / (t - b);
    m.m[2][2] = 1.0f / (zn - zf);
    m.m[3][0] = (l + r) / (l - r);
    m.m[3][1] = (t + b) / (b - t);
    m.m[3][2] = zn / (zn - zf);
    m.m[3][3] = 1.0f;
    return m;
}
void hsv(float h, float s, float v, float* rgb) {
    const float c = v * s, hp = std::fmod(h, 1.0f) * 6.0f, x = c * (1 - std::fabs(std::fmod(hp, 2.0f) - 1));
    float r = 0, g = 0, b = 0;
    if (hp < 1) { r = c; g = x; } else if (hp < 2) { r = x; g = c; } else if (hp < 3) { g = c; b = x; }
    else if (hp < 4) { g = x; b = c; } else if (hp < 5) { r = x; b = c; } else { r = c; b = x; }
    const float m = v - c;
    rgb[0] = r + m; rgb[1] = g + m; rgb[2] = b + m;
}

} // namespace
