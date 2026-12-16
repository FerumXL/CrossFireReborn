// CrossFire Reborn - DX12 hook: one-frame trace (included by Dx12Hook.cpp inside its anonymous namespace).
//
// Enabled by the file  cfr_dx12_trace.txt  next to the game exe (its text may hold the number of frames to wait before the
// traced frame, default 600). Output: %LOCALAPPDATA%\CrossFireReborn\dx12_trace.txt (overwritten).
//
// Observation only: no GPU work is added, no call is changed. It records
//   * every resource the game creates (kind, heap type, size, format, flags, GPU address of buffers),
//   * every root signature (parameters, tables, unbounded ranges) and every command signature (is there GPU-address data),
//   * during exactly one frame (the span between two Present calls): draws, dispatches, ExecuteIndirect, copies, barriers,
//     render targets and viewports, descriptor writes, raw GPU addresses passed to the root signature / vertex / index
//     buffers, queue submissions, fences, and the pass structure (PIX event nesting, or the raw command timeline).
// It answers the questions Q1-Q6 of docs/MGPU_LAYER_DESIGN.md. It contains no GPU times (see the report header).

struct TrRes {
    uint64_t bytes = 0, va = 0;
    uint32_t flags = 0, fmt = 0, w = 0, h = 0, depth = 0, mips = 0, samples = 0;
    uint8_t kind = 0;   // 0 committed, 1 placed, 2 reserved
    uint8_t heap = 3;   // 0 default, 1 upload, 2 readback, 3 custom/unknown, 4 reserved (virtual)
    uint8_t dim = 0;    // 1 buffer, 2 tex1d, 3 tex2d, 4 tex3d
};
struct TrDesc { uintptr_t res; uint8_t kind; };   // kind 0 empty, 1 SRV, 2 UAV, 3 CBV (res = buffer), 4 sampler
struct TrHeapRec { uint64_t cpu = 0, gpu = 0; uint32_t count = 0, inc = 0; uint8_t type = 0; bool sv = false; std::vector<TrDesc> d; };
struct TrParamInfo { uint8_t type = 0; std::vector<std::pair<uint32_t, uint8_t>> ranges; std::string text; };   // type 0 table, 1 constants, 2 CBV, 3 SRV, 4 UAV
struct TrParamStat { uint64_t sets = 0, populated = 0, tex = 0, buf = 0, texBytes = 0; };
struct TrSig { std::string text; bool hasAddr = false; uint32_t index = 0; };
struct TrEv { uint8_t t; uint32_t a, b, c; uint64_t n; };
struct TrLs {
    std::vector<uint32_t> stack;
    uint32_t path = 0, vw = 0, vh = 0, rw = 0, rh = 0, nrt = 0, dsv = 0;
    std::vector<TrEv> ev;
    uint64_t draws = 0, disp = 0, ind = 0;
    uintptr_t rs[2] = {0, 0};          // current root signature (graphics, compute)
    uint64_t tbl[2][64] = {};          // GPU handle of the descriptor table set for each root parameter
};
struct TrDone { uintptr_t list; uint64_t draws, disp, ind; std::vector<TrEv> ev; };
struct TrDraw { uint64_t calls = 0, idx = 0, vtx = 0, inst = 0; };
struct TrPath { uint64_t draws = 0, disp = 0, groups = 0, ind = 0, copies = 0, barriers = 0; };
struct TrInd { uint64_t calls = 0, maxSum = 0, withCount = 0; };
struct TrQ { uint64_t exec = 0, lists = 0, signal = 0, wait = 0, tile = 0; };
struct TrCnt {
    uint64_t draws = 0, drawIdx = 0, idxSum = 0, vtxSum = 0, disp = 0, groups = 0, ind = 0;
    uint64_t copyBuf = 0, copyBufBytes = 0, copyFromUpload = 0, copyTex = 0, copyRes = 0;
    uint64_t barrierCalls = 0, bTrans = 0, bAlias = 0, bUav = 0, bSplit = 0;
    uint64_t execCalls = 0, execLists = 0, setHeaps = 0;
    uint64_t rootTbl[2] = {0, 0}, rootConst[2] = {0, 0}, rootConstDw[2] = {0, 0}, rootAddr[2][3] = {{0, 0, 0}, {0, 0, 0}};
    uint64_t addrResolved = 0, addrUnresolved = 0, vbv = 0, vbvViews = 0, ibv = 0, rtBinds = 0, viewports = 0;
    uint64_t dCbv = 0, dSrv = 0, dUav = 0, dSampler = 0, dCopyCalls = 0, dCopyDescs = 0;
    uint64_t srvBuf = 0, srvTex = 0, srvNull = 0, srvUnknown = 0, uavBuf = 0, uavTex = 0, uavUnknown = 0;
    uint64_t resetLists = 0, closeLists = 0;
};

CRITICAL_SECTION g_trCs;
volatile LONG g_trState = 0;          // 0 waiting, 1 recording the traced frame, 2 report pending, 3 done
volatile LONG64 g_trAfter = 600;      // frames to wait
uint64_t g_trFrameNo = 0;
double g_trFrameMs = 0;
uint32_t g_trNodeCount = 0;

std::unordered_map<uintptr_t, TrRes> g_trRes;
std::map<uint64_t, std::pair<uint64_t, uintptr_t>> g_trVa;        // buffer GPU address start -> (end, resource)
std::unordered_map<uintptr_t, uint8_t> g_trHeapType;
std::unordered_map<uintptr_t, int> g_trQueueType;
std::unordered_map<uintptr_t, TrSig> g_trSigs;                     // command signatures
std::unordered_map<uintptr_t, std::string> g_trRoots;              // root signatures
std::vector<std::string> g_trNames;
std::unordered_map<std::string, uint32_t> g_trNameId;
uint64_t g_trCreatedCommitted = 0, g_trCreatedPlaced = 0, g_trCreatedReserved = 0;

// per traced frame (reset when the frame starts)
std::unordered_map<void*, TrLs> g_trAct;
std::vector<TrDone> g_trDone;
std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>, TrDraw> g_fDraw;
std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, uint64_t> g_fDisp;
std::map<std::pair<uint32_t, uintptr_t>, TrInd> g_fInd;
std::map<uint32_t, TrPath> g_fPath;
std::map<std::pair<uintptr_t, int>, uint64_t> g_fRootUse;         // (root signature, 0 graphics / 1 compute)
std::map<uintptr_t, TrQ> g_fQ;
std::unordered_map<uintptr_t, uint8_t> g_fTouch;                   // resource -> access mask
TrCnt g_c;

// descriptor tracking (the descriptor lock g_trDescCs is never held while taking g_trCs; the report takes g_trCs first, then g_trDescCs)
CRITICAL_SECTION g_trDescCs;
std::vector<TrHeapRec*> g_trHeaps;
std::map<uint64_t, int> g_trHeapCpu, g_trHeapGpu;
uint32_t g_trInc[4] = {0, 0, 0, 0};
uint64_t g_trDescMiss = 0, g_trDescWrites = 0, g_trDescCopied = 0;
std::unordered_map<uintptr_t, std::vector<TrParamInfo>> g_trRootInfo;
std::unordered_set<uintptr_t> g_fDirect;                          // resources reached through the bounded part of descriptor tables this frame
std::map<std::pair<int, uint32_t>, uint64_t> g_fBind;             // (heap, start index) -> times an unbounded (bindless) table started there
std::map<std::pair<uintptr_t, uint32_t>, TrParamStat> g_fParam;   // (root signature, parameter)
std::vector<uint32_t> g_fDrawTexCount, g_fDrawTexKB, g_fDrawBufCount;
uint64_t g_fDrawSeq = 0, g_fDrawSampled = 0, g_fDrawNoTex = 0;

struct TrLock {
    TrLock() { EnterCriticalSection(&g_trCs); }
    ~TrLock() { LeaveCriticalSection(&g_trCs); }
};

uint32_t trIntern(const std::string& s) {   // lock held
    auto it = g_trNameId.find(s);
    if (it != g_trNameId.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(g_trNames.size());
    g_trNames.push_back(s);
    g_trNameId.emplace(s, id);
    return id;
}

uint32_t trPathOf(const std::vector<uint32_t>& stack) {   // lock held
    if (stack.empty()) return 0;
    std::string p;
    const size_t from = stack.size() > 6 ? stack.size() - 6 : 0;
    for (size_t i = from; i < stack.size(); ++i) {
        if (i > from) p += '/';
        p += g_trNames[stack[i]];
    }
    return trIntern(p);
}

void trPush(TrLs& s, uint8_t t, uint32_t a, uint32_t b, uint32_t c, uint64_t n = 1) {
    if (!s.ev.empty()) {
        TrEv& e = s.ev.back();
        if (e.t == t && e.a == a && e.b == b && e.c == c) { e.n += n; return; }
    }
    if (s.ev.size() < 3000) s.ev.push_back({t, a, b, c, n});
}

void trTouch(uintptr_t r, uint8_t mask) {   // lock held
    if (!r) return;
    if (g_fTouch.size() < 300000 || g_fTouch.count(r)) g_fTouch[r] |= mask;
}

uintptr_t trFindBuffer(uint64_t va) {   // lock held
    if (!va) return 0;
    auto it = g_trVa.upper_bound(va);
    if (it == g_trVa.begin()) return 0;
    --it;
    return va < it->second.first ? it->second.second : 0;
}

// ---- creation (always recorded while the marker file exists) -----------------------------------------------------------
void trRegister(void* res, const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* d, int kind, void* heap) {
    if (!res || !d) return;
    TrRes r;
    r.bytes = estimateBytes(*d);
    r.flags = static_cast<uint32_t>(d->Flags);
    r.fmt = static_cast<uint32_t>(d->Format);
    r.w = static_cast<uint32_t>(std::min<UINT64>(d->Width, 0xFFFFFFFFull));
    r.h = d->Height;
    r.depth = d->DepthOrArraySize;
    r.mips = d->MipLevels;
    r.samples = d->SampleDesc.Count;
    r.kind = static_cast<uint8_t>(kind);
    r.dim = d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1 : d->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 2 : d->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ? 3 : 4;
    if (r.dim == 1) r.va = static_cast<ID3D12Resource*>(res)->GetGPUVirtualAddress();
    TrLock lk;
    if (kind == 2) r.heap = 4;
    else if (kind == 1) {
        auto it = g_trHeapType.find(reinterpret_cast<uintptr_t>(heap));
        r.heap = it == g_trHeapType.end() ? 3 : it->second;
    } else if (hp) {
        r.heap = hp->Type == D3D12_HEAP_TYPE_DEFAULT ? 0 : hp->Type == D3D12_HEAP_TYPE_UPLOAD ? 1 : hp->Type == D3D12_HEAP_TYPE_READBACK ? 2 : 3;
    }
    if (kind == 0) ++g_trCreatedCommitted; else if (kind == 1) ++g_trCreatedPlaced; else ++g_trCreatedReserved;
    if (g_trRes.size() < 600000) g_trRes[reinterpret_cast<uintptr_t>(res)] = r;
    if (r.dim == 1 && r.va) {
        const uint64_t end = r.va + std::max<uint64_t>(r.bytes, 1);
        auto it = g_trVa.lower_bound(r.va);
        if (it != g_trVa.begin()) {   // a predecessor that reaches into the new range is stale (resource destroyed, address reused)
            auto p = std::prev(it);
            if (p->second.first > r.va) g_trVa.erase(p);
        }
        it = g_trVa.lower_bound(r.va);
        while (it != g_trVa.end() && it->first < end) it = g_trVa.erase(it);
        if (g_trVa.size() < 600000) g_trVa[r.va] = {end, reinterpret_cast<uintptr_t>(res)};
    }
}

void trHeap(void* heap, const D3D12_HEAP_DESC* d) {
    if (!heap || !d) return;
    TrLock lk;
    g_trHeapType[reinterpret_cast<uintptr_t>(heap)] = d->Properties.Type == D3D12_HEAP_TYPE_DEFAULT ? 0 : d->Properties.Type == D3D12_HEAP_TYPE_UPLOAD ? 1 : d->Properties.Type == D3D12_HEAP_TYPE_READBACK ? 2 : 3;
}

void trQueueType(void* q, int type) {
    TrLock lk;
    g_trQueueType[reinterpret_cast<uintptr_t>(q)] = type;
}

void trSig(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* d, bool hasRoot) {
    if (!sig || !d) return;
    TrSig s;
    char b[160];
    snprintf(b, sizeof(b), "stride %u, %s root signature:", d->ByteStride, hasRoot ? "with" : "no");
    s.text = b;
    for (UINT i = 0; i < d->NumArgumentDescs && i < 24; ++i) {
        const D3D12_INDIRECT_ARGUMENT_DESC& a = d->pArgumentDescs[i];
        const int t = static_cast<int>(a.Type);
        switch (t) {
            case 0: s.text += " DRAW"; break;
            case 1: s.text += " DRAW_INDEXED"; break;
            case 2: s.text += " DISPATCH"; break;
            case 3: snprintf(b, sizeof(b), " VERTEX_BUFFER_VIEW(slot %u)", a.VertexBuffer.Slot); s.text += b; s.hasAddr = true; break;
            case 4: s.text += " INDEX_BUFFER_VIEW"; s.hasAddr = true; break;
            case 5: snprintf(b, sizeof(b), " CONSTANT(root %u, dst %u, n %u)", a.Constant.RootParameterIndex, a.Constant.DestOffsetIn32BitValues, a.Constant.Num32BitValuesToSet); s.text += b; break;
            case 6: snprintf(b, sizeof(b), " CBV_ADDRESS(root %u)", a.ConstantBufferView.RootParameterIndex); s.text += b; s.hasAddr = true; break;
            case 7: snprintf(b, sizeof(b), " SRV_ADDRESS(root %u)", a.ShaderResourceView.RootParameterIndex); s.text += b; s.hasAddr = true; break;
            case 8: snprintf(b, sizeof(b), " UAV_ADDRESS(root %u)", a.UnorderedAccessView.RootParameterIndex); s.text += b; s.hasAddr = true; break;
            case 9: s.text += " DISPATCH_RAYS"; break;
            case 10: s.text += " DISPATCH_MESH"; break;
            default: snprintf(b, sizeof(b), " TYPE%d", t); s.text += b; break;
        }
    }
    TrLock lk;
    s.index = static_cast<uint32_t>(g_trSigs.size());
    g_trSigs[reinterpret_cast<uintptr_t>(sig)] = s;
}

void trRoot(void* rs, const void* blob, SIZE_T len) {
    if (!rs || !blob || !len) return;
    using DeserFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
    static DeserFn fn = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        if (HMODULE m = GetModuleHandleW(L"d3d12.dll")) fn = reinterpret_cast<DeserFn>(GetProcAddress(m, "D3D12CreateRootSignatureDeserializer"));
    }
    std::string t;
    std::vector<TrParamInfo> info;
    ID3D12RootSignatureDeserializer* des = nullptr;
    if (fn && SUCCEEDED(fn(blob, len, __uuidof(ID3D12RootSignatureDeserializer), reinterpret_cast<void**>(&des))) && des) {
        const D3D12_ROOT_SIGNATURE_DESC* rd = des->GetRootSignatureDesc();
        if (rd) {
            char b[96];
            snprintf(b, sizeof(b), "%u params:", rd->NumParameters);
            t = b;
            int unbounded = 0;
            for (UINT i = 0; i < rd->NumParameters; ++i) {
                const D3D12_ROOT_PARAMETER& p = rd->pParameters[i];
                TrParamInfo pi;
                switch (p.ParameterType) {
                    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                        pi.type = 0;
                        pi.text = "T[";
                        for (UINT j = 0; j < p.DescriptorTable.NumDescriptorRanges; ++j) {
                            const D3D12_DESCRIPTOR_RANGE& r = p.DescriptorTable.pDescriptorRanges[j];
                            const uint8_t rt = r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? 0 : r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? 1 : r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? 2 : 3;
                            const char c = "SUCM"[rt];
                            if (r.NumDescriptors == 0xFFFFFFFFu || r.NumDescriptors >= 1000) ++unbounded;
                            if (r.NumDescriptors == 0xFFFFFFFFu) snprintf(b, sizeof(b), "%s%c*", j ? "," : "", c);
                            else snprintf(b, sizeof(b), "%s%c%u", j ? "," : "", c, r.NumDescriptors);
                            pi.text += b;
                            if (r.RegisterSpace) { snprintf(b, sizeof(b), "@%u", r.RegisterSpace); pi.text += b; }
                            pi.ranges.emplace_back(r.NumDescriptors, rt);
                        }
                        pi.text += "]";
                        break;
                    }
                    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: pi.type = 1; snprintf(b, sizeof(b), "K%u", p.Constants.Num32BitValues); pi.text = b; break;
                    case D3D12_ROOT_PARAMETER_TYPE_CBV: pi.type = 2; pi.text = "cbv"; break;
                    case D3D12_ROOT_PARAMETER_TYPE_SRV: pi.type = 3; pi.text = "srv"; break;
                    case D3D12_ROOT_PARAMETER_TYPE_UAV: pi.type = 4; pi.text = "uav"; break;
                    default: pi.type = 5; pi.text = "?"; break;
                }
                if (t.size() < 560) { t += " "; t += pi.text; }
                info.push_back(std::move(pi));
            }
            snprintf(b, sizeof(b), " | static samplers %u, flags 0x%X, big/unbounded ranges %d", rd->NumStaticSamplers, static_cast<unsigned>(rd->Flags), unbounded);
            t += b;
        }
        des->Release();
    }
    if (t.empty()) { char b[64]; snprintf(b, sizeof(b), "(not parsed, %llu bytes)", static_cast<unsigned long long>(len)); t = b; }
    TrLock lk;
    g_trRoots[reinterpret_cast<uintptr_t>(rs)] = t;
    if (!info.empty()) g_trRootInfo[reinterpret_cast<uintptr_t>(rs)] = std::move(info);
}

// ---- descriptor heaps and descriptors ---------------------------------------------------------------------------------------
TrHeapRec* trHeapFind(const std::map<uint64_t, int>& m, uint64_t p, bool gpu) {   // descriptor lock held
    auto it = m.upper_bound(p);
    if (it == m.begin()) return nullptr;
    --it;
    TrHeapRec* h = g_trHeaps[static_cast<size_t>(it->second)];
    const uint64_t start = gpu ? h->gpu : h->cpu;
    return p < start + static_cast<uint64_t>(h->count) * h->inc ? h : nullptr;
}

void trDescHeap(ID3D12Device* dev, const D3D12_DESCRIPTOR_HEAP_DESC* desc, void* heapPtr) {
    if (!dev || !desc || !heapPtr) return;
    const uint32_t type = static_cast<uint32_t>(desc->Type);
    if (type > 3 || desc->NumDescriptors == 0 || desc->NumDescriptors > 4000000) return;
    ID3D12DescriptorHeap* heap = static_cast<ID3D12DescriptorHeap*>(heapPtr);
    TrHeapRec* r = new TrHeapRec;
    r->type = static_cast<uint8_t>(type);
    r->count = desc->NumDescriptors;
    r->sv = (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    r->cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (r->sv) r->gpu = heap->GetGPUDescriptorHandleForHeapStart().ptr;
    EnterCriticalSection(&g_trDescCs);
    if (!g_trInc[type]) g_trInc[type] = dev->GetDescriptorHandleIncrementSize(desc->Type);
    r->inc = g_trInc[type];
    if (!r->cpu || !r->inc) { LeaveCriticalSection(&g_trDescCs); delete r; return; }
    r->d.assign(r->count, TrDesc{0, 0});
    const int id = static_cast<int>(g_trHeaps.size());
    g_trHeaps.push_back(r);
    g_trHeapCpu[r->cpu] = id;
    if (r->sv && r->gpu) g_trHeapGpu[r->gpu] = id;
    LeaveCriticalSection(&g_trDescCs);
}

void trDescWrite(uint8_t kind, uintptr_t res, uint64_t cpuPtr) {
    EnterCriticalSection(&g_trDescCs);
    ++g_trDescWrites;
    TrHeapRec* h = trHeapFind(g_trHeapCpu, cpuPtr, false);
    if (h) h->d[static_cast<size_t>((cpuPtr - h->cpu) / h->inc)] = TrDesc{res, kind};
    else ++g_trDescMiss;
    LeaveCriticalSection(&g_trDescCs);
}

void trDescCopySimple(uint32_t n, uint64_t dst, uint64_t src) {
    EnterCriticalSection(&g_trDescCs);
    TrHeapRec* hd = trHeapFind(g_trHeapCpu, dst, false);
    TrHeapRec* hs = trHeapFind(g_trHeapCpu, src, false);
    if (hd && hs) {
        const uint64_t i0 = (dst - hd->cpu) / hd->inc, j0 = (src - hs->cpu) / hs->inc;
        for (uint32_t k = 0; k < n && i0 + k < hd->count && j0 + k < hs->count; ++k) hd->d[static_cast<size_t>(i0 + k)] = hs->d[static_cast<size_t>(j0 + k)];
        g_trDescCopied += n;
    } else {
        ++g_trDescMiss;
    }
    LeaveCriticalSection(&g_trDescCs);
}

void trDescCopyRanges(UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz) {
    if (!ds || !ss || nd > 4096 || ns > 4096) return;
    EnterCriticalSection(&g_trDescCs);
    UINT di = 0, si = 0, dOff = 0, sOff = 0;
    int guard = 0;
    while (di < nd && si < ns && ++guard < 20000) {
        const UINT dn = dsz ? dsz[di] : 1, sn = ssz ? ssz[si] : 1;
        if (dn == 0) { ++di; dOff = 0; continue; }
        if (sn == 0) { ++si; sOff = 0; continue; }
        const UINT m = std::min(dn - dOff, sn - sOff);
        TrHeapRec* hd = trHeapFind(g_trHeapCpu, ds[di].ptr, false);
        TrHeapRec* hs = trHeapFind(g_trHeapCpu, ss[si].ptr, false);
        if (hd && hs) {
            const uint64_t i0 = (ds[di].ptr - hd->cpu) / hd->inc + dOff, j0 = (ss[si].ptr - hs->cpu) / hs->inc + sOff;
            for (UINT k = 0; k < m && i0 + k < hd->count && j0 + k < hs->count; ++k) hd->d[static_cast<size_t>(i0 + k)] = hs->d[static_cast<size_t>(j0 + k)];
            g_trDescCopied += m;
        } else {
            ++g_trDescMiss;
        }
        dOff += m; sOff += m;
        if (dOff >= dn) { ++di; dOff = 0; }
        if (sOff >= sn) { ++si; sOff = 0; }
    }
    LeaveCriticalSection(&g_trDescCs);
}

// Reads n descriptors starting at a GPU descriptor handle of a shader-visible heap we know.
bool trTableRead(uint64_t gp, uint32_t n, std::vector<TrDesc>& out, int& heapId, uint32_t& startIdx) {
    bool ok = false;
    EnterCriticalSection(&g_trDescCs);
    auto it = g_trHeapGpu.upper_bound(gp);
    if (it != g_trHeapGpu.begin()) {
        --it;
        TrHeapRec* h = g_trHeaps[static_cast<size_t>(it->second)];
        if (gp < h->gpu + static_cast<uint64_t>(h->count) * h->inc) {
            const uint64_t idx = (gp - h->gpu) / h->inc;
            heapId = it->second;
            startIdx = static_cast<uint32_t>(idx);
            for (uint32_t k = 0; k < n && idx + k < h->count; ++k) out.push_back(h->d[static_cast<size_t>(idx + k)]);
            ok = true;
        }
    }
    LeaveCriticalSection(&g_trDescCs);
    return ok;
}

// What a sampled draw can reach through the bounded part of its graphics descriptor tables.
void trSampleDraw(void* l) {
    uintptr_t rs = 0;
    uint64_t tbl[64];
    std::vector<TrParamInfo> info;
    {
        TrLock lk;
        TrLs& s = g_trAct[l];
        rs = s.rs[0];
        std::memcpy(tbl, s.tbl[0], sizeof(tbl));
        auto it = g_trRootInfo.find(rs);
        if (!rs || it == g_trRootInfo.end()) return;
        info = it->second;
    }
    std::vector<uintptr_t> res;
    std::vector<TrDesc> ds;
    for (size_t p = 0; p < info.size() && p < 64; ++p) {
        if (info[p].type != 0 || !tbl[p]) continue;
        uint32_t bounded = 0;
        for (const auto& r : info[p].ranges) { if (r.first == 0xFFFFFFFFu) break; bounded += r.first; }
        if (!bounded) continue;
        if (bounded > 512) bounded = 512;
        ds.clear();
        int hid = -1; uint32_t st = 0;
        if (!trTableRead(tbl[p], bounded, ds, hid, st)) continue;
        for (const TrDesc& d : ds) if (d.res && d.kind >= 1 && d.kind <= 3) res.push_back(d.res);
    }
    std::sort(res.begin(), res.end());
    res.erase(std::unique(res.begin(), res.end()), res.end());
    TrLock lk;
    uint64_t texBytes = 0;
    uint32_t tex = 0, buf = 0;
    for (uintptr_t r : res) {
        auto it = g_trRes.find(r);
        if (it == g_trRes.end()) continue;
        const TrRes& x = it->second;
        if (x.dim == 1) ++buf;
        else if (!(x.flags & 3)) { ++tex; texBytes += x.bytes; }
    }
    ++g_fDrawSampled;
    if (!tex) ++g_fDrawNoTex;
    if (g_fDrawTexCount.size() < 4000) {
        g_fDrawTexCount.push_back(tex);
        g_fDrawTexKB.push_back(static_cast<uint32_t>(std::min<uint64_t>(texBytes >> 10, 0xFFFFFFFFull)));
        g_fDrawBufCount.push_back(buf);
    }
}

// ---- traced frame ------------------------------------------------------------------------------------------------------
void trResetFrame() {   // lock held
    g_trAct.clear(); g_trDone.clear(); g_fDraw.clear(); g_fDisp.clear(); g_fInd.clear(); g_fPath.clear();
    g_fRootUse.clear(); g_fQ.clear(); g_fTouch.clear();
    g_fDirect.clear(); g_fBind.clear(); g_fParam.clear(); g_fDrawTexCount.clear(); g_fDrawTexKB.clear(); g_fDrawBufCount.clear();
    g_fDrawSeq = 0; g_fDrawSampled = 0; g_fDrawNoTex = 0;
    g_c = TrCnt();
}

void trOnPresent() {
    if (g_trState == 0) {
        if (static_cast<LONG64>(g_frames) >= g_trAfter) {
            { TrLock lk; trResetFrame(); g_trFrameNo = g_frames; g_trFrameMs = g_lastDtMs; }
            InterlockedExchange(&g_trFrameActive, 1);
            g_trState = 1;
        }
    } else if (g_trState == 1) {
        InterlockedExchange(&g_trFrameActive, 0);
        g_trState = 2;
    }
}

void trDraw(void* l, bool indexed, uint32_t count, uint32_t inst) {
    bool sample = false;
    {
        TrLock lk;
        TrLs& s = g_trAct[l];
        ++g_c.draws;
        if (indexed) { ++g_c.drawIdx; g_c.idxSum += static_cast<uint64_t>(count) * inst; } else g_c.vtxSum += static_cast<uint64_t>(count) * inst;
        const auto key = std::make_tuple(s.path, s.vw, s.vh, s.rw, s.rh, s.nrt, s.dsv);
        if (g_fDraw.size() < 40000 || g_fDraw.count(key)) {
            TrDraw& d = g_fDraw[key];
            ++d.calls; d.inst += inst;
            if (indexed) d.idx += static_cast<uint64_t>(count) * inst; else d.vtx += static_cast<uint64_t>(count) * inst;
        }
        ++g_fPath[s.path].draws;
        ++s.draws;
        trPush(s, 1, 0, 0, 0);
        sample = (++g_fDrawSeq & 7) == 0;
    }
    if (sample) trSampleDraw(l);
}

void trDisp(void* l, uint32_t x, uint32_t y, uint32_t z) {
    TrLock lk;
    TrLs& s = g_trAct[l];
    ++g_c.disp;
    const uint64_t groups = static_cast<uint64_t>(x) * y * z;
    g_c.groups += groups;
    const auto key = std::make_tuple(s.path, x, y, z);
    if (g_fDisp.size() < 40000 || g_fDisp.count(key)) ++g_fDisp[key];
    TrPath& p = g_fPath[s.path];
    ++p.disp; p.groups += groups;
    ++s.disp;
    trPush(s, 2, x, y, z);
}

void trInd(void* l, void* sig, uint32_t maxCount, bool withCount) {
    TrLock lk;
    TrLs& s = g_trAct[l];
    ++g_c.ind;
    TrInd& d = g_fInd[{s.path, reinterpret_cast<uintptr_t>(sig)}];
    ++d.calls; d.maxSum += maxCount; if (withCount) ++d.withCount;
    ++g_fPath[s.path].ind;
    ++s.ind;
    auto it = g_trSigs.find(reinterpret_cast<uintptr_t>(sig));
    trPush(s, 3, it == g_trSigs.end() ? 0xFFFFFFFFu : it->second.index, 0, 0);
}

void trCopyBuf(void* l, void* dst, void* src, uint64_t n) {
    TrLock lk;
    TrLs& s = g_trAct[l];
    ++g_c.copyBuf; g_c.copyBufBytes += n;
    auto it = g_trRes.find(reinterpret_cast<uintptr_t>(src));
    if (it != g_trRes.end() && it->second.heap == 1) g_c.copyFromUpload += n;
    trTouch(reinterpret_cast<uintptr_t>(dst), 16);
    trTouch(reinterpret_cast<uintptr_t>(src), 16);
    ++g_fPath[s.path].copies;
    trPush(s, 4, 0, 0, 0);
}
void trCopyOther(void* l, void* dst, void* src, bool tex) {
    TrLock lk;
    TrLs& s = g_trAct[l];
    if (tex) ++g_c.copyTex; else ++g_c.copyRes;
    trTouch(reinterpret_cast<uintptr_t>(dst), 16);
    trTouch(reinterpret_cast<uintptr_t>(src), 16);
    ++g_fPath[s.path].copies;
    trPush(s, 4, 1, 0, 0);
}

void trBarrier(void* l, UINT n, const void* b) {
    if (!b || n == 0 || n >= 4096) return;
    const D3D12_RESOURCE_BARRIER* bb = static_cast<const D3D12_RESOURCE_BARRIER*>(b);
    TrLock lk;
    TrLs& s = g_trAct[l];
    ++g_c.barrierCalls;
    for (UINT i = 0; i < n; ++i) {
        if (bb[i].Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) ++g_c.bSplit;
        if (bb[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) { ++g_c.bTrans; trTouch(reinterpret_cast<uintptr_t>(bb[i].Transition.pResource), 1); }
        else if (bb[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) { ++g_c.bAlias; trTouch(reinterpret_cast<uintptr_t>(bb[i].Aliasing.pResourceBefore), 1); trTouch(reinterpret_cast<uintptr_t>(bb[i].Aliasing.pResourceAfter), 1); }
        else { ++g_c.bUav; trTouch(reinterpret_cast<uintptr_t>(bb[i].UAV.pResource), 1); }
    }
    g_fPath[s.path].barriers += n;
    trPush(s, 5, 0, 0, 0);
}

void trRts(void* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtv, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    uintptr_t rs[8] = {};
    UINT nr = 0;
    uintptr_t ds = 0;
    EnterCriticalSection(&g_regCs);
    if (rtv && n) {
        for (UINT i = 0; i < n && i < 8; ++i) {
            if (single && i > 0) break;
            auto v = g_viewToResource.find(rtv[i].ptr);
            if (v != g_viewToResource.end()) rs[nr++] = v->second;
        }
    }
    if (dsv) { auto v = g_viewToResource.find(dsv->ptr); if (v != g_viewToResource.end()) ds = v->second; }
    LeaveCriticalSection(&g_regCs);
    TrLock lk;
    TrLs& s = g_trAct[l];
    ++g_c.rtBinds;
    uint32_t w = 0, h = 0;
    const uintptr_t first = nr ? rs[0] : ds;
    auto it = g_trRes.find(first);
    if (it != g_trRes.end()) { w = it->second.w; h = it->second.h; }
    s.rw = w; s.rh = h; s.nrt = n; s.dsv = dsv ? 1 : 0;
    for (UINT i = 0; i < nr; ++i) trTouch(rs[i], 2);
    trTouch(ds, 2);
    trPush(s, 0, w, h, n | (dsv ? 0x100u : 0u));
}

void trViewports(void* l, UINT n, const D3D12_VIEWPORT* v) {
    if (!v || n == 0) return;
    TrLock lk;
    TrLs& s = g_trAct[l];
    ++g_c.viewports;
    s.vw = static_cast<uint32_t>(v[0].Width + 0.5f);
    s.vh = static_cast<uint32_t>(v[0].Height + 0.5f);
}

void trBegin(void* l, const std::string& name) {
    TrLock lk;
    TrLs& s = g_trAct[l];
    std::string n = name.size() > 48 ? name.substr(0, 48) : name;
    const uint32_t id = trIntern(n);
    s.stack.push_back(id);
    s.path = trPathOf(s.stack);
    trPush(s, 6, id, 0, 0);
}
void trEnd(void* l) {
    TrLock lk;
    TrLs& s = g_trAct[l];
    if (s.stack.empty()) return;
    s.stack.pop_back();
    s.path = trPathOf(s.stack);
    trPush(s, 7, 0, 0, 0);
}

void trClose(void* l) {
    TrLock lk;
    auto it = g_trAct.find(l);
    if (it == g_trAct.end()) return;
    ++g_c.closeLists;
    if (g_trDone.size() < 600 && (it->second.draws || it->second.disp || it->second.ind))
        g_trDone.push_back({reinterpret_cast<uintptr_t>(l), it->second.draws, it->second.disp, it->second.ind, std::move(it->second.ev)});
    g_trAct.erase(it);
}
void trResetList(void* l) {
    TrLock lk;
    ++g_c.resetLists;
    g_trAct.erase(l);
}

void trRootSig(void* l, void* rs, int compute) {
    TrLock lk;
    ++g_fRootUse[{reinterpret_cast<uintptr_t>(rs), compute}];
    TrLs& s = g_trAct[l];
    s.rs[compute] = reinterpret_cast<uintptr_t>(rs);
    std::memset(s.tbl[compute], 0, sizeof(s.tbl[compute]));
}
void trRootTable(void* l, int compute, UINT idx, uint64_t gp) {
    uintptr_t rs = 0;
    std::vector<std::pair<uint32_t, uint8_t>> ranges;
    {
        TrLock lk;
        TrLs& s = g_trAct[l];
        ++g_c.rootTbl[compute];
        if (idx < 64) s.tbl[compute][idx] = gp;
        rs = s.rs[compute];
        auto ri = g_trRootInfo.find(rs);
        if (!rs || ri == g_trRootInfo.end() || idx >= ri->second.size() || ri->second[idx].type != 0) return;
        ranges = ri->second[idx].ranges;
    }
    uint32_t bounded = 0, unbStart = 0;
    bool unb = false;
    for (const auto& r : ranges) {
        if (r.first == 0xFFFFFFFFu) { unb = true; unbStart = bounded; break; }
        bounded += r.first;
    }
    if (bounded > 512) bounded = 512;
    std::vector<TrDesc> ds;
    int hid = -1;
    uint32_t st = 0;
    const bool ok = trTableRead(gp, bounded, ds, hid, st);
    TrLock lk;
    TrParamStat& ps = g_fParam[{rs, idx}];
    ++ps.sets;
    if (!ok) return;   // heap not known (created before the hook) or not shader-visible
    for (const TrDesc& d : ds) {
        if (!d.res) continue;
        ++ps.populated;
        auto it = g_trRes.find(d.res);
        if (it != g_trRes.end()) {
            if (it->second.dim == 1) ++ps.buf;
            else { ++ps.tex; ps.texBytes += it->second.bytes; }
        }
        if (d.kind >= 1 && d.kind <= 3 && (g_fDirect.size() < 400000)) g_fDirect.insert(d.res);
    }
    if (unb) ++g_fBind[{hid, st + unbStart}];
}
void trRootConst(void* l, int compute, uint32_t dwords) {
    TrLock lk;
    ++g_c.rootConst[compute];
    g_c.rootConstDw[compute] += dwords;
}
void trRootAddr(void* l, int compute, int kind, uint64_t va) {
    TrLock lk;
    ++g_c.rootAddr[compute][kind];
    const uintptr_t r = trFindBuffer(va);
    if (r) { ++g_c.addrResolved; trTouch(r, 4); } else ++g_c.addrUnresolved;
}
void trVbv(void* l, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    if (!v) return;
    TrLock lk;
    ++g_c.vbv;
    for (UINT i = 0; i < n && i < 16; ++i) {
        ++g_c.vbvViews;
        const uintptr_t r = trFindBuffer(v[i].BufferLocation);
        if (r) { ++g_c.addrResolved; trTouch(r, 4); } else ++g_c.addrUnresolved;
    }
}
void trIbv(void* l, const D3D12_INDEX_BUFFER_VIEW* v) {
    if (!v) return;
    TrLock lk;
    ++g_c.ibv;
    const uintptr_t r = trFindBuffer(v->BufferLocation);
    if (r) { ++g_c.addrResolved; trTouch(r, 4); } else ++g_c.addrUnresolved;
}

void trExec(void* q, UINT n) {
    TrLock lk;
    ++g_c.execCalls; g_c.execLists += n;
    TrQ& e = g_fQ[reinterpret_cast<uintptr_t>(q)];
    ++e.exec; e.lists += n;
}
void trQueueOp(void* q, int what) {   // 0 signal, 1 wait, 2 tile mapping update
    TrLock lk;
    TrQ& e = g_fQ[reinterpret_cast<uintptr_t>(q)];
    if (what == 0) ++e.signal; else if (what == 1) ++e.wait; else ++e.tile;
}

// ---- hooks added by the trace (only patched when the marker file exists) -----------------------------------------------
inline bool trAct() { return g_trFrameActive != 0; }

HRESULT STDMETHODCALLTYPE hookClose(void* l) {
    if (trAct()) trClose(l);
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(void*)>(g_orig[9])(l);
}
HRESULT STDMETHODCALLTYPE hookReset(void* l, void* al, void* pso) {
    if (trAct()) trResetList(l);
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*)>(g_orig[10])(l, al, pso);
}
void STDMETHODCALLTYPE hookViewports(void* l, UINT n, const D3D12_VIEWPORT* v) {
    if (trAct()) trViewports(l, n, v);
    lsViewport(l, n, v);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_VIEWPORT*)>(g_orig[21])(l, n, v);
}
void STDMETHODCALLTYPE hookRsCompute(void* l, void* rs) {
    if (trAct()) trRootSig(l, rs, 1);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, void*)>(g_orig[29])(l, rs);
}
void STDMETHODCALLTYPE hookRsGraphics(void* l, void* rs) {
    if (trAct()) trRootSig(l, rs, 0);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, void*)>(g_orig[30])(l, rs);
}
void STDMETHODCALLTYPE hookTblCompute(void* l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    if (trAct()) trRootTable(l, 1, i, h.ptr);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>(g_orig[31])(l, i, h);
}
void STDMETHODCALLTYPE hookTblGraphics(void* l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    if (trAct()) trRootTable(l, 0, i, h.ptr);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>(g_orig[32])(l, i, h);
}
void STDMETHODCALLTYPE hookK1Compute(void* l, UINT i, UINT v, UINT o) {
    if (trAct()) trRootConst(l, 1, 1);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT)>(g_orig[33])(l, i, v, o);
}
void STDMETHODCALLTYPE hookK1Graphics(void* l, UINT i, UINT v, UINT o) {
    if (trAct()) trRootConst(l, 0, 1);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT)>(g_orig[34])(l, i, v, o);
}
void STDMETHODCALLTYPE hookKnCompute(void* l, UINT i, UINT n, const void* d, UINT o) {
    if (trAct()) trRootConst(l, 1, n);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*, UINT)>(g_orig[35])(l, i, n, d, o);
}
void STDMETHODCALLTYPE hookKnGraphics(void* l, UINT i, UINT n, const void* d, UINT o) {
    if (trAct()) trRootConst(l, 0, n);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*, UINT)>(g_orig[36])(l, i, n, d, o);
}
#define CFR_TR_ROOTVIEW(NAME, SLOT, COMPUTE, KIND) \
    void STDMETHODCALLTYPE NAME(void* l, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { \
        if (trAct()) trRootAddr(l, COMPUTE, KIND, va); \
        reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(g_orig[SLOT])(l, i, va); \
    }
CFR_TR_ROOTVIEW(hookCbvCompute, 37, 1, 0)
CFR_TR_ROOTVIEW(hookCbvGraphics, 38, 0, 0)
CFR_TR_ROOTVIEW(hookSrvCompute, 39, 1, 1)
CFR_TR_ROOTVIEW(hookSrvGraphics, 40, 0, 1)
CFR_TR_ROOTVIEW(hookUavCompute, 41, 1, 2)
CFR_TR_ROOTVIEW(hookUavGraphics, 42, 0, 2)
void STDMETHODCALLTYPE hookIbv(void* l, const D3D12_INDEX_BUFFER_VIEW* v) {
    if (trAct()) trIbv(l, v);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, const D3D12_INDEX_BUFFER_VIEW*)>(g_orig[43])(l, v);
}
void STDMETHODCALLTYPE hookVbv(void* l, UINT s, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    if (trAct()) trVbv(l, n, v);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*)>(g_orig[44])(l, s, n, v);
}
void STDMETHODCALLTYPE hookEndEvent(void* l) {
    if (trAct()) trEnd(l);
    reinterpret_cast<void(STDMETHODCALLTYPE*)(void*)>(g_orig[58])(l);
}

// device level
using RootSigFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using CmdSigFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
using CbvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using SrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using UavFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using SamplerFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDescSimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
RootSigFn g_trOrigRoot = nullptr;
CmdSigFn g_trOrigSig = nullptr;
CbvFn g_trOrigCbv = nullptr;
SrvFn g_trOrigSrv = nullptr;
UavFn g_trOrigUav = nullptr;
SamplerFn g_trOrigSampler = nullptr;
CopyDescFn g_trOrigCopy = nullptr;
CopyDescSimpleFn g_trOrigCopySimple = nullptr;

HRESULT STDMETHODCALLTYPE hookRootSigCreate(ID3D12Device* d, UINT mask, const void* blob, SIZE_T len, REFIID iid, void** out) {
    HRESULT hr = g_trOrigRoot(d, mask, blob, len, iid, out);
    if (SUCCEEDED(hr) && out && *out) trRoot(*out, blob, len);
    return hr;
}
HRESULT STDMETHODCALLTYPE hookCmdSigCreate(ID3D12Device* d, const D3D12_COMMAND_SIGNATURE_DESC* desc, ID3D12RootSignature* rs, REFIID iid, void** out) {
    HRESULT hr = g_trOrigSig(d, desc, rs, iid, out);
    if (SUCCEEDED(hr) && out && *out) trSig(*out, desc, rs != nullptr);
    return hr;
}
void trDescOp(int kind, ID3D12Resource* r, uint64_t cbvVa) {   // 0 cbv, 1 srv, 2 uav
    TrLock lk;
    if (kind == 0) {
        ++g_c.dCbv;
        trTouch(trFindBuffer(cbvVa), 8);
        return;
    }
    if (kind == 1) ++g_c.dSrv; else ++g_c.dUav;
    if (!r) { if (kind == 1) ++g_c.srvNull; return; }
    auto it = g_trRes.find(reinterpret_cast<uintptr_t>(r));
    if (it == g_trRes.end()) { if (kind == 1) ++g_c.srvUnknown; else ++g_c.uavUnknown; return; }
    const bool buf = it->second.dim == 1;
    if (kind == 1) { if (buf) ++g_c.srvBuf; else ++g_c.srvTex; } else { if (buf) ++g_c.uavBuf; else ++g_c.uavTex; }
    trTouch(reinterpret_cast<uintptr_t>(r), 8);
}
void STDMETHODCALLTYPE hookCbvCreate(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    uintptr_t cb = 0;
    if (desc && desc->BufferLocation) { TrLock lk; cb = trFindBuffer(desc->BufferLocation); }
    trDescWrite(3, cb, h.ptr);
    if (trAct()) trDescOp(0, nullptr, desc ? desc->BufferLocation : 0);
    g_trOrigCbv(d, desc, h);
}
void STDMETHODCALLTYPE hookSrvCreate(ID3D12Device* d, ID3D12Resource* r, const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    trDescWrite(1, reinterpret_cast<uintptr_t>(r), h.ptr);
    if (trAct()) trDescOp(1, r, 0);
    g_trOrigSrv(d, r, desc, h);
}
void STDMETHODCALLTYPE hookUavCreate(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* c, const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    trDescWrite(2, reinterpret_cast<uintptr_t>(r), h.ptr);
    if (trAct()) trDescOp(2, r, 0);
    g_trOrigUav(d, r, c, desc, h);
}
void STDMETHODCALLTYPE hookSamplerCreate(ID3D12Device* d, const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    trDescWrite(4, 0, h.ptr);
    if (trAct()) { TrLock lk; ++g_c.dSampler; }
    g_trOrigSampler(d, desc, h);
}
void STDMETHODCALLTYPE hookCopyDescs(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    trDescCopyRanges(nd, ds, dsz, ns, ss, ssz);
    if (trAct()) {
        uint64_t total = 0;
        for (UINT i = 0; i < nd && i < 4096; ++i) total += dsz ? dsz[i] : 1;
        TrLock lk;
        ++g_c.dCopyCalls; g_c.dCopyDescs += total;
    }
    g_trOrigCopy(d, nd, ds, dsz, ns, ss, ssz, t);
}
void STDMETHODCALLTYPE hookCopyDescsSimple(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    trDescCopySimple(n, dst.ptr, src.ptr);
    if (trAct()) { TrLock lk; ++g_c.dCopyCalls; g_c.dCopyDescs += n; }
    g_trOrigCopySimple(d, n, dst, src, t);
}

// command queue
using QSigFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
using QWaitFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
using QTileFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Resource*, UINT, const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*, ID3D12Heap*, UINT, const D3D12_TILE_RANGE_FLAGS*, const UINT*, const UINT*, D3D12_TILE_MAPPING_FLAGS);
QSigFn g_trOrigSignal = nullptr;
QWaitFn g_trOrigWait = nullptr;
QTileFn g_trOrigTile = nullptr;
HRESULT STDMETHODCALLTYPE hookQSignal(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v) {
    if (trAct()) trQueueOp(q, 0);
    return g_trOrigSignal(q, f, v);
}
HRESULT STDMETHODCALLTYPE hookQWait(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v) {
    if (trAct()) trQueueOp(q, 1);
    return g_trOrigWait(q, f, v);
}
void STDMETHODCALLTYPE hookQTile(ID3D12CommandQueue* q, ID3D12Resource* r, UINT n, const D3D12_TILED_RESOURCE_COORDINATE* c, const D3D12_TILE_REGION_SIZE* s, ID3D12Heap* h, UINT nr,
                                 const D3D12_TILE_RANGE_FLAGS* fl, const UINT* ho, const UINT* rc, D3D12_TILE_MAPPING_FLAGS f) {
    if (trAct()) trQueueOp(q, 2);
    g_trOrigTile(q, r, n, c, s, h, nr, fl, ho, rc, f);
}

// ---- CPU-visible upload data: do the CPU-written buffers hold bindless texture indices? ------------------------------------
std::unordered_map<uintptr_t, void*> g_trMapped;   // resource -> pointer returned by Map (removed on Unmap), guarded by g_trCs
long long g_trMapCalls = 0;
HRESULT(STDMETHODCALLTYPE* g_trOrigMapR)(void*, UINT, const D3D12_RANGE*, void**) = nullptr;
void(STDMETHODCALLTYPE* g_trOrigUnmapR)(void*, UINT, const D3D12_RANGE*) = nullptr;
HRESULT STDMETHODCALLTYPE hookMapR(void* r, UINT sub, const D3D12_RANGE* rd, void** data) {
    HRESULT hr = g_trOrigMapR(r, sub, rd, data);
    if (SUCCEEDED(hr) && data && *data && sub == 0) { TrLock lk; g_trMapped[reinterpret_cast<uintptr_t>(r)] = *data; ++g_trMapCalls; }
    return hr;
}
void STDMETHODCALLTYPE hookUnmapR(void* r, UINT sub, const D3D12_RANGE* w) {
    if (sub == 0) { TrLock lk; g_trMapped.erase(reinterpret_cast<uintptr_t>(r)); }
    g_trOrigUnmapR(r, sub, w);
}

void trPatch(ID3D12Device* dev, ID3D12CommandQueue* queue) {
    void** dv = *reinterpret_cast<void***>(dev);
    void* o = nullptr;
    int ok = 0;
    g_trNodeCount = dev->GetNodeCount();
    if (patchSlot(&dv[16], reinterpret_cast<void*>(&hookRootSigCreate), &o)) { g_trOrigRoot = reinterpret_cast<RootSigFn>(o); ++ok; }
    if (patchSlot(&dv[17], reinterpret_cast<void*>(&hookCbvCreate), &o)) { g_trOrigCbv = reinterpret_cast<CbvFn>(o); ++ok; }
    if (patchSlot(&dv[18], reinterpret_cast<void*>(&hookSrvCreate), &o)) { g_trOrigSrv = reinterpret_cast<SrvFn>(o); ++ok; }
    if (patchSlot(&dv[19], reinterpret_cast<void*>(&hookUavCreate), &o)) { g_trOrigUav = reinterpret_cast<UavFn>(o); ++ok; }
    if (patchSlot(&dv[22], reinterpret_cast<void*>(&hookSamplerCreate), &o)) { g_trOrigSampler = reinterpret_cast<SamplerFn>(o); ++ok; }
    if (patchSlot(&dv[23], reinterpret_cast<void*>(&hookCopyDescs), &o)) { g_trOrigCopy = reinterpret_cast<CopyDescFn>(o); ++ok; }
    if (patchSlot(&dv[24], reinterpret_cast<void*>(&hookCopyDescsSimple), &o)) { g_trOrigCopySimple = reinterpret_cast<CopyDescSimpleFn>(o); ++ok; }
    if (patchSlot(&dv[41], reinterpret_cast<void*>(&hookCmdSigCreate), &o)) { g_trOrigSig = reinterpret_cast<CmdSigFn>(o); ++ok; }
    void** qv = *reinterpret_cast<void***>(queue);
    if (patchSlot(&qv[8], reinterpret_cast<void*>(&hookQTile), &o)) { g_trOrigTile = reinterpret_cast<QTileFn>(o); ++ok; }
    if (patchSlot(&qv[14], reinterpret_cast<void*>(&hookQSignal), &o)) { g_trOrigSignal = reinterpret_cast<QSigFn>(o); ++ok; }
    if (patchSlot(&qv[15], reinterpret_cast<void*>(&hookQWait), &o)) { g_trOrigWait = reinterpret_cast<QWaitFn>(o); ++ok; }

    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&al)))) {
        if (SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl))) && cl) {
            void** v = *reinterpret_cast<void***>(cl);
            struct Slot { int idx; void* hook; };
            const Slot slots[] = {
                {9, reinterpret_cast<void*>(&hookClose)}, {10, reinterpret_cast<void*>(&hookReset)}, {21, reinterpret_cast<void*>(&hookViewports)},
                {29, reinterpret_cast<void*>(&hookRsCompute)}, {30, reinterpret_cast<void*>(&hookRsGraphics)},
                {31, reinterpret_cast<void*>(&hookTblCompute)}, {32, reinterpret_cast<void*>(&hookTblGraphics)},
                {33, reinterpret_cast<void*>(&hookK1Compute)}, {34, reinterpret_cast<void*>(&hookK1Graphics)},
                {35, reinterpret_cast<void*>(&hookKnCompute)}, {36, reinterpret_cast<void*>(&hookKnGraphics)},
                {37, reinterpret_cast<void*>(&hookCbvCompute)}, {38, reinterpret_cast<void*>(&hookCbvGraphics)},
                {39, reinterpret_cast<void*>(&hookSrvCompute)}, {40, reinterpret_cast<void*>(&hookSrvGraphics)},
                {41, reinterpret_cast<void*>(&hookUavCompute)}, {42, reinterpret_cast<void*>(&hookUavGraphics)},
                {43, reinterpret_cast<void*>(&hookIbv)}, {44, reinterpret_cast<void*>(&hookVbv)}, {58, reinterpret_cast<void*>(&hookEndEvent)}};
            for (const Slot& sl : slots) {
                if (patchSlot(&v[sl.idx], sl.hook, &o)) { g_orig[sl.idx] = o; ++ok; }
            }
            cl->Close();
            cl->Release();
        }
        al->Release();
    }
    {   // resource vtable (shared by all resources): Map / Unmap
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 256; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        if (SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r))) && r) {
            void** rv = *reinterpret_cast<void***>(r);
            void* oo = nullptr;
            if (patchSlot(&rv[8], reinterpret_cast<void*>(&hookMapR), &oo)) { g_trOrigMapR = reinterpret_cast<decltype(g_trOrigMapR)>(oo); ++ok; }
            if (patchSlot(&rv[9], reinterpret_cast<void*>(&hookUnmapR), &oo)) { g_trOrigUnmapR = reinterpret_cast<decltype(g_trOrigUnmapR)>(oo); ++ok; }
            r->Release();
        }
    }
    logf("frame trace: %d extra hooks installed (node count of the default adapter: %u)", ok, g_trNodeCount);
}

// ---- report ------------------------------------------------------------------------------------------------------------
void trAp(std::string& o, const char* fmt, ...) {
    char b[1400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    o += b;
}

const char* trFmt(uint32_t f) {
    switch (f) {
        case 0: return "UNKNOWN"; case 2: return "R32G32B32A32_FLOAT"; case 10: return "R16G16B16A16_FLOAT"; case 11: return "R16G16B16A16_UNORM";
        case 16: return "R32G32_FLOAT"; case 19: return "D32_FLOAT_S8X24"; case 24: return "R10G10B10A2_UNORM"; case 26: return "R11G11B10_FLOAT";
        case 28: return "R8G8B8A8_UNORM"; case 29: return "R8G8B8A8_SRGB"; case 34: return "R16G16_FLOAT"; case 40: return "D32_FLOAT"; case 41: return "R32_FLOAT";
        case 45: return "D24_S8"; case 54: return "R16_FLOAT"; case 55: return "D16_UNORM"; case 61: return "R8_UNORM"; case 71: return "BC1"; case 77: return "BC3";
        case 80: return "BC4"; case 83: return "BC5"; case 87: return "B8G8R8A8_UNORM"; case 95: return "BC6H"; case 98: return "BC7"; default: return nullptr;
    }
}
std::string trFmtS(uint32_t f) {
    if (const char* n = trFmt(f)) return n;
    char b[24];
    snprintf(b, sizeof(b), "fmt%u", f);
    return b;
}
std::string trFlagsS(uint32_t f) {
    std::string s;
    if (f & 0x1) s += "RT ";
    if (f & 0x2) s += "DS ";
    if (f & 0x4) s += "UAV ";
    if (f & 0x8) s += "noSRV ";
    if (f & 0x10) s += "xadapter ";
    if (f & 0x20) s += "simulAccess ";
    if (s.empty()) s = "-";
    else s.pop_back();
    return s;
}
const char* trHeapS(uint8_t h) { return h == 0 ? "default" : h == 1 ? "upload" : h == 2 ? "readback" : h == 4 ? "reserved" : "custom/?"; }
double trMb(uint64_t b) { return static_cast<double>(b) / 1048576.0; }

void trWriteReport() {
    TrLock lk;
    std::string o;
    trAp(o, "CrossFire Reborn - DX12 frame trace\r\n");
    trAp(o, "executable: %s\r\n", utf8(exePath()).c_str());
    trAp(o, "traced frame: after %llu presented frames, previous frame time %.2f ms, swap chain %ux%u, default-adapter node count %u\r\n",
         static_cast<unsigned long long>(g_trFrameNo), g_trFrameMs, g_width, g_height, g_trNodeCount);
    trAp(o, "NOTES: (1) no GPU times here: the frame is described by counts, sizes and structure. (2) 'created' resources are everything the game created since the hook\r\n");
    trAp(o, "started, destroyed ones are not removed (the hook does not see releases). (3) a resource read only through descriptors written earlier (bindless heaps) is\r\n");
    trAp(o, "NOT in the 'touched' sets; only barriers, render-target binds, raw GPU addresses, descriptor writes and copies in this frame are seen.\r\n\r\n");

    // 1 counters
    trAp(o, "== 1. one frame, totals\r\n");
    trAp(o, "command lists closed %llu (reset %llu), ExecuteCommandLists %llu calls / %llu lists\r\n", (unsigned long long)g_c.closeLists, (unsigned long long)g_c.resetLists, (unsigned long long)g_c.execCalls, (unsigned long long)g_c.execLists);
    trAp(o, "draws %llu (indexed %llu; indexed primitives-indices %llu, non-indexed vertices %llu), dispatches %llu (thread groups %llu), ExecuteIndirect %llu\r\n",
         (unsigned long long)g_c.draws, (unsigned long long)g_c.drawIdx, (unsigned long long)g_c.idxSum, (unsigned long long)g_c.vtxSum, (unsigned long long)g_c.disp, (unsigned long long)g_c.groups, (unsigned long long)g_c.ind);
    trAp(o, "copies: buffer %llu (%.1f MB, of which from upload heaps %.1f MB), texture %llu, whole-resource %llu\r\n", (unsigned long long)g_c.copyBuf, trMb(g_c.copyBufBytes), trMb(g_c.copyFromUpload), (unsigned long long)g_c.copyTex, (unsigned long long)g_c.copyRes);
    trAp(o, "barriers: calls %llu, transitions %llu, aliasing %llu, UAV %llu, split (begin/end) %llu\r\n", (unsigned long long)g_c.barrierCalls, (unsigned long long)g_c.bTrans, (unsigned long long)g_c.bAlias, (unsigned long long)g_c.bUav, (unsigned long long)g_c.bSplit);
    trAp(o, "render-target binds %llu, viewport sets %llu\r\n", (unsigned long long)g_c.rtBinds, (unsigned long long)g_c.viewports);
    trAp(o, "root bindings: descriptor tables graphics %llu / compute %llu; root constants calls graphics %llu (%llu dwords) / compute %llu (%llu dwords)\r\n",
         (unsigned long long)g_c.rootTbl[0], (unsigned long long)g_c.rootTbl[1], (unsigned long long)g_c.rootConst[0], (unsigned long long)g_c.rootConstDw[0], (unsigned long long)g_c.rootConst[1], (unsigned long long)g_c.rootConstDw[1]);
    trAp(o, "raw GPU addresses given to the root signature: graphics CBV %llu SRV %llu UAV %llu | compute CBV %llu SRV %llu UAV %llu\r\n",
         (unsigned long long)g_c.rootAddr[0][0], (unsigned long long)g_c.rootAddr[0][1], (unsigned long long)g_c.rootAddr[0][2], (unsigned long long)g_c.rootAddr[1][0], (unsigned long long)g_c.rootAddr[1][1], (unsigned long long)g_c.rootAddr[1][2]);
    trAp(o, "vertex-buffer sets %llu (%llu views), index-buffer sets %llu; addresses (root + vertex + index) resolved to a known buffer %llu, unresolved %llu\r\n",
         (unsigned long long)g_c.vbv, (unsigned long long)g_c.vbvViews, (unsigned long long)g_c.ibv, (unsigned long long)g_c.addrResolved, (unsigned long long)g_c.addrUnresolved);
    trAp(o, "descriptor writes: CBV %llu, SRV %llu (buffer %llu, texture %llu, null %llu, unknown %llu), UAV %llu (buffer %llu, texture %llu, unknown %llu), sampler %llu; descriptor copy calls %llu moving %llu descriptors\r\n",
         (unsigned long long)g_c.dCbv, (unsigned long long)g_c.dSrv, (unsigned long long)g_c.srvBuf, (unsigned long long)g_c.srvTex, (unsigned long long)g_c.srvNull, (unsigned long long)g_c.srvUnknown,
         (unsigned long long)g_c.dUav, (unsigned long long)g_c.uavBuf, (unsigned long long)g_c.uavTex, (unsigned long long)g_c.uavUnknown, (unsigned long long)g_c.dSampler, (unsigned long long)g_c.dCopyCalls, (unsigned long long)g_c.dCopyDescs);
    trAp(o, "queues used this frame:\r\n");
    for (const auto& kv : g_fQ) {
        auto qt = g_trQueueType.find(kv.first);
        const int t = qt == g_trQueueType.end() ? -1 : qt->second;
        trAp(o, "  queue %p type %s: ExecuteCommandLists %llu (%llu lists), Signal %llu, Wait %llu, UpdateTileMappings %llu\r\n", reinterpret_cast<void*>(kv.first),
             t == D3D12_COMMAND_LIST_TYPE_DIRECT ? "direct" : t == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute" : t == D3D12_COMMAND_LIST_TYPE_COPY ? "copy" : "unknown",
             (unsigned long long)kv.second.exec, (unsigned long long)kv.second.lists, (unsigned long long)kv.second.signal, (unsigned long long)kv.second.wait, (unsigned long long)kv.second.tile);
    }

    // 2 passes
    trAp(o, "\r\n== 2. passes (PIX event nesting; '(no marker)' = outside any event). Per pass: draws, dispatches (thread groups), ExecuteIndirect, copies, barriers\r\n");
    {
        std::vector<std::pair<uint64_t, uint32_t>> v;
        for (const auto& kv : g_fPath) v.emplace_back(kv.second.draws + kv.second.disp + kv.second.ind + kv.second.copies, kv.first);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        int n = 0;
        for (const auto& e : v) {
            if (++n > 70) break;
            const TrPath& p = g_fPath[e.second];
            trAp(o, "  %-60.60s draws %6llu | disp %5llu (groups %llu) | indirect %4llu | copies %4llu | barriers %5llu\r\n", g_trNames[e.second].c_str(), (unsigned long long)p.draws,
                 (unsigned long long)p.disp, (unsigned long long)p.groups, (unsigned long long)p.ind, (unsigned long long)p.copies, (unsigned long long)p.barriers);
        }
        trAp(o, "  (%zu distinct pass paths)\r\n", g_fPath.size());
    }

    // 3 draw targets
    trAp(o, "\r\n== 3. draw calls by target: viewport WxH | first render target WxH | color targets | depth | which pass. Shows which draws are screen-sized and which are not\r\n");
    {
        std::vector<std::pair<uint64_t, decltype(g_fDraw)::const_iterator>> v;
        for (auto it = g_fDraw.begin(); it != g_fDraw.end(); ++it) v.emplace_back(it->second.calls, it);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        int n = 0;
        for (const auto& e : v) {
            if (++n > 60) break;
            const auto& k = e.second->first;
            trAp(o, "  vp %5ux%-5u rt %5ux%-5u color %u depth %u | draws %6llu inst %7llu idx %10llu vtx %9llu | %.50s\r\n", std::get<1>(k), std::get<2>(k), std::get<3>(k), std::get<4>(k),
                 std::get<5>(k) & 0xFF, std::get<6>(k), (unsigned long long)e.second->second.calls, (unsigned long long)e.second->second.inst, (unsigned long long)e.second->second.idx,
                 (unsigned long long)e.second->second.vtx, g_trNames[std::get<0>(k)].c_str());
        }
    }

    // 4 dispatches
    trAp(o, "\r\n== 4. dispatch shapes (thread groups x y z), count | pass\r\n");
    {
        std::vector<std::pair<uint64_t, decltype(g_fDisp)::const_iterator>> v;
        for (auto it = g_fDisp.begin(); it != g_fDisp.end(); ++it) v.emplace_back(it->second, it);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        int n = 0;
        for (const auto& e : v) {
            if (++n > 50) break;
            const auto& k = e.second->first;
            trAp(o, "  %5u x %-5u x %-4u  x%-5llu | %.60s\r\n", std::get<1>(k), std::get<2>(k), std::get<3>(k), (unsigned long long)e.first, g_trNames[std::get<0>(k)].c_str());
        }
    }

    // 5 indirect
    trAp(o, "\r\n== 5. ExecuteIndirect: pass | command signature | calls | average max-count | with GPU-written count buffer\r\n");
    for (const auto& kv : g_fInd) {
        auto s = g_trSigs.find(kv.first.second);
        trAp(o, "  %.44s | sig#%u %s | calls %llu avg-max %.0f count-buffer %llu\r\n", g_trNames[kv.first.first].c_str(), s == g_trSigs.end() ? 0xFFFFu : s->second.index,
             s == g_trSigs.end() ? "(unknown signature)" : (s->second.hasAddr ? "[CONTAINS GPU ADDRESSES]" : "[no addresses]"), (unsigned long long)kv.second.calls,
             kv.second.calls ? static_cast<double>(kv.second.maxSum) / static_cast<double>(kv.second.calls) : 0.0, (unsigned long long)kv.second.withCount);
    }
    trAp(o, "\r\n== 6. all command signatures created by the game (%zu)\r\n", g_trSigs.size());
    {
        std::vector<std::pair<uint32_t, const TrSig*>> v;
        for (const auto& kv : g_trSigs) v.emplace_back(kv.second.index, &kv.second);
        std::sort(v.begin(), v.end());
        for (const auto& e : v) trAp(o, "  sig#%u %s%s\r\n", e.first, e.second->text.c_str(), e.second->hasAddr ? "   <-- GPU ADDRESSES in arguments" : "");
    }

    // 7 root signatures
    trAp(o, "\r\n== 7. root signatures: created %zu; used this frame (set calls):\r\n", g_trRoots.size());
    {
        std::vector<std::pair<uint64_t, std::pair<uintptr_t, int>>> v;
        for (const auto& kv : g_fRootUse) v.emplace_back(kv.second, kv.first);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        int n = 0;
        for (const auto& e : v) {
            if (++n > 25) break;
            auto r = g_trRoots.find(e.second.first);
            trAp(o, "  %5llu x %s %p: %s\r\n", (unsigned long long)e.first, e.second.second ? "compute " : "graphics", reinterpret_cast<void*>(e.second.first), r == g_trRoots.end() ? "(created before the hook or not parsed)" : r->second.c_str());
        }
    }

    // 8 inventory
    trAp(o, "\r\n== 8. resources created (committed %llu, placed %llu, reserved %llu; see note 2)\r\n", (unsigned long long)g_trCreatedCommitted, (unsigned long long)g_trCreatedPlaced, (unsigned long long)g_trCreatedReserved);
    {
        struct Agg { uint64_t n = 0, bytes = 0, touchedN = 0, touchedBytes = 0; };
        std::map<std::tuple<int, int, int, int>, Agg> a;   // kind, heap, dim class (1 buffer / 3 texture), flag class (0 none, 1 RT/DS, 2 UAV)
        uint64_t bucketN[5] = {}, bucketB[5] = {};
        for (const auto& kv : g_trRes) {
            const TrRes& r = kv.second;
            const int fc = (r.flags & 3) ? 1 : (r.flags & 4) ? 2 : 0;
            Agg& g = a[{r.kind, r.heap, r.dim == 1 ? 1 : 3, fc}];
            ++g.n; g.bytes += r.bytes;
            auto t = g_fTouch.find(kv.first);
            if (t != g_fTouch.end()) { ++g.touchedN; g.touchedBytes += r.bytes; }
            if (r.heap == 0) {
                const int b = r.bytes < 65536 ? 0 : r.bytes < (1u << 20) ? 1 : r.bytes < (16u << 20) ? 2 : r.bytes < (64u << 20) ? 3 : 4;
                ++bucketN[b]; bucketB[b] += r.bytes;
            }
        }
        trAp(o, "  kind      heap      type     flags  |  count      MB   | touched this frame: count   MB\r\n");
        for (const auto& kv : a) {
            const auto& k = kv.first;
            trAp(o, "  %-9s %-9s %-8s %-6s | %7llu %9.1f | %7llu %9.1f\r\n", std::get<0>(k) == 0 ? "committed" : std::get<0>(k) == 1 ? "placed" : "reserved", trHeapS(static_cast<uint8_t>(std::get<1>(k))),
                 std::get<2>(k) == 1 ? "buffer" : "texture", std::get<3>(k) == 1 ? "RT/DS" : std::get<3>(k) == 2 ? "UAV" : "-", (unsigned long long)kv.second.n, trMb(kv.second.bytes),
                 (unsigned long long)kv.second.touchedN, trMb(kv.second.touchedBytes));
        }
        trAp(o, "  default-heap resources by size: <64KB %llu (%.0f MB), <1MB %llu (%.0f MB), <16MB %llu (%.0f MB), <64MB %llu (%.0f MB), >=64MB %llu (%.0f MB)\r\n", (unsigned long long)bucketN[0], trMb(bucketB[0]),
             (unsigned long long)bucketN[1], trMb(bucketB[1]), (unsigned long long)bucketN[2], trMb(bucketB[2]), (unsigned long long)bucketN[3], trMb(bucketB[3]), (unsigned long long)bucketN[4], trMb(bucketB[4]));
        uint64_t touchBy[5] = {}, touchByB[5] = {};
        for (const auto& kv : g_fTouch) {
            auto r = g_trRes.find(kv.first);
            const uint64_t b = r == g_trRes.end() ? 0 : r->second.bytes;
            for (int i = 0; i < 5; ++i) if (kv.second & (1u << i)) { ++touchBy[i]; touchByB[i] += b; }
        }
        trAp(o, "  resources touched this frame by: barrier %llu (%.0f MB), render-target bind %llu (%.0f MB), raw GPU address %llu (%.0f MB), descriptor write %llu (%.0f MB), copy %llu (%.0f MB)\r\n",
             (unsigned long long)touchBy[0], trMb(touchByB[0]), (unsigned long long)touchBy[1], trMb(touchByB[1]), (unsigned long long)touchBy[2], trMb(touchByB[2]), (unsigned long long)touchBy[3], trMb(touchByB[3]),
             (unsigned long long)touchBy[4], trMb(touchByB[4]));
        std::vector<std::pair<uint64_t, uintptr_t>> big;
        for (const auto& kv : g_trRes) if (kv.second.heap == 0 || kv.second.heap == 4) big.emplace_back(kv.second.bytes, kv.first);
        std::sort(big.begin(), big.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        trAp(o, "  largest default-heap / reserved resources:\r\n");
        int n = 0;
        for (const auto& e : big) {
            if (++n > 40) break;
            const TrRes& r = g_trRes[e.second];
            auto t = g_fTouch.find(e.second);
            trAp(o, "    %9.1f MB %-9s %-7s %5ux%-5u x%-4u mips %-2u %-18s samples %u flags %-12s touched %s%s%s%s%s\r\n", trMb(r.bytes), r.kind == 0 ? "committed" : r.kind == 1 ? "placed" : "reserved",
                 r.dim == 1 ? "buffer" : r.dim == 3 ? "tex2d" : r.dim == 4 ? "tex3d" : "tex1d", r.w, r.h, r.depth, r.mips, trFmtS(r.fmt).c_str(), r.samples, trFlagsS(r.flags).c_str(),
                 t == g_fTouch.end() ? "no" : "", (t != g_fTouch.end() && (t->second & 1)) ? "barrier " : "", (t != g_fTouch.end() && (t->second & 2)) ? "rt " : "",
                 (t != g_fTouch.end() && (t->second & 4)) ? "addr " : "", (t != g_fTouch.end() && (t->second & 24)) ? "desc/copy" : "");
        }
    }

    // 9 timeline of the largest lists
    trAp(o, "\r\n== 9. timeline of the largest command lists (raw command order; useful when the game writes no PIX events)\r\n");
    {
        std::vector<size_t> idx(g_trDone.size());
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
        std::sort(idx.begin(), idx.end(), [](size_t a, size_t b) {
            const TrDone& x = g_trDone[a]; const TrDone& y = g_trDone[b];
            return x.draws + x.disp + x.ind > y.draws + y.disp + y.ind;
        });
        for (size_t k = 0; k < idx.size() && k < 4; ++k) {
            const TrDone& d = g_trDone[idx[k]];
            trAp(o, " list %p: draws %llu dispatches %llu indirect %llu, %zu events\r\n", reinterpret_cast<void*>(d.list), (unsigned long long)d.draws, (unsigned long long)d.disp, (unsigned long long)d.ind, d.ev.size());
            int depth = 0, shown = 0;
            for (const TrEv& e : d.ev) {
                if (++shown > 220) { trAp(o, "   ...\r\n"); break; }
                std::string pad(static_cast<size_t>(std::min(depth, 12)) * 2 + 3, ' ');
                switch (e.t) {
                    case 0: trAp(o, "%sRT %ux%u colors %u depth %u x%llu\r\n", pad.c_str(), e.a, e.b, e.c & 0xFF, (e.c >> 8) & 1, (unsigned long long)e.n); break;
                    case 1: trAp(o, "%sdraw x%llu\r\n", pad.c_str(), (unsigned long long)e.n); break;
                    case 2: trAp(o, "%sdispatch %u,%u,%u x%llu\r\n", pad.c_str(), e.a, e.b, e.c, (unsigned long long)e.n); break;
                    case 3: trAp(o, "%sExecuteIndirect sig#%u x%llu\r\n", pad.c_str(), e.a, (unsigned long long)e.n); break;
                    case 4: trAp(o, "%scopy%s x%llu\r\n", pad.c_str(), e.a ? " (texture/resource)" : " (buffer)", (unsigned long long)e.n); break;
                    case 5: trAp(o, "%sbarrier call x%llu\r\n", pad.c_str(), (unsigned long long)e.n); break;
                    case 6:
                        if (e.n > 1) trAp(o, "%s[%s] x%llu (nested)\r\n", pad.c_str(), e.a < g_trNames.size() ? g_trNames[e.a].c_str() : "?", (unsigned long long)e.n);
                        else trAp(o, "%s[%s]\r\n", pad.c_str(), e.a < g_trNames.size() ? g_trNames[e.a].c_str() : "?");
                        depth += static_cast<int>(std::min<uint64_t>(e.n, 12));
                        break;
                    case 7: depth = std::max(0, depth - static_cast<int>(std::min<uint64_t>(e.n, 64))); break;
                    default: break;
                }
            }
        }
    }

    // 10 descriptors
    trAp(o, "\r\n== 10. descriptors (heap contents are read when the report is written, a moment after the traced frame)\r\n");
    {
        EnterCriticalSection(&g_trDescCs);
        trAp(o, "tracked: %zu descriptor heaps, %llu descriptor writes, %llu descriptors copied, %llu operations on heaps the hook did not see (created before it)\r\n", g_trHeaps.size(),
             (unsigned long long)g_trDescWrites, (unsigned long long)g_trDescCopied, (unsigned long long)g_trDescMiss);
        struct Sum { uint64_t n[4] = {0, 0, 0, 0}, b[4] = {0, 0, 0, 0}; };
        auto cls = [&](uintptr_t r, int& c) -> uint64_t {
            auto it = g_trRes.find(r);
            if (it == g_trRes.end()) { c = 3; return 0; }
            c = it->second.dim == 1 ? 0 : (it->second.flags & 7) ? 2 : 1;
            return it->second.bytes;
        };
        auto line = [&](const Sum& s) {
            char b[300];
            snprintf(b, sizeof(b), "textures %llu (%.0f MB), buffers %llu (%.0f MB), render-target/UAV/depth textures %llu (%.0f MB), unknown %llu", (unsigned long long)s.n[1], trMb(s.b[1]), (unsigned long long)s.n[0],
                     trMb(s.b[0]), (unsigned long long)s.n[2], trMb(s.b[2]), (unsigned long long)s.n[3]);
            return std::string(b);
        };
        auto scan = [&](const TrHeapRec& h, uint32_t from, std::unordered_set<uintptr_t>& seen, Sum& s, uint64_t& populated) {
            for (uint32_t i = from; i < h.count; ++i) {
                const TrDesc& d = h.d[i];
                if (!d.res) continue;
                ++populated;
                if (!seen.insert(d.res).second) continue;
                int c = 0;
                const uint64_t bytes = cls(d.res, c);
                ++s.n[c]; s.b[c] += bytes;
            }
        };
        trAp(o, "heaps with content:\r\n");
        for (size_t i = 0; i < g_trHeaps.size(); ++i) {
            const TrHeapRec& h = *g_trHeaps[i];
            std::unordered_set<uintptr_t> seen;
            Sum s;
            uint64_t pop = 0;
            scan(h, 0, seen, s, pop);
            if (!pop) continue;
            trAp(o, "  heap %zu %s%s size %u, filled %llu: %s\r\n", i, h.type == 0 ? "CBV/SRV/UAV" : h.type == 1 ? "sampler" : h.type == 2 ? "RTV" : "DSV", h.sv ? " shader-visible" : "", h.count,
                 (unsigned long long)pop, line(s).c_str());
        }
        // resources reached directly (bounded part of descriptor tables) this frame
        Sum direct;
        for (uintptr_t r : g_fDirect) { int c = 0; const uint64_t bytes = cls(r, c); ++direct.n[c]; direct.b[c] += bytes; }
        trAp(o, "reached through the BOUNDED part of descriptor tables this frame (%llu graphics + %llu compute table sets): %s\r\n", (unsigned long long)g_c.rootTbl[0], (unsigned long long)g_c.rootTbl[1], line(direct).c_str());
        // bindless: unbounded ranges
        std::unordered_set<uintptr_t> bindAll;
        trAp(o, "unbounded (bindless) tables bound this frame: heap, start index, times set -> what lies from that index to the end of the heap\r\n");
        int shown = 0;
        for (const auto& kv : g_fBind) {
            if (kv.first.first < 0 || static_cast<size_t>(kv.first.first) >= g_trHeaps.size()) continue;
            const TrHeapRec& h = *g_trHeaps[static_cast<size_t>(kv.first.first)];
            std::unordered_set<uintptr_t> seen;
            Sum s;
            uint64_t pop = 0;
            scan(h, kv.first.second, seen, s, pop);
            for (uintptr_t r : seen) bindAll.insert(r);
            if (++shown <= 24) trAp(o, "  heap %d start %u x%llu: region %u descriptors, filled %llu: %s\r\n", kv.first.first, kv.first.second, (unsigned long long)kv.second, h.count - kv.first.second, (unsigned long long)pop, line(s).c_str());
        }
        Sum all;
        for (uintptr_t r : bindAll) { int c = 0; const uint64_t bytes = cls(r, c); ++all.n[c]; all.b[c] += bytes; }
        uint64_t both = 0, bothBytes = 0;
        for (uintptr_t r : g_fDirect) if (bindAll.count(r)) { int c = 0; const uint64_t bytes = cls(r, c); if (c == 1) { ++both; bothBytes += bytes; } }
        trAp(o, "union of everything reachable through unbounded tables: %s\r\n", line(all).c_str());
        trAp(o, "textures reachable BOTH directly and through bindless: %llu (%.0f MB)\r\n", (unsigned long long)both, trMb(bothBytes));
        LeaveCriticalSection(&g_trDescCs);

        trAp(o, "per root parameter (parameter text, sets this frame, average filled descriptors, textures and buffers per set, average texture MB per set):\r\n");
        std::vector<std::pair<uint64_t, std::pair<uintptr_t, uint32_t>>> pv;
        for (const auto& kv : g_fParam) pv.emplace_back(kv.second.sets, kv.first);
        std::sort(pv.begin(), pv.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        int pn = 0;
        for (const auto& e : pv) {
            if (++pn > 40) break;
            const TrParamStat& ps = g_fParam[e.second];
            auto ri = g_trRootInfo.find(e.second.first);
            const std::string txt = (ri != g_trRootInfo.end() && e.second.second < ri->second.size()) ? ri->second[e.second.second].text : "?";
            const double n = static_cast<double>(std::max<uint64_t>(ps.sets, 1));
            trAp(o, "  rs %p param %2u %-18.18s sets %6llu | filled %.1f | textures %.1f buffers %.1f | texture MB %.2f\r\n", reinterpret_cast<void*>(e.second.first), e.second.second, txt.c_str(),
                 (unsigned long long)ps.sets, static_cast<double>(ps.populated) / n, static_cast<double>(ps.tex) / n, static_cast<double>(ps.buf) / n, trMb(ps.texBytes) / n);
        }
        // sampled draws
        auto pct = [](std::vector<uint32_t> v, double p) -> uint32_t {
            if (v.empty()) return 0;
            std::sort(v.begin(), v.end());
            return v[static_cast<size_t>(p * static_cast<double>(v.size() - 1))];
        };
        trAp(o, "sampled draws (every 8th, %llu): textures reachable directly per draw p50 %u p90 %u max %u p99 %u; texture KB per draw p50 %u p90 %u max %u; buffers per draw p50 %u; draws with no direct texture %llu\r\n",
             (unsigned long long)g_fDrawSampled, pct(g_fDrawTexCount, 0.5), pct(g_fDrawTexCount, 0.9), pct(g_fDrawTexCount, 1.0), pct(g_fDrawTexCount, 0.99), pct(g_fDrawTexKB, 0.5), pct(g_fDrawTexKB, 0.9),
             pct(g_fDrawTexKB, 1.0), pct(g_fDrawBufCount, 0.5), (unsigned long long)g_fDrawNoTex);
    }

    {   // 11: scan CPU-written upload buffers for values that look like bindless texture indices
        const uint32_t LO = 967232, N = 32768;
        trAp(o, "\r\n== 11. upload buffers still mapped (%zu, Map calls seen %lld): values in the bindless range [%u, %u)\r\n", g_trMapped.size(), g_trMapCalls, LO, LO + N);
        struct Hit { uintptr_t r; uint64_t bytes, hits; uint32_t distinct; std::vector<std::pair<uint32_t, uint32_t>> strides; std::vector<std::pair<uint64_t, uint32_t>> first; };
        std::vector<Hit> hits;
        uint64_t scanned = 0, totalHits = 0;
        for (auto& kv : g_trMapped) {
            auto it = g_trRes.find(kv.first);
            if (it == g_trRes.end() || it->second.heap != 1 || it->second.bytes < 64 || it->second.bytes > (256ull << 20) || scanned > (768ull << 20)) continue;
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(kv.second, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || mbi.RegionSize < it->second.bytes) continue;
            const uint32_t* a = static_cast<const uint32_t*>(kv.second);
            const uint64_t n = it->second.bytes / 4;
            scanned += it->second.bytes;
            Hit h{kv.first, it->second.bytes, 0, 0, {}, {}};
            std::vector<bool> seen(N, false);
            uint64_t last = ~0ull;
            std::map<uint32_t, uint32_t> sd;
            for (uint64_t i = 0; i < n; ++i) {
                const uint32_t v = a[i];
                if (v < LO || v >= LO + N) continue;
                ++h.hits;
                if (!seen[v - LO]) { seen[v - LO] = true; ++h.distinct; }
                if (last != ~0ull && i - last < 64) ++sd[static_cast<uint32_t>(i - last)];
                last = i;
                if (h.first.size() < 8) h.first.emplace_back(i, v);
            }
            totalHits += h.hits;
            if (h.hits >= 8) {
                std::vector<std::pair<uint32_t, uint32_t>> sv;
                for (auto& x : sd) sv.emplace_back(x.second, x.first);
                std::sort(sv.rbegin(), sv.rend());
                for (size_t k = 0; k < sv.size() && k < 3; ++k) h.strides.emplace_back(sv[k].second, sv[k].first);
                hits.push_back(std::move(h));
            }
        }
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.hits > b.hits; });
        trAp(o, "scanned %.1f MB of mapped upload buffers, %llu values in range; %zu buffers with at least 8 such values (largest first):\r\n", trMb(scanned), (unsigned long long)totalHits, hits.size());
        for (size_t k = 0; k < hits.size() && k < 25; ++k) {
            const Hit& h = hits[k];
            trAp(o, "  buffer %p %.2f MB: %llu values in range, %u distinct; common gaps in dwords:", reinterpret_cast<void*>(h.r), trMb(h.bytes), (unsigned long long)h.hits, h.distinct);
            for (auto& st : h.strides) trAp(o, " %u(x%u)", st.first, st.second);
            trAp(o, " | first at dword offsets:");
            for (auto& f : h.first) trAp(o, " %llu=%u", (unsigned long long)f.first, f.second - LO);
            trAp(o, "\r\n");
        }
    }

    std::string path = utf8(g_logPath);
    const size_t sl = path.find_last_of("\\/");
    path = (sl == std::string::npos ? std::string() : path.substr(0, sl + 1)) + "dx12_trace.txt";
    FILE* f = nullptr;
    {
        std::wstring wp = g_logPath;
        const size_t ws = wp.find_last_of(L"\\/");
        wp = (ws == std::wstring::npos ? std::wstring() : wp.substr(0, ws + 1)) + L"dx12_trace.txt";
        f = _wfopen(wp.c_str(), L"wb");
    }
    if (f) { fwrite(o.data(), 1, o.size(), f); fclose(f); logf("frame trace written to %s (%zu bytes)", path.c_str(), o.size()); }
    else logf("frame trace: cannot write %s", path.c_str());
    g_trState = 3;
}
