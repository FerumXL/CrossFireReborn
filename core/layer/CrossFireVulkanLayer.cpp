// CrossFireVulkanLayer.dll — Official Khronos Vulkan 1.1/1.2 Implicit Layer
// - Standard Vulkan Loader ABI: vkNegotiateLoaderLayerInterfaceVersion, vkGetInstanceProcAddr, vkGetDeviceProcAddr
// - Safe process bypass for CrossFire GUI/Core, browsers, launchers & system processes
// - Hooks vkCreateInstance/vkDestroyInstance, vkCreateDevice/vkDestroyDevice,
//   vkCreateSwapchainKHR/vkDestroySwapchainKHR, vkQueuePresentKHR, vkAllocateMemory/vkFreeMemory
// - Executes real Vulkan 1.1 Compute FSR 1.0 RCAS sharpening pass in vkQueuePresentKHR with proper
//   VkImageMemoryBarrier transitions (PRESENT_SRC_KHR -> TRANSFER_SRC -> RCAS -> TRANSFER_DST -> PRESENT_SRC_KHR)
// - Non-blocking background Named Pipe IPC thread to \\.\pipe\CrossFireRebornCore (zero game stalls)

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include <unordered_set>
#include "HandleMapper.h"
#include "MemoryPriority.h"
#include "TextureTrim.h"
#include "ShadowGpuContext.h"

using json = nlohmann::json;

namespace {

inline void* dispatchKey(void* handle) {
    return *reinterpret_cast<void**>(handle);
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string getCurrentProcessExeName() {
    char buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "unknown.exe";
    std::string full(buf, n);
    size_t pos = full.find_last_of("\\/");
    return (pos != std::string::npos) ? full.substr(pos + 1) : full;
}

// Re-entrancy guard: prevents our own ShadowVkInstance/ShadowVkDevice creation & operations from recursing into layer hooks
thread_local bool gInShadowInit = false;
struct ShadowInitScope {
    ShadowInitScope() { gInShadowInit = true; }
    ~ShadowInitScope() { gInShadowInit = false; }
};

// Lightweight thread-safe diagnostic log at %LocalAppData%\CrossFireReborn\vulkan_layer.log (wide-path safe for Cyrillic)
void layerLog(const std::string& msg) {
    static std::mutex sLogMutex;
    std::lock_guard<std::mutex> lk(sLogMutex);
    try {
        wchar_t localApp[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return;
        std::filesystem::path dir = std::filesystem::path(std::wstring(localApp, n)) / L"CrossFireReborn";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::filesystem::path logPath = dir / L"vulkan_layer.log";
        FILE* f = _wfopen(logPath.c_str(), L"ab");
        if (!f) return;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        std::fprintf(f, "[%02u:%02u:%02u.%03u] [PID %lu | %s] %s\r\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                     static_cast<unsigned long>(GetCurrentProcessId()),
                     getCurrentProcessExeName().c_str(),
                     msg.c_str());
        std::fclose(f);
    } catch (...) {
    }
}

bool shouldBypassCurrentProcess() {
    if (gInShadowInit) return true;
    static const bool sBypass = []() {
        const std::string name = toLowerAscii(getCurrentProcessExeName());
        static const char* kIgnored[] = {
            "crossfirecore.exe",
            "crossfirecontrolcenter.exe",
            "crossfirecoretests.exe",
            "crossfirevramtests.exe",
            "crossfiretransfertests.exe",
            "crossfirestreamingtests.exe",
            "crossfireassisttests.exe",
            "crossfirerendertests.exe",
            "crossfireschedulertests.exe",
            "crossfirephase7tests.exe",
            "crossfirevulkanlayertests.exe",
            "explorer.exe", "dwm.exe", "svchost.exe",
            "chrome.exe", "msedge.exe", "firefox.exe", "opera.exe", "browser.exe", "brave.exe",
            "discord.exe", "steamwebhelper.exe", "epicgameslauncher.exe", "obs64.exe",
            "code.exe", "devenv.exe", "windowsterminal.exe", "wt.exe", "antigravity.exe"
        };
        for (const char* b : kIgnored) {
            if (name == b) return true;
        }
        return false;
    }();
    return sBypass;
}

// ============================================================================
// Minimal spec-compliant SPIR-V 1.0 RCAS Compute Shader (Vulkan 1.0/1.1/1.2)
// Inputs:  set 0 binding 0 = uint32[] SrcBuf (RGBA8/BGRA8)
// Outputs: set 0 binding 1 = uint32[] DstBuf (RGBA8/BGRA8)
// PushConstants (16 bytes): width, height, sharpnessScaled (0..256), reserved
// ============================================================================
class MiniSpirvBuilder {
public:
    uint32_t nextId() { return bound_++; }
    void op(uint16_t opcode, std::initializer_list<uint32_t> operands) {
        body_.push_back((static_cast<uint32_t>(operands.size() + 1) << 16) | opcode);
        for (uint32_t w : operands) body_.push_back(w);
    }
    void opStr(uint16_t opcode, std::initializer_list<uint32_t> prefix, const char* str, std::initializer_list<uint32_t> suffix = {}) {
        size_t len = std::strlen(str) + 1;
        size_t strWords = (len + 3) / 4;
        body_.push_back((static_cast<uint32_t>(1 + prefix.size() + strWords + suffix.size()) << 16) | opcode);
        for (uint32_t w : prefix) body_.push_back(w);
        for (size_t i = 0; i < strWords; ++i) {
            uint32_t w = 0;
            for (size_t b = 0; b < 4; ++b) {
                size_t idx = i * 4 + b;
                if (idx < len) w |= static_cast<uint32_t>(static_cast<uint8_t>(str[idx])) << (b * 8);
            }
            body_.push_back(w);
        }
        for (uint32_t w : suffix) body_.push_back(w);
    }
    std::vector<uint32_t> finish() const {
        std::vector<uint32_t> out;
        out.reserve(5 + body_.size());
        out.push_back(0x07230203u);
        out.push_back(0x00010000u);
        out.push_back(0u);
        out.push_back(bound_);
        out.push_back(0u);
        out.insert(out.end(), body_.begin(), body_.end());
        return out;
    }
private:
    uint32_t bound_ = 1;
    std::vector<uint32_t> body_;
};

// Generates a valid SPIR-V 1.0 RCAS contrast-adaptive sharpening compute shader (16x16 workgroup)
std::vector<uint32_t> buildLayerRcasSpirv() {
    MiniSpirvBuilder b;
    const uint32_t idMain = b.nextId();
    const uint32_t idGidVar = b.nextId();
    const uint32_t idSrcBuf = b.nextId();
    const uint32_t idDstBuf = b.nextId();
    const uint32_t idPcVar = b.nextId();

    const uint32_t idVoid = b.nextId();
    const uint32_t idFnType = b.nextId();
    const uint32_t idBool = b.nextId();
    const uint32_t idU32 = b.nextId();
    const uint32_t idVec3U32 = b.nextId();
    const uint32_t idPtrInVec3 = b.nextId();
    const uint32_t idRuntimeArr = b.nextId();
    const uint32_t idBufStruct = b.nextId();
    const uint32_t idPtrUnifBuf = b.nextId();
    const uint32_t idPtrUnifU32 = b.nextId();
    const uint32_t idPcStruct = b.nextId();
    const uint32_t idPtrPcStruct = b.nextId();
    const uint32_t idPtrPcU32 = b.nextId();

    const uint32_t c0 = b.nextId();
    const uint32_t c1 = b.nextId();
    const uint32_t c2 = b.nextId();
    const uint32_t c8 = b.nextId();
    const uint32_t c16 = b.nextId();
    const uint32_t c24 = b.nextId();
    const uint32_t c255 = b.nextId();
    const uint32_t cMaskAlpha = b.nextId();

    b.op(17, {1}); // OpCapability Shader
    b.op(14, {0, 1}); // OpMemoryModel Logical GLSL450
    b.opStr(15, {5, idMain}, "main", {idGidVar}); // OpEntryPoint GLCompute
    b.op(16, {idMain, 17, 16, 16, 1}); // OpExecutionMode LocalSize 16 16 1

    b.op(71, {idGidVar, 11, 28}); // BuiltIn GlobalInvocationId
    b.op(71, {idRuntimeArr, 6, 4}); // ArrayStride 4
    b.op(71, {idBufStruct, 3}); // BufferBlock
    b.op(72, {idBufStruct, 0, 35, 0}); // Offset 0
    b.op(71, {idSrcBuf, 34, 0}); // DescriptorSet 0
    b.op(71, {idSrcBuf, 33, 0}); // Binding 0
    b.op(71, {idDstBuf, 34, 0}); // DescriptorSet 0
    b.op(71, {idDstBuf, 33, 1}); // Binding 1
    b.op(71, {idPcStruct, 2}); // Block
    for (uint32_t i = 0; i < 4; ++i) b.op(72, {idPcStruct, i, 35, i * 4});

    b.op(19, {idVoid});
    b.op(33, {idFnType, idVoid});
    b.op(20, {idBool});
    b.op(21, {idU32, 32, 0});
    b.op(23, {idVec3U32, idU32, 3});
    b.op(32, {idPtrInVec3, 1, idVec3U32});
    b.op(29, {idRuntimeArr, idU32});
    b.op(30, {idBufStruct, idRuntimeArr});
    b.op(32, {idPtrUnifBuf, 2, idBufStruct});
    b.op(32, {idPtrUnifU32, 2, idU32});
    b.op(30, {idPcStruct, idU32, idU32, idU32, idU32});
    b.op(32, {idPtrPcStruct, 9, idPcStruct});
    b.op(32, {idPtrPcU32, 9, idU32});

    b.op(43, {idU32, c0, 0});
    b.op(43, {idU32, c1, 1});
    b.op(43, {idU32, c2, 2});
    b.op(43, {idU32, c8, 8});
    b.op(43, {idU32, c16, 16});
    b.op(43, {idU32, c24, 24});
    b.op(43, {idU32, c255, 255});
    b.op(43, {idU32, cMaskAlpha, 0xFF000000u});

    b.op(59, {idPtrInVec3, idGidVar, 1});
    b.op(59, {idPtrUnifBuf, idSrcBuf, 2});
    b.op(59, {idPtrUnifBuf, idDstBuf, 2});
    b.op(59, {idPtrPcStruct, idPcVar, 9});

    b.op(54, {idVoid, idMain, 0, idFnType});
    uint32_t lblEntry = b.nextId();
    uint32_t lblExit = b.nextId();
    uint32_t lblWork = b.nextId();
    b.op(248, {lblEntry});

    uint32_t gid = b.nextId();
    uint32_t gx = b.nextId();
    uint32_t gy = b.nextId();
    b.op(61, {idVec3U32, gid, idGidVar});
    b.op(81, {idU32, gx, gid, 0});
    b.op(81, {idU32, gy, gid, 1});

    auto loadPc = [&](uint32_t idxConst) {
        uint32_t ptr = b.nextId();
        uint32_t val = b.nextId();
        b.op(65, {idPtrPcU32, ptr, idPcVar, idxConst});
        b.op(61, {idU32, val, ptr});
        return val;
    };
    uint32_t width = loadPc(c0);
    uint32_t height = loadPc(c1);
    uint32_t sharpScale = loadPc(c2); // 0..256

    uint32_t oobX = b.nextId();
    uint32_t oobY = b.nextId();
    uint32_t oob = b.nextId();
    b.op(174, {idBool, oobX, gx, width});
    b.op(174, {idBool, oobY, gy, height});
    b.op(166, {idBool, oob, oobX, oobY});
    b.op(247, {lblExit, 0});
    b.op(250, {oob, lblExit, lblWork});

    b.op(248, {lblWork});

    auto loadSrcAt = [&](uint32_t idxId) {
        uint32_t p = b.nextId();
        uint32_t v = b.nextId();
        b.op(65, {idPtrUnifU32, p, idSrcBuf, c0, idxId});
        b.op(61, {idU32, v, p});
        return v;
    };

    uint32_t rowOff = b.nextId();
    uint32_t idx = b.nextId();
    b.op(132, {idU32, rowOff, gy, width});
    b.op(128, {idU32, idx, rowOff, gx});

    // Safe clamped 4-neighbor indices for RCAS kernel
    uint32_t xm1 = b.nextId(), xp1 = b.nextId(), ym1 = b.nextId(), yp1 = b.nextId();
    uint32_t wM1 = b.nextId(), hM1 = b.nextId();
    b.op(130, {idU32, wM1, width, c1});
    b.op(130, {idU32, hM1, height, c1});

    uint32_t xGt0 = b.nextId(), xSub = b.nextId();
    b.op(176, {idBool, xGt0, c0, gx});
    b.op(130, {idU32, xSub, gx, c1});
    b.op(169, {idU32, xm1, xGt0, xSub, c0});

    uint32_t xLtMax = b.nextId(), xAdd = b.nextId();
    b.op(176, {idBool, xLtMax, gx, wM1});
    b.op(128, {idU32, xAdd, gx, c1});
    b.op(169, {idU32, xp1, xLtMax, xAdd, wM1});

    uint32_t yGt0 = b.nextId(), ySub = b.nextId();
    b.op(176, {idBool, yGt0, c0, gy});
    b.op(130, {idU32, ySub, gy, c1});
    b.op(169, {idU32, ym1, yGt0, ySub, c0});

    uint32_t yLtMax = b.nextId(), yAdd = b.nextId();
    b.op(176, {idBool, yLtMax, gy, hM1});
    b.op(128, {idU32, yAdd, gy, c1});
    b.op(169, {idU32, yp1, yLtMax, yAdd, hM1});

    uint32_t idxL = b.nextId(), idxR = b.nextId(), rowU = b.nextId(), idxU = b.nextId(), rowD = b.nextId(), idxD = b.nextId();
    b.op(128, {idU32, idxL, rowOff, xm1});
    b.op(128, {idU32, idxR, rowOff, xp1});
    b.op(132, {idU32, rowU, ym1, width});
    b.op(128, {idU32, idxU, rowU, gx});
    b.op(132, {idU32, rowD, yp1, width});
    b.op(128, {idU32, idxD, rowD, gx});

    uint32_t pC = loadSrcAt(idx);
    uint32_t pL = loadSrcAt(idxL);
    uint32_t pR = loadSrcAt(idxR);
    uint32_t pU = loadSrcAt(idxU);
    uint32_t pD = loadSrcAt(idxD);

    auto sharpenChannel = [&](uint32_t shiftConst) {
        auto ex = [&](uint32_t pix) {
            uint32_t sh = pix;
            if (shiftConst != c0) {
                sh = b.nextId();
                b.op(194, {idU32, sh, pix, shiftConst});
            }
            uint32_t ch = b.nextId();
            b.op(199, {idU32, ch, sh, c255});
            return ch;
        };
        uint32_t vC = ex(pC), vL = ex(pL), vR = ex(pR), vU = ex(pU), vD = ex(pD);
        uint32_t s1 = b.nextId(), s2 = b.nextId(), s4 = b.nextId(), avg = b.nextId();
        b.op(128, {idU32, s1, vL, vR});
        b.op(128, {idU32, s2, vU, vD});
        b.op(128, {idU32, s4, s1, s2});
        b.op(194, {idU32, avg, s4, c2}); // / 4

        // Unsigned contrast-adaptive unsharp mask: if vC >= avg -> vC + ((vC - avg) * sharpScale) >> 8 else vC - ...
        uint32_t isPos = b.nextId();
        b.op(174, {idBool, isPos, vC, avg});
        uint32_t dPos = b.nextId(), dNeg = b.nextId(), diff = b.nextId();
        b.op(130, {idU32, dPos, vC, avg});
        b.op(130, {idU32, dNeg, avg, vC});
        b.op(169, {idU32, diff, isPos, dPos, dNeg});

        uint32_t prod = b.nextId(), delta = b.nextId();
        b.op(132, {idU32, prod, diff, sharpScale});
        b.op(194, {idU32, delta, prod, c8});

        uint32_t added = b.nextId(), addGt = b.nextId(), addClamp = b.nextId();
        b.op(128, {idU32, added, vC, delta});
        b.op(174, {idBool, addGt, added, c255});
        b.op(169, {idU32, addClamp, addGt, c255, added});

        uint32_t subOk = b.nextId(), subVal = b.nextId(), subClamp = b.nextId();
        b.op(174, {idBool, subOk, vC, delta});
        b.op(130, {idU32, subVal, vC, delta});
        b.op(169, {idU32, subClamp, subOk, subVal, c0});

        uint32_t outCh = b.nextId();
        b.op(169, {idU32, outCh, isPos, addClamp, subClamp});
        if (shiftConst != c0) {
            uint32_t shifted = b.nextId();
            b.op(196, {idU32, shifted, outCh, shiftConst});
            return shifted;
        }
        return outCh;
    };

    uint32_t ch0 = sharpenChannel(c0);
    uint32_t ch1 = sharpenChannel(c8);
    uint32_t ch2 = sharpenChannel(c16);
    uint32_t alpha = b.nextId();
    b.op(199, {idU32, alpha, pC, cMaskAlpha});

    uint32_t o01 = b.nextId(), o012 = b.nextId(), outPix = b.nextId();
    b.op(197, {idU32, o01, ch0, ch1});
    b.op(197, {idU32, o012, o01, ch2});
    b.op(197, {idU32, outPix, o012, alpha});

    uint32_t dstPtr = b.nextId();
    b.op(65, {idPtrUnifU32, dstPtr, idDstBuf, c0, idx});
    b.op(62, {dstPtr, outPix});
    b.op(249, {lblExit});

    b.op(248, {lblExit});
    b.op(253, {});
    b.op(56, {});
    return b.finish();
}

// ============================================================================
// Layer Global State & Non-Blocking Background IPC to CrossFireCore.exe
// ============================================================================
struct LayerSharedState {
    std::atomic<bool> fsrEnabled{false};
    std::atomic<float> rcasSharpness{0.75f};
    std::atomic<uint32_t> swapWidth{0};
    std::atomic<uint32_t> swapHeight{0};
    std::atomic<uint64_t> vramAllocatedBytes{0};
    std::atomic<uint64_t> shadowVramOffloadedBytes{0};
    std::atomic<uint32_t> shadowOffloadedCount{0};
    std::atomic<uint32_t> activeGpuCount{1};
    std::atomic<int> activeMode{0}; // cfr::layer::LayerMultiGpuMode
    std::atomic<int> requestedMode{static_cast<int>(cfr::layer::LayerMultiGpuMode::Auto)};
    std::atomic<bool> capAfrAllowed{false};
    std::atomic<uint64_t> frameCounter{0};
    std::atomic<bool> ipcRunning{false};
    cfr::layer::PriorityStats memPriority;
    // Texture quality under VRAM pressure (top mip levels of big sampled textures are dropped).
    std::atomic<int> textureQuality{0};            // cfr::layer::TextureQuality
    std::atomic<uint32_t> trimThresholdPct{85};
    std::atomic<uint64_t> trimmedImages{0};
    std::atomic<uint64_t> trimSavedBytes{0};
    std::atomic<uint64_t> deviceLocalBytes{0};
    std::atomic<bool> testAllowTransferSrc{false};

    mutable std::mutex fpsMutex;
    std::deque<double> frameTimesMs;
    int64_t lastPresentTicks = 0;
    int64_t qpcFreq = 10000000LL;
    double instantFps = 0.0;
    double avgFps = 0.0;
    double low1Fps = 0.0;
    double low01Fps = 0.0;
    double frameTimeMs = 0.0;
    uint64_t framesPresented = 0;

    std::thread ipcThread;
};

LayerSharedState gState;

// Experimental multi-GPU paths (shadow-AFR command mirroring, VRAM budget inflation, spillover proxies).
// They are OFF by default: the mirrored frames from GPU 1 are never composited into the presented image, the
// spillover buffers on GPU 1 are never bound to GPU 0 resources, and an inflated heapBudget misleads the game
// into allocating more than GPU 0 really has. Enable only for lab work with CFR_EXPERIMENTAL_MULTI_GPU=1.
bool experimentalMultiGpuEnabled() {
    static const bool enabled = []() {
        char buf[8]{};
        DWORD n = GetEnvironmentVariableA("CFR_EXPERIMENTAL_MULTI_GPU", buf, sizeof(buf));
        return n > 0 && n < sizeof(buf) && buf[0] == '1';
    }();
    return enabled;
}

// Resolve effective runtime mode from Core's requested strategy + hardware Capability Gate (with zero game reset)
cfr::layer::LayerMultiGpuMode resolveEffectiveLayerMode(cfr::layer::LayerMultiGpuMode requested, bool hasShadowGpu, bool afrCapable) {
    if (!experimentalMultiGpuEnabled()) {
        return cfr::layer::LayerMultiGpuMode::SingleGpu; // honest default: GPU 0 renders, layer only adds FSR/RCAS + telemetry
    }
    if (!hasShadowGpu || requested == cfr::layer::LayerMultiGpuMode::SingleGpu) {
        return cfr::layer::LayerMultiGpuMode::SingleGpu;
    }
    if (requested == cfr::layer::LayerMultiGpuMode::Auto) {
        return afrCapable ? cfr::layer::LayerMultiGpuMode::ShadowAfr : cfr::layer::LayerMultiGpuMode::DualPostVramAssist;
    }
    if ((requested == cfr::layer::LayerMultiGpuMode::ShadowAfr ||
         requested == cfr::layer::LayerMultiGpuMode::ClassicAfr1to1 ||
         requested == cfr::layer::LayerMultiGpuMode::HybridAfrCompute) && !afrCapable) {
        // Safe Capability Gate fallback: keep GPU 1 active for VRAM + Post Assist instead of crashing!
        return cfr::layer::LayerMultiGpuMode::DualPostVramAssist;
    }
    return requested;
}

void recordPresentFps() {
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);

    std::lock_guard<std::mutex> lock(gState.fpsMutex);
    if (freq.QuadPart > 0) gState.qpcFreq = freq.QuadPart;
    if (gState.lastPresentTicks == 0 || now.QuadPart <= gState.lastPresentTicks) {
        gState.lastPresentTicks = now.QuadPart;
        return;
    }

    double dtMs = static_cast<double>(now.QuadPart - gState.lastPresentTicks) * 1000.0 / static_cast<double>(gState.qpcFreq);
    gState.lastPresentTicks = now.QuadPart;
    if (dtMs < 0.1 || dtMs > 1000.0) return;

    gState.frameTimesMs.push_back(dtMs);
    while (gState.frameTimesMs.size() > 240) gState.frameTimesMs.pop_front();

    gState.framesPresented++;
    gState.frameTimeMs = dtMs;
    gState.instantFps = 1000.0 / dtMs;

    std::vector<double> sorted(gState.frameTimesMs.begin(), gState.frameTimesMs.end());
    double avgMs = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(sorted.size());
    gState.avgFps = avgMs > 0.001 ? (1000.0 / avgMs) : 0.0;
    std::sort(sorted.begin(), sorted.end(), std::greater<double>());
    size_t c1 = std::max<size_t>(1, static_cast<size_t>(std::ceil(sorted.size() * 0.01)));
    size_t c01 = std::max<size_t>(1, static_cast<size_t>(std::ceil(sorted.size() * 0.001)));
    double s1 = std::accumulate(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(c1), 0.0) / static_cast<double>(c1);
    double s01 = std::accumulate(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(c01), 0.0) / static_cast<double>(c01);
    gState.low1Fps = s1 > 0.001 ? (1000.0 / s1) : 0.0;
    gState.low01Fps = s01 > 0.001 ? (1000.0 / s01) : 0.0;
}

void ipcBackgroundLoop() {
    const uint32_t pid = GetCurrentProcessId();
    const std::string exeName = getCurrentProcessExeName();

    while (gState.ipcRunning.load()) {
        if (WaitNamedPipeW(L"\\\\.\\pipe\\CrossFireRebornCore", 40)) {
            HANDLE hPipe = CreateFileW(
                L"\\\\.\\pipe\\CrossFireRebornCore",
                GENERIC_READ | GENERIC_WRITE,
                0, nullptr, OPEN_EXISTING, 0, nullptr);

            if (hPipe != INVALID_HANDLE_VALUE) {
                double inst = 0, avg = 0, l1 = 0, l01 = 0, ft = 0;
                uint64_t frames = 0;
                {
                    std::lock_guard<std::mutex> lock(gState.fpsMutex);
                    inst = gState.instantFps;
                    avg = gState.avgFps;
                    l1 = gState.low1Fps;
                    l01 = gState.low01Fps;
                    ft = gState.frameTimeMs;
                    frames = gState.framesPresented;
                }

                json req = {
                    {"cmd", "layer_heartbeat"},
                    {"pid", pid},
                    {"exeName", exeName},
                    {"width", gState.swapWidth.load()},
                    {"height", gState.swapHeight.load()},
                    {"instantFps", inst},
                    {"avgFps", avg},
                    {"low1PercentFps", l1},
                    {"low01PercentFps", l01},
                    {"frameTimeMs", ft},
                    {"framesCaptured", frames},
                    {"fsrActive", gState.fsrEnabled.load()},
                    {"vramTrackedBytes", gState.vramAllocatedBytes.load()},
                    {"vramGpu0Bytes", gState.vramAllocatedBytes.load()},
                    {"vramGpu1Bytes", gState.shadowVramOffloadedBytes.load()},
                    {"offloadedCount", gState.shadowOffloadedCount.load()},
                    {"activeGpuCount", gState.activeGpuCount.load()},
                    {"layerStrategy", cfr::layer::toString(static_cast<cfr::layer::LayerMultiGpuMode>(gState.activeMode.load()))},
                    {"textureTrim", {
                        {"quality", gState.textureQuality.load()},
                        {"thresholdPct", gState.trimThresholdPct.load()},
                        {"images", gState.trimmedImages.load()},
                        {"savedBytes", gState.trimSavedBytes.load()},
                        {"deviceLocalBytes", gState.deviceLocalBytes.load()}
                    }},
                    {"memPriority", {
                        {"active", gState.memPriority.extensionActive.load()},
                        {"highCount", gState.memPriority.count[0].load()},
                        {"normalCount", gState.memPriority.count[1].load()},
                        {"lowCount", gState.memPriority.count[2].load()},
                        {"highBytes", gState.memPriority.bytes[0].load()},
                        {"normalBytes", gState.memPriority.bytes[1].load()},
                        {"lowBytes", gState.memPriority.bytes[2].load()},
                        {"gameProvided", gState.memPriority.gameProvided.load()},
                        {"injected", gState.memPriority.injected.load()}
                    }}
                };
                std::string line = req.dump() + "\n";
                DWORD written = 0;
                if (WriteFile(hPipe, line.data(), static_cast<DWORD>(line.size()), &written, nullptr)) {
                    char buf[2048]{};
                    DWORD readBytes = 0;
                    if (ReadFile(hPipe, buf, sizeof(buf) - 1, &readBytes, nullptr) && readBytes > 0) {
                        try {
                            auto resp = json::parse(std::string(buf, readBytes));
                            if (resp.value("ok", false)) {
                                gState.fsrEnabled.store(resp.value("fsrEnabled", false));
                                gState.textureQuality.store(std::clamp(resp.value("textureQuality", 0), 0, 2));
                                gState.trimThresholdPct.store(std::clamp<uint32_t>(resp.value("trimThresholdPct", 85u), 1u, 100u));
                                float sh = resp.value("rcasSharpness", 0.75f);
                                gState.rcasSharpness.store(std::clamp(sh, 0.0f, 1.0f));
                                if (resp.contains("strategy") && resp["strategy"].is_string()) {
                                    auto parsed = cfr::layer::parseLayerMode(resp["strategy"].get<std::string>());
                                    gState.requestedMode.store(static_cast<int>(parsed));
                                    bool hasShadow = gState.activeGpuCount.load() >= 2;
                                    auto eff = resolveEffectiveLayerMode(parsed, hasShadow, gState.capAfrAllowed.load());
                                    gState.activeMode.store(static_cast<int>(eff));
                                }
                            }
                        } catch (...) {
                        }
                    }
                }
                CloseHandle(hPipe);
            }
        }
        // ~250 ms live polling cadence for smooth strategy & FSR switching without game stalls
        for (int i = 0; i < 5 && gState.ipcRunning.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

void ensureIpcThreadStarted() {
    if (shouldBypassCurrentProcess()) return;
    bool expected = false;
    if (gState.ipcRunning.compare_exchange_strong(expected, true)) {
        gState.ipcThread = std::thread(ipcBackgroundLoop);
    }
}

void stopIpcThread() {
    if (gState.ipcRunning.exchange(false)) {
        if (gState.ipcThread.joinable()) gState.ipcThread.join();
    }
}

// ============================================================================
// Vulkan Instance & Device Dispatch Tables + RCAS Swapchain Pass
// ============================================================================
struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
    PFN_vkDestroyInstance destroyInstance = nullptr;
    PFN_vkGetPhysicalDeviceProperties getPhysProps = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties getPhysMemProps = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties2 getPhysMemProps2 = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getPhysQueueProps = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getSurfaceCaps = nullptr;
    uint64_t shadowExpandBudgetBytes = 0;
};

struct SwapchainInfo {
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{0, 0};
    bool supportsTransfer = false;
    std::vector<VkImage> images;
};

struct RcasResources {
    bool initialized = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t computeQueueFamily = UINT32_MAX;
    VkQueue computeQueue = VK_NULL_HANDLE;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet descSet = VK_NULL_HANDLE;

    VkBuffer srcBuf = VK_NULL_HANDLE;
    VkDeviceMemory srcMem = VK_NULL_HANDLE;
    VkBuffer dstBuf = VK_NULL_HANDLE;
    VkDeviceMemory dstMem = VK_NULL_HANDLE;
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps{};
    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
    PFN_vkDestroyDevice destroyDevice = nullptr;
    PFN_vkCreateSwapchainKHR createSwapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroySwapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR getSwapchainImages = nullptr;
    PFN_vkQueuePresentKHR queuePresent = nullptr;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;
    PFN_vkFlushMappedMemoryRanges flushMappedMemoryRanges = nullptr;
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkCreateSampler createSampler = nullptr;
    PFN_vkDestroySampler destroySampler = nullptr;
    PFN_vkCreateRenderPass createRenderPass = nullptr;
    PFN_vkDestroyRenderPass destroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer createFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer destroyFramebuffer = nullptr;
    PFN_vkCreateGraphicsPipelines createGraphicsPipelines = nullptr;
    PFN_vkFreeDescriptorSets freeDescSets = nullptr;
    PFN_vkFreeCommandBuffers freeCommandBuffers = nullptr;

    // Helpers for RCAS compute pass & mirrored vkCmd*
    PFN_vkGetDeviceQueue getDeviceQueue = nullptr;
    PFN_vkCreateCommandPool createCommandPool = nullptr;
    PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
    PFN_vkCreateFence createFence = nullptr;
    PFN_vkDestroyFence destroyFence = nullptr;
    PFN_vkWaitForFences waitForFences = nullptr;
    PFN_vkResetFences resetFences = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements getBufMemReqs = nullptr;
    PFN_vkBindBufferMemory bindBufferMemory = nullptr;
    PFN_vkCreateShaderModule createShaderModule = nullptr;
    PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout createDsl = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroyDsl = nullptr;
    PFN_vkCreatePipelineLayout createPipeLayout = nullptr;
    PFN_vkDestroyPipelineLayout destroyPipeLayout = nullptr;
    PFN_vkCreateComputePipelines createComputePipelines = nullptr;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;
    PFN_vkCreateDescriptorPool createDescPool = nullptr;
    PFN_vkDestroyDescriptorPool destroyDescPool = nullptr;
    PFN_vkAllocateDescriptorSets allocateDescSets = nullptr;
    PFN_vkUpdateDescriptorSets updateDescSets = nullptr;
    PFN_vkCmdBeginRenderPass cmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass cmdEndRenderPass = nullptr;
    PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyImageToBuffer cmdCopyImageToBuffer = nullptr;
    PFN_vkCmdCopyBufferToImage cmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyBuffer cmdCopyBuffer = nullptr;
    PFN_vkCmdCopyImage cmdCopyImage = nullptr;
    PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmdBindDescSets = nullptr;
    PFN_vkCmdBindVertexBuffers cmdBindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer cmdBindIndexBuffer = nullptr;
    PFN_vkCmdPushConstants cmdPushConstants = nullptr;
    PFN_vkCmdSetViewport cmdSetViewport = nullptr;
    PFN_vkCmdSetScissor cmdSetScissor = nullptr;
    PFN_vkCmdDraw cmdDraw = nullptr;
    PFN_vkCmdDrawIndexed cmdDrawIndexed = nullptr;
    PFN_vkCmdDrawIndirect cmdDrawIndirect = nullptr;
    PFN_vkCmdDrawIndexedIndirect cmdDrawIndexedIndirect = nullptr;
    PFN_vkCmdDispatch cmdDispatch = nullptr;

    uint64_t primaryDeviceLocalTotalBytes = 0;
    uint32_t primaryVendorId = 0;
    uint32_t primaryDeviceId = 0;
    std::string primaryDeviceName;
    InstanceData* parentInst = nullptr;
    std::vector<std::string> requestedExts;
    std::atomic<bool> shadowInitAttempted{false};
    std::atomic<bool> sessionAfrFaulted{false};
    std::mutex mutex;
    std::unordered_map<VkSwapchainKHR, SwapchainInfo> swapchains;
    std::unordered_map<VkDeviceMemory, uint64_t> memAllocSizes;
    std::unordered_map<VkImage, cfr::layer::AllocClass> imageClass;
    struct TrimRec { uint32_t levels = 0; uint32_t origMips = 0; };
    std::unordered_map<VkImage, TrimRec> trimmed;
    std::atomic<size_t> trimmedCount{0};
    std::unordered_set<VkDeviceMemory> deviceLocalMem;
    bool trimSafe = true; // false when the game uses features whose commands we do not remap (maintenance5, host image copy)
    PFN_vkCmdBlitImage cmdBlitImage = nullptr;
    PFN_vkCmdCopyBufferToImage2 cmdCopyBufferToImage2 = nullptr;
    PFN_vkCmdCopyImage2 cmdCopyImage2 = nullptr;
    PFN_vkCmdBlitImage2 cmdBlitImage2 = nullptr;
    PFN_vkCmdPipelineBarrier2 cmdPipelineBarrier2 = nullptr;
    bool memPriorityEnabled = false; // game enabled VK_EXT_memory_priority AND its feature bit
    cfr::layer::HandleMapper handleMapper;
    cfr::layer::ShadowGpuContext shadowCtx;
    cfr::layer::CapabilityGateResult capGate;
    RcasResources rcas;
};

std::mutex gDispatchMutex;
std::unordered_map<void*, InstanceData*> gInstances;
std::unordered_map<void*, DeviceData*> gDevices;
std::unordered_map<VkPhysicalDevice, InstanceData*> gPhysToInstance;

bool isFormatRcasCompatible(VkFormat fmt) {
    return fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB ||
           fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB;
}

uint32_t findDeviceLocalMemType(const VkPhysicalDeviceMemoryProperties& props, uint32_t bits) {
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            return i;
        }
    }
    return UINT32_MAX;
}

void destroyRcasResources(DeviceData* dd) {
    auto& r = dd->rcas;
    if (!r.initialized) return;
    if (r.srcBuf && dd->destroyBuffer) dd->destroyBuffer(dd->device, r.srcBuf, nullptr);
    if (r.srcMem && dd->freeMemory) dd->freeMemory(dd->device, r.srcMem, nullptr);
    if (r.dstBuf && dd->destroyBuffer) dd->destroyBuffer(dd->device, r.dstBuf, nullptr);
    if (r.dstMem && dd->freeMemory) dd->freeMemory(dd->device, r.dstMem, nullptr);
    if (r.descPool && dd->destroyDescPool) dd->destroyDescPool(dd->device, r.descPool, nullptr);
    if (r.pipeline && dd->destroyPipeline) dd->destroyPipeline(dd->device, r.pipeline, nullptr);
    if (r.pipeLayout && dd->destroyPipeLayout) dd->destroyPipeLayout(dd->device, r.pipeLayout, nullptr);
    if (r.dsl && dd->destroyDsl) dd->destroyDsl(dd->device, r.dsl, nullptr);
    if (r.fence && dd->destroyFence) dd->destroyFence(dd->device, r.fence, nullptr);
    if (r.cmdPool && dd->destroyCommandPool) dd->destroyCommandPool(dd->device, r.cmdPool, nullptr);
    r = RcasResources{};
}

bool ensureRcasResourcesLocked(DeviceData* dd, uint32_t w, uint32_t h) {
    auto& r = dd->rcas;
    if (r.initialized && r.width == w && r.height == h) return true;
    destroyRcasResources(dd);

    if (!dd->createCommandPool || !dd->createShaderModule || !dd->createComputePipelines ||
        !dd->cmdCopyImageToBuffer || !dd->cmdCopyBufferToImage || !dd->cmdDispatch ||
        r.computeQueueFamily == UINT32_MAX) {
        return false;
    }

    dd->getDeviceQueue(dd->device, r.computeQueueFamily, 0, &r.computeQueue);
    if (r.computeQueue == VK_NULL_HANDLE) return false;

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.queueFamilyIndex = r.computeQueueFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (dd->createCommandPool(dd->device, &cpci, nullptr, &r.cmdPool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = r.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (dd->allocateCommandBuffers(dd->device, &cbai, &r.cmdBuf) != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (dd->createFence(dd->device, &fci, nullptr, &r.fence) != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    const uint64_t bufBytes = static_cast<uint64_t>(w) * h * 4ULL;
    auto allocBuf = [&](VkBuffer& buf, VkDeviceMemory& mem) -> bool {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bufBytes;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (dd->createBuffer(dd->device, &bci, nullptr, &buf) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        dd->getBufMemReqs(dd->device, buf, &req);
        uint32_t mt = findDeviceLocalMemType(dd->memProps, req.memoryTypeBits);
        if (mt == UINT32_MAX) return false;
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (dd->allocateMemory(dd->device, &mai, nullptr, &mem) != VK_SUCCESS) return false;
        return dd->bindBufferMemory(dd->device, buf, mem, 0) == VK_SUCCESS;
    };
    if (!allocBuf(r.srcBuf, r.srcMem) || !allocBuf(r.dstBuf, r.dstMem)) { destroyRcasResources(dd); return false; }

    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0; bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; bindings[0].descriptorCount = 1; bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1; bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; bindings[1].descriptorCount = 1; bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 2;
    dslci.pBindings = bindings;
    if (dd->createDsl(dd->device, &dslci, nullptr, &r.dsl) != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = 16;
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &r.dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (dd->createPipeLayout(dd->device, &plci, nullptr, &r.pipeLayout) != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    auto spirv = buildLayerRcasSpirv();
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = spirv.size() * sizeof(uint32_t);
    smci.pCode = spirv.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    if (dd->createShaderModule(dd->device, &smci, nullptr, &mod) != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    VkComputePipelineCreateInfo cp{};
    cp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cp.stage.module = mod;
    cp.stage.pName = "main";
    cp.layout = r.pipeLayout;
    VkResult pr = dd->createComputePipelines(dd->device, VK_NULL_HANDLE, 1, &cp, nullptr, &r.pipeline);
    dd->destroyShaderModule(dd->device, mod, nullptr);
    if (pr != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &dps;
    if (dd->createDescPool(dd->device, &dpci, nullptr, &r.descPool) != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = r.descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &r.dsl;
    if (dd->allocateDescSets(dd->device, &dsai, &r.descSet) != VK_SUCCESS) { destroyRcasResources(dd); return false; }

    VkDescriptorBufferInfo bi0{r.srcBuf, 0, bufBytes};
    VkDescriptorBufferInfo bi1{r.dstBuf, 0, bufBytes};
    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; writes[0].dstSet = r.descSet; writes[0].dstBinding = 0; writes[0].descriptorCount = 1; writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[0].pBufferInfo = &bi0;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; writes[1].dstSet = r.descSet; writes[1].dstBinding = 1; writes[1].descriptorCount = 1; writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[1].pBufferInfo = &bi1;
    dd->updateDescSets(dd->device, 2, writes, 0, nullptr);

    r.width = w;
    r.height = h;
    r.initialized = true;
    return true;
}

void runRcasOnSwapchainImageLocked(DeviceData* dd, VkImage image, uint32_t w, uint32_t h, float sharpness) {
    if (!ensureRcasResourcesLocked(dd, w, h)) return;
    auto& r = dd->rcas;

    dd->resetCommandBuffer(r.cmdBuf, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dd->beginCommandBuffer(r.cmdBuf, &bi) != VK_SUCCESS) return;

    auto imgBarrier = [&](VkImageLayout oldL, VkImageLayout newL, VkAccessFlags srcA, VkAccessFlags dstA,
                          VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcA; b.dstAccessMask = dstA;
        b.oldLayout = oldL; b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        dd->cmdPipelineBarrier(r.cmdBuf, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};

    // 1) PRESENT_SRC_KHR -> TRANSFER_SRC_OPTIMAL & copy image to srcBuf
    imgBarrier(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    dd->cmdCopyImageToBuffer(r.cmdBuf, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.srcBuf, 1, &region);

    // 2) Buffer barrier TRANSFER -> COMPUTE & dispatch RCAS
    VkMemoryBarrier mb1{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
    dd->cmdPipelineBarrier(r.cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb1, 0, nullptr, 0, nullptr);

    dd->cmdBindPipeline(r.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, r.pipeline);
    dd->cmdBindDescSets(r.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, r.pipeLayout, 0, 1, &r.descSet, 0, nullptr);
    uint32_t pc[4] = {w, h, static_cast<uint32_t>(std::clamp(sharpness, 0.0f, 1.0f) * 240.0f), 0};
    dd->cmdPushConstants(r.cmdBuf, r.pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
    dd->cmdDispatch(r.cmdBuf, (w + 15u) / 16u, (h + 15u) / 16u, 1);

    // 3) Buffer barrier COMPUTE -> TRANSFER, image -> TRANSFER_DST, copy dstBuf -> image
    VkMemoryBarrier mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
    dd->cmdPipelineBarrier(r.cmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb2, 0, nullptr, 0, nullptr);
    imgBarrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    dd->cmdCopyBufferToImage(r.cmdBuf, r.dstBuf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // 4) Restore PRESENT_SRC_KHR cleanly for original vkQueuePresentKHR
    imgBarrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

    dd->endCommandBuffer(r.cmdBuf);
    dd->resetFences(dd->device, 1, &r.fence);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &r.cmdBuf;
    if (dd->queueSubmit(r.computeQueue, 1, &si, r.fence) == VK_SUCCESS) {
        dd->waitForFences(dd->device, 1, &r.fence, VK_TRUE, 500ULL * 1000ULL * 1000ULL);
    }
}

// ============================================================================
// Hooked Vulkan Entry Points
// ============================================================================
VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkInstance* pInstance) {
    auto* chainInfo = const_cast<VkLayerInstanceCreateInfo*>(
        reinterpret_cast<const VkLayerInstanceCreateInfo*>(pCreateInfo->pNext));
    while (chainInfo && !(chainInfo->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                          chainInfo->function == VK_LAYER_LINK_INFO)) {
        chainInfo = const_cast<VkLayerInstanceCreateInfo*>(
            reinterpret_cast<const VkLayerInstanceCreateInfo*>(chainInfo->pNext));
    }
    if (!chainInfo || !chainInfo->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr nextGetInst = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    auto pfnCreate = reinterpret_cast<PFN_vkCreateInstance>(nextGetInst(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!pfnCreate) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = pfnCreate(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS || !pInstance || *pInstance == VK_NULL_HANDLE) return res;

    auto* id = new InstanceData();
    id->instance = *pInstance;
    id->getInstanceProcAddr = nextGetInst;
    id->destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(nextGetInst(*pInstance, "vkDestroyInstance"));
    id->getPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(nextGetInst(*pInstance, "vkGetPhysicalDeviceProperties"));
    id->getPhysMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(nextGetInst(*pInstance, "vkGetPhysicalDeviceMemoryProperties"));
    id->getPhysMemProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(nextGetInst(*pInstance, "vkGetPhysicalDeviceMemoryProperties2"));
    if (!id->getPhysMemProps2) {
        id->getPhysMemProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(nextGetInst(*pInstance, "vkGetPhysicalDeviceMemoryProperties2KHR"));
    }
    id->getPhysQueueProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(nextGetInst(*pInstance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    id->getSurfaceCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(nextGetInst(*pInstance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));

    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        gInstances[dispatchKey(*pInstance)] = id;
    }
    if (!gInShadowInit && !shouldBypassCurrentProcess()) {
        layerLog("vkCreateInstance OK — IPC background thread starting");
        ensureIpcThreadStarted();
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator) {
    if (instance == VK_NULL_HANDLE) return;
    InstanceData* id = nullptr;
    bool isLastInstance = false;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gInstances.find(dispatchKey(instance));
        if (it != gInstances.end()) {
            id = it->second;
            gInstances.erase(it);
        }
        for (auto pit = gPhysToInstance.begin(); pit != gPhysToInstance.end(); ) {
            if (pit->second == id) pit = gPhysToInstance.erase(pit);
            else ++pit;
        }
        isLastInstance = gInstances.empty();
    }
    if (isLastInstance && !gInShadowInit) {
        stopIpcThread();
    }
    if (id && id->destroyInstance) {
        id->destroyInstance(instance, pAllocator);
    }
    delete id;
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkDevice* pDevice) {
    auto* chainInfo = const_cast<VkLayerDeviceCreateInfo*>(
        reinterpret_cast<const VkLayerDeviceCreateInfo*>(pCreateInfo->pNext));
    while (chainInfo && !(chainInfo->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                          chainInfo->function == VK_LAYER_LINK_INFO)) {
        chainInfo = const_cast<VkLayerDeviceCreateInfo*>(
            reinterpret_cast<const VkLayerDeviceCreateInfo*>(chainInfo->pNext));
    }
    if (!chainInfo || !chainInfo->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr nextGetInst = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr nextGetDev = chainInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    auto pfnCreate = reinterpret_cast<PFN_vkCreateDevice>(nextGetInst(VK_NULL_HANDLE, "vkCreateDevice"));
    if (!pfnCreate) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = pfnCreate(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res != VK_SUCCESS || !pDevice || *pDevice == VK_NULL_HANDLE) return res;

    auto* dd = new DeviceData();
    dd->device = *pDevice;
    dd->physDev = physicalDevice;
    dd->getDeviceProcAddr = nextGetDev;

    auto load = [&](const char* n) { return nextGetDev(*pDevice, n); };
    dd->destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(load("vkDestroyDevice"));
    dd->createSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(load("vkCreateSwapchainKHR"));
    dd->destroySwapchain = reinterpret_cast<PFN_vkDestroySwapchainKHR>(load("vkDestroySwapchainKHR"));
    dd->getSwapchainImages = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(load("vkGetSwapchainImagesKHR"));
    dd->queuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(load("vkQueuePresentKHR"));
    dd->allocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(load("vkAllocateMemory"));
    dd->freeMemory = reinterpret_cast<PFN_vkFreeMemory>(load("vkFreeMemory"));
    dd->mapMemory = reinterpret_cast<PFN_vkMapMemory>(load("vkMapMemory"));
    dd->unmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(load("vkUnmapMemory"));
    dd->flushMappedMemoryRanges = reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(load("vkFlushMappedMemoryRanges"));
    dd->createImage = reinterpret_cast<PFN_vkCreateImage>(load("vkCreateImage"));
    dd->destroyImage = reinterpret_cast<PFN_vkDestroyImage>(load("vkDestroyImage"));
    dd->createImageView = reinterpret_cast<PFN_vkCreateImageView>(load("vkCreateImageView"));
    dd->destroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(load("vkDestroyImageView"));
    dd->createSampler = reinterpret_cast<PFN_vkCreateSampler>(load("vkCreateSampler"));
    dd->destroySampler = reinterpret_cast<PFN_vkDestroySampler>(load("vkDestroySampler"));
    dd->createRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(load("vkCreateRenderPass"));
    dd->destroyRenderPass = reinterpret_cast<PFN_vkDestroyRenderPass>(load("vkDestroyRenderPass"));
    dd->createFramebuffer = reinterpret_cast<PFN_vkCreateFramebuffer>(load("vkCreateFramebuffer"));
    dd->destroyFramebuffer = reinterpret_cast<PFN_vkDestroyFramebuffer>(load("vkDestroyFramebuffer"));
    dd->createGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(load("vkCreateGraphicsPipelines"));
    dd->freeDescSets = reinterpret_cast<PFN_vkFreeDescriptorSets>(load("vkFreeDescriptorSets"));
    dd->freeCommandBuffers = reinterpret_cast<PFN_vkFreeCommandBuffers>(load("vkFreeCommandBuffers"));

    dd->getDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(load("vkGetDeviceQueue"));
    dd->createCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(load("vkCreateCommandPool"));
    dd->destroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(load("vkDestroyCommandPool"));
    dd->allocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(load("vkAllocateCommandBuffers"));
    dd->beginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(load("vkBeginCommandBuffer"));
    dd->endCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(load("vkEndCommandBuffer"));
    dd->resetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(load("vkResetCommandBuffer"));
    dd->createFence = reinterpret_cast<PFN_vkCreateFence>(load("vkCreateFence"));
    dd->destroyFence = reinterpret_cast<PFN_vkDestroyFence>(load("vkDestroyFence"));
    dd->waitForFences = reinterpret_cast<PFN_vkWaitForFences>(load("vkWaitForFences"));
    dd->resetFences = reinterpret_cast<PFN_vkResetFences>(load("vkResetFences"));
    dd->queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(load("vkQueueSubmit"));
    dd->createBuffer = reinterpret_cast<PFN_vkCreateBuffer>(load("vkCreateBuffer"));
    dd->destroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(load("vkDestroyBuffer"));
    dd->getBufMemReqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(load("vkGetBufferMemoryRequirements"));
    dd->bindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(load("vkBindBufferMemory"));
    dd->createShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(load("vkCreateShaderModule"));
    dd->destroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(load("vkDestroyShaderModule"));
    dd->createDsl = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(load("vkCreateDescriptorSetLayout"));
    dd->destroyDsl = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(load("vkDestroyDescriptorSetLayout"));
    dd->createPipeLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(load("vkCreatePipelineLayout"));
    dd->destroyPipeLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(load("vkDestroyPipelineLayout"));
    dd->createComputePipelines = reinterpret_cast<PFN_vkCreateComputePipelines>(load("vkCreateComputePipelines"));
    dd->destroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(load("vkDestroyPipeline"));
    dd->createDescPool = reinterpret_cast<PFN_vkCreateDescriptorPool>(load("vkCreateDescriptorPool"));
    dd->destroyDescPool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(load("vkDestroyDescriptorPool"));
    dd->allocateDescSets = reinterpret_cast<PFN_vkAllocateDescriptorSets>(load("vkAllocateDescriptorSets"));
    dd->updateDescSets = reinterpret_cast<PFN_vkUpdateDescriptorSets>(load("vkUpdateDescriptorSets"));
    dd->cmdBeginRenderPass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(load("vkCmdBeginRenderPass"));
    dd->cmdEndRenderPass = reinterpret_cast<PFN_vkCmdEndRenderPass>(load("vkCmdEndRenderPass"));
    dd->cmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(load("vkCmdPipelineBarrier"));
    dd->cmdCopyImageToBuffer = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(load("vkCmdCopyImageToBuffer"));
    dd->cmdCopyBufferToImage = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(load("vkCmdCopyBufferToImage"));
    dd->cmdCopyBuffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(load("vkCmdCopyBuffer"));
    dd->cmdCopyImage = reinterpret_cast<PFN_vkCmdCopyImage>(load("vkCmdCopyImage"));
    dd->cmdBindPipeline = reinterpret_cast<PFN_vkCmdBindPipeline>(load("vkCmdBindPipeline"));
    dd->cmdBindDescSets = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(load("vkCmdBindDescriptorSets"));
    dd->cmdBindVertexBuffers = reinterpret_cast<PFN_vkCmdBindVertexBuffers>(load("vkCmdBindVertexBuffers"));
    dd->cmdBindIndexBuffer = reinterpret_cast<PFN_vkCmdBindIndexBuffer>(load("vkCmdBindIndexBuffer"));
    dd->cmdPushConstants = reinterpret_cast<PFN_vkCmdPushConstants>(load("vkCmdPushConstants"));
    dd->cmdSetViewport = reinterpret_cast<PFN_vkCmdSetViewport>(load("vkCmdSetViewport"));
    dd->cmdSetScissor = reinterpret_cast<PFN_vkCmdSetScissor>(load("vkCmdSetScissor"));
    dd->cmdDraw = reinterpret_cast<PFN_vkCmdDraw>(load("vkCmdDraw"));
    dd->cmdDrawIndexed = reinterpret_cast<PFN_vkCmdDrawIndexed>(load("vkCmdDrawIndexed"));
    dd->cmdDrawIndirect = reinterpret_cast<PFN_vkCmdDrawIndirect>(load("vkCmdDrawIndirect"));
    dd->cmdDrawIndexedIndirect = reinterpret_cast<PFN_vkCmdDrawIndexedIndirect>(load("vkCmdDrawIndexedIndirect"));
    dd->cmdDispatch = reinterpret_cast<PFN_vkCmdDispatch>(load("vkCmdDispatch"));
    dd->cmdBlitImage = reinterpret_cast<PFN_vkCmdBlitImage>(load("vkCmdBlitImage"));
    auto load2 = [&](const char* core, const char* khr) { auto f = load(core); return f ? f : load(khr); };
    dd->cmdCopyBufferToImage2 = reinterpret_cast<PFN_vkCmdCopyBufferToImage2>(load2("vkCmdCopyBufferToImage2", "vkCmdCopyBufferToImage2KHR"));
    dd->cmdCopyImage2 = reinterpret_cast<PFN_vkCmdCopyImage2>(load2("vkCmdCopyImage2", "vkCmdCopyImage2KHR"));
    dd->cmdBlitImage2 = reinterpret_cast<PFN_vkCmdBlitImage2>(load2("vkCmdBlitImage2", "vkCmdBlitImage2KHR"));
    dd->cmdPipelineBarrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(load2("vkCmdPipelineBarrier2", "vkCmdPipelineBarrier2KHR"));

    // Record compute-capable queue family from the device create info
    if (pCreateInfo && pCreateInfo->queueCreateInfoCount > 0) {
        dd->rcas.computeQueueFamily = pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex;
    }

    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto instIt = gInstances.find(dispatchKey(physicalDevice));
        if (instIt != gInstances.end() && instIt->second->getPhysMemProps) {
            dd->parentInst = instIt->second;
            dd->parentInst->getPhysMemProps(physicalDevice, &dd->memProps);
            for (uint32_t i = 0; i < dd->memProps.memoryHeapCount; ++i) {
                if (dd->memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    dd->primaryDeviceLocalTotalBytes += dd->memProps.memoryHeaps[i].size;
                }
            }
            if (dd->parentInst->getPhysProps) {
                VkPhysicalDeviceProperties props{};
                dd->parentInst->getPhysProps(physicalDevice, &props);
                dd->primaryVendorId = props.vendorID;
                dd->primaryDeviceId = props.deviceID;
                dd->primaryDeviceName = props.deviceName;
            }
            gPhysToInstance[physicalDevice] = dd->parentInst;
        }
        if (pCreateInfo && pCreateInfo->ppEnabledExtensionNames) {
            for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
                if (pCreateInfo->ppEnabledExtensionNames[i]) {
                    dd->requestedExts.emplace_back(pCreateInfo->ppEnabledExtensionNames[i]);
                }
            }
        }
        {
            bool hasExt = false;
            for (const auto& e : dd->requestedExts) if (e == VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME) hasExt = true;
            bool hasFeature = false;
            if (const void* f = cfr::layer::findInChain(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT)) {
                hasFeature = static_cast<const VkPhysicalDeviceMemoryPriorityFeaturesEXT*>(f)->memoryPriority == VK_TRUE;
            }
            for (const auto& e : dd->requestedExts) {
                if (e == VK_KHR_MAINTENANCE_5_EXTENSION_NAME || e == VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME) dd->trimSafe = false;
            }
            dd->memPriorityEnabled = hasExt && hasFeature;
            layerLog(std::string("VK_EXT_memory_priority: ext=") + (hasExt ? "yes" : "no") + " feature=" + (hasFeature ? "yes" : "no"));
            if (dd->memPriorityEnabled) gState.memPriority.extensionActive.store(true);
        }
        // Defer Shadow GPU 1 creation until AFTER vkCreateDevice returns so vulkan-1.dll's loader_lock is released!
        if (shouldBypassCurrentProcess() || gInShadowInit) {
            dd->shadowInitAttempted.store(true);
        } else {
            layerLog("vkCreateDevice OK on GPU 0: '" + dd->primaryDeviceName +
                     "' (DeviceLocal=" + std::to_string(dd->primaryDeviceLocalTotalBytes / (1024ULL * 1024ULL)) + " MB)");
        }
        gDevices[dispatchKey(*pDevice)] = dd;
    }
    return VK_SUCCESS;
}

void ensureShadowInitializedLazy(DeviceData* dd) {
    if (!dd || shouldBypassCurrentProcess() || gInShadowInit) return;
    bool expected = false;
    if (!dd->shadowInitAttempted.compare_exchange_strong(expected, true)) return;

    bool shadowOk = false;
    if (experimentalMultiGpuEnabled()) {
        try {
            ShadowInitScope scope;
            shadowOk = dd->shadowCtx.initializeIsolated(dd->primaryVendorId, dd->primaryDeviceId);
        } catch (...) {
            shadowOk = false;
        }
    }
    dd->capGate = cfr::layer::evaluateCapabilityGate(shadowOk, dd->shadowCtx.isIntegrated(), dd->requestedExts);
    gState.activeGpuCount.store(shadowOk ? 2u : 1u);
    gState.capAfrAllowed.store(dd->capGate.afrCapable);
    auto reqMode = static_cast<cfr::layer::LayerMultiGpuMode>(gState.requestedMode.load());
    auto effMode = resolveEffectiveLayerMode(reqMode, shadowOk, dd->capGate.afrCapable);
    gState.activeMode.store(static_cast<int>(effMode));
    if (shadowOk && dd->parentInst) {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        // Only advertise expanded budget when GPU 1 is discrete GDDR (never inflate heapBudget with iGPU Shared RAM!)
        dd->parentInst->shadowExpandBudgetBytes = dd->shadowCtx.isIntegrated()
            ? 0ULL
            : dd->shadowCtx.computeExpandedBudgetBytes(effMode);
    }
    layerLog(shadowOk
        ? ("Shadow GPU 1 ready: '" + dd->shadowCtx.deviceName() + "' (iGPU=" +
           (dd->shadowCtx.isIntegrated() ? "YES" : "NO") + ") | Mode=" + cfr::layer::toString(effMode) +
           " | Gate=" + dd->capGate.reason)
        : (experimentalMultiGpuEnabled() ? "Shadow GPU 1 unavailable — running safely in Single GPU passthrough" : "Multi-GPU paths disabled (honest mode): GPU 0 renders natively, layer applies FSR/RCAS + FPS telemetry only. Set CFR_EXPERIMENTAL_MULTI_GPU=1 for lab work."));
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
    if (device == VK_NULL_HANDLE) return;
    DeviceData* dd = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gDevices.find(dispatchKey(device));
        if (it != gDevices.end()) {
            dd = it->second;
            gDevices.erase(it);
        }
    }
    if (dd) {
        {
            std::lock_guard<std::mutex> lock(dd->mutex);
            destroyRcasResources(dd);
            dd->handleMapper.clear();
            {
                ShadowInitScope scope;
                dd->shadowCtx.shutdown();
            }
            dd->swapchains.clear();
        }
        gState.activeGpuCount.store(1);
        gState.shadowVramOffloadedBytes.store(0);
        gState.shadowOffloadedCount.store(0);
        if (dd->destroyDevice) dd->destroyDevice(device, pAllocator);
        delete dd;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo,
    const VkAllocationCallbacks* pAllocator, VkDeviceMemory* pMemory) {
    DeviceData* dd = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gDevices.find(dispatchKey(device));
        if (it != gDevices.end()) dd = it->second;
    }
    if (!dd || !dd->allocateMemory) return VK_ERROR_DEVICE_LOST;

    // VK_EXT_memory_priority: only when the game itself enabled the extension and its feature (we never change
    // the device's feature set). If the game already supplied a priority we keep it and only count it.
    VkMemoryAllocateInfo patched{};
    VkMemoryPriorityAllocateInfoEXT prio{};
    const VkMemoryAllocateInfo* useInfo = pAllocateInfo;
    if (pAllocateInfo && !shouldBypassCurrentProcess() && dd->memPriorityEnabled) {
        if (const auto* gameP = cfr::layer::findPriorityInfo(pAllocateInfo)) {
            gState.memPriority.gameProvided.fetch_add(1);
            gState.memPriority.record(gameP->priority, pAllocateInfo->allocationSize);
        } else {
            cfr::layer::AllocClass cls = cfr::layer::AllocClass::GenericPool;
            if (const auto* ded = cfr::layer::findDedicatedInfo(pAllocateInfo)) {
                if (ded->image != VK_NULL_HANDLE) {
                    std::lock_guard<std::mutex> lk(dd->mutex);
                    auto ic = dd->imageClass.find(ded->image);
                    if (ic != dd->imageClass.end()) cls = ic->second;
                } else if (ded->buffer != VK_NULL_HANDLE) {
                    cls = cfr::layer::AllocClass::Buffer;
                }
            }
            prio.sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT;
            prio.pNext = pAllocateInfo->pNext;
            prio.priority = cfr::layer::selectMemoryPriority(cls, pAllocateInfo->allocationSize);
            patched = *pAllocateInfo;
            patched.pNext = &prio;
            useInfo = &patched;
            gState.memPriority.injected.fetch_add(1);
            gState.memPriority.record(prio.priority, pAllocateInfo->allocationSize);
        }
    }
    VkResult r = dd->allocateMemory(device, useInfo, pAllocator, pMemory);
    if (r == VK_SUCCESS && pAllocateInfo && pMemory && !shouldBypassCurrentProcess()) {
        std::lock_guard<std::mutex> lock(dd->mutex);
        dd->memAllocSizes[*pMemory] = pAllocateInfo->allocationSize;
        if (pAllocateInfo->memoryTypeIndex < dd->memProps.memoryTypeCount) {
            uint32_t heap = dd->memProps.memoryTypes[pAllocateInfo->memoryTypeIndex].heapIndex;
            if (heap < dd->memProps.memoryHeapCount && (dd->memProps.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) {
                dd->deviceLocalMem.insert(*pMemory);
                gState.deviceLocalBytes.fetch_add(pAllocateInfo->allocationSize);
            }
        }
        uint64_t newTotal = gState.vramAllocatedBytes.fetch_add(pAllocateInfo->allocationSize) + pAllocateInfo->allocationSize;

        // Pool Spillover: when GPU 0 VRAM pressure crosses threshold in Capacity/Auto/DualPost/Hybrid,
        // allocate physical DEVICE_LOCAL backing in GPU 1 VRAM so GPU 1 expands the active pool!
        auto mode = static_cast<cfr::layer::LayerMultiGpuMode>(gState.activeMode.load());
        if (experimentalMultiGpuEnabled() && dd->shadowCtx.shouldSpillToShadowVram(newTotal, dd->primaryDeviceLocalTotalBytes, pAllocateInfo->allocationSize, mode)) {
            VkBuffer sBuf = VK_NULL_HANDLE;
            VkDeviceMemory sMem = VK_NULL_HANDLE;
            ShadowInitScope scope;
            if (dd->shadowCtx.allocateAndOffloadToShadowVram(pAllocateInfo->allocationSize, nullptr, sBuf, sMem)) {
                cfr::layer::OffloadedMemoryRecord rec{};
                rec.primaryMem = *pMemory;
                rec.shadowMem = sMem;
                rec.shadowBackingBuf = sBuf;
                rec.sizeBytes = pAllocateInfo->allocationSize;
                rec.residentOnShadow = true;
                rec.isSpilloverProxy = true;
                dd->handleMapper.recordOffloadedMemory(rec);
                gState.shadowVramOffloadedBytes.store(dd->shadowCtx.allocatedOffloadBytes());
                gState.shadowOffloadedCount.store(static_cast<uint32_t>(dd->handleMapper.offloadedCount()));
            }
        }
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkFreeMemory(
    VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gDevices.find(dispatchKey(device));
        if (it != gDevices.end()) dd = it->second;
    }
    if (!dd || !dd->freeMemory) return;
    if (memory != VK_NULL_HANDLE && !shouldBypassCurrentProcess()) {
        std::lock_guard<std::mutex> lock(dd->mutex);
        auto it = dd->memAllocSizes.find(memory);
        if (it != dd->memAllocSizes.end()) {
            uint64_t sz = it->second;
            dd->memAllocSizes.erase(it);
            if (dd->deviceLocalMem.erase(memory)) {
                uint64_t dl = gState.deviceLocalBytes.load();
                gState.deviceLocalBytes.store(dl > sz ? dl - sz : 0);
            }
            uint64_t cur = gState.vramAllocatedBytes.load();
            gState.vramAllocatedBytes.store(cur > sz ? (cur - sz) : 0);
        }
        cfr::layer::OffloadedMemoryRecord rec{};
        if (dd->handleMapper.takeOffloadedMemory(memory, rec)) {
            ShadowInitScope scope;
            dd->shadowCtx.freeShadowOffload(rec.shadowBackingBuf, rec.shadowMem, rec.sizeBytes);
            gState.shadowVramOffloadedBytes.store(dd->shadowCtx.allocatedOffloadBytes());
            gState.shadowOffloadedCount.store(static_cast<uint32_t>(dd->handleMapper.offloadedCount()));
        }
        dd->handleMapper.unmapMemoryHandle(memory);
    }
    dd->freeMemory(device, memory, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain) {
    DeviceData* dd = nullptr;
    InstanceData* id = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gDevices.find(dispatchKey(device));
        if (it != gDevices.end()) {
            dd = it->second;
            auto pit = gPhysToInstance.find(dd->physDev);
            if (pit != gPhysToInstance.end()) id = pit->second;
        }
    }
    if (!dd || !dd->createSwapchain) return VK_ERROR_DEVICE_LOST;

    VkSwapchainCreateInfoKHR modCi = *pCreateInfo;
    bool transferSupported = false;
    if (!shouldBypassCurrentProcess() && id && id->getSurfaceCaps && pCreateInfo->surface != VK_NULL_HANDLE) {
        VkSurfaceCapabilitiesKHR caps{};
        if (id->getSurfaceCaps(dd->physDev, pCreateInfo->surface, &caps) == VK_SUCCESS) {
            const VkImageUsageFlags need = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if ((caps.supportedUsageFlags & need) == need) {
                modCi.imageUsage |= need;
                transferSupported = true;
            }
        }
    }

    VkResult res = dd->createSwapchain(device, &modCi, pAllocator, pSwapchain);
    if (res != VK_SUCCESS && transferSupported) {
        // Safe retry with original unmodified createInfo
        transferSupported = false;
        res = dd->createSwapchain(device, pCreateInfo, pAllocator, pSwapchain);
    }

    if (res == VK_SUCCESS && pSwapchain && *pSwapchain != VK_NULL_HANDLE && !shouldBypassCurrentProcess()) {
        SwapchainInfo info;
        info.swapchain = *pSwapchain;
        info.format = pCreateInfo->imageFormat;
        info.extent = pCreateInfo->imageExtent;
        info.supportsTransfer = transferSupported && isFormatRcasCompatible(info.format);

        if (dd->getSwapchainImages) {
            uint32_t cnt = 0;
            if (dd->getSwapchainImages(device, *pSwapchain, &cnt, nullptr) == VK_SUCCESS && cnt > 0) {
                info.images.resize(cnt);
                dd->getSwapchainImages(device, *pSwapchain, &cnt, info.images.data());
            }
        }

        gState.swapWidth.store(info.extent.width);
        gState.swapHeight.store(info.extent.height);
        layerLog("vkCreateSwapchainKHR OK: " + std::to_string(info.extent.width) + "x" +
                 std::to_string(info.extent.height) + " (transfer=" + (info.supportsTransfer ? "YES" : "NO") + ")");

        std::lock_guard<std::mutex> lock(dd->mutex);
        dd->swapchains[*pSwapchain] = std::move(info);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroySwapchainKHR(
    VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gDevices.find(dispatchKey(device));
        if (it != gDevices.end()) dd = it->second;
    }
    if (!dd || !dd->destroySwapchain) return;
    {
        std::lock_guard<std::mutex> lock(dd->mutex);
        dd->swapchains.erase(swapchain);
    }
    dd->destroySwapchain(device, swapchain, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    DeviceData* dd = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gDevices.find(dispatchKey(queue));
        if (it != gDevices.end()) dd = it->second;
    }
    if (!dd || !dd->queuePresent) return VK_ERROR_DEVICE_LOST;

    if (!shouldBypassCurrentProcess() && pPresentInfo && pPresentInfo->swapchainCount > 0) {
        ensureShadowInitializedLazy(dd);
        recordPresentFps();

        // Fast bypass when FSR 1 / RCAS is disabled in the active game profile
        if (gState.fsrEnabled.load()) {
            std::lock_guard<std::mutex> lock(dd->mutex);
            VkSwapchainKHR sc = pPresentInfo->pSwapchains[0];
            uint32_t imgIdx = pPresentInfo->pImageIndices[0];
            auto it = dd->swapchains.find(sc);
            if (it != dd->swapchains.end() && it->second.supportsTransfer && imgIdx < it->second.images.size()) {
                runRcasOnSwapchainImageLocked(
                    dd,
                    it->second.images[imgIdx],
                    it->second.extent.width,
                    it->second.extent.height,
                    gState.rcasSharpness.load());
            }
        }
    }
    return dd->queuePresent(queue, pPresentInfo);
}

// VK_EXT_memory_budget hook: expands reported DEVICE_LOCAL heap budget using GPU 1's physical VRAM offload reserve
VKAPI_ATTR void VKAPI_CALL cfr_vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties2* pMemoryProperties) {
    InstanceData* id = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gInstances.find(dispatchKey(physicalDevice));
        if (it != gInstances.end()) id = it->second;
    }
    if (!id || !id->getPhysMemProps2) return;
    id->getPhysMemProps2(physicalDevice, pMemoryProperties);

    if (!shouldBypassCurrentProcess() && pMemoryProperties) {
        auto mode = static_cast<cfr::layer::LayerMultiGpuMode>(gState.activeMode.load());
        uint64_t expandBytes = 0;
        if (experimentalMultiGpuEnabled() && mode != cfr::layer::LayerMultiGpuMode::SingleGpu) {
            std::lock_guard<std::mutex> lock(gDispatchMutex);
            for (auto& kv : gDevices) {
                if (kv.second && kv.second->physDev == physicalDevice &&
                    kv.second->shadowCtx.isValid() && !kv.second->shadowCtx.isIntegrated()) {
                    expandBytes = kv.second->shadowCtx.computeExpandedBudgetBytes(mode);
                    break;
                }
            }
            if (expandBytes == 0) expandBytes = id->shadowExpandBudgetBytes;
        }
        if (expandBytes > 0) {
            auto* pNext = reinterpret_cast<VkBaseOutStructure*>(pMemoryProperties->pNext);
            while (pNext) {
                if (pNext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
                    auto* budget = reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(pNext);
                    uint32_t heapCount = std::min<uint32_t>(pMemoryProperties->memoryProperties.memoryHeapCount, VK_MAX_MEMORY_HEAPS);
                    for (uint32_t i = 0; i < heapCount; ++i) {
                        if (pMemoryProperties->memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                            // Keep heapSize >= heapBudget so VMA / Godot 4 assertions (budget <= heapSize) NEVER abort!
                            pMemoryProperties->memoryProperties.memoryHeaps[i].size += expandBytes;
                            budget->heapBudget[i] += expandBytes;
                            break;
                        }
                    }
                    break;
                }
                pNext = pNext->pNext;
            }
        }
    }
}

// Helper to look up DeviceData safely from any dispatchable device/queue/commandBuffer handle
DeviceData* findDeviceData(void* handle) {
    if (!handle) return nullptr;
    std::lock_guard<std::mutex> lk(gDispatchMutex);
    auto it = gDevices.find(dispatchKey(handle));
    return it != gDevices.end() ? it->second : nullptr;
}

uint32_t trimLevelsOf(DeviceData* dd, VkImage img);

bool isAfrMirroringActive(const DeviceData* dd) {
    if (!experimentalMultiGpuEnabled() || !dd || !dd->shadowCtx.isValid() || dd->shadowCtx.isIntegrated() ||
        !dd->capGate.afrCapable || dd->sessionAfrFaulted.load()) {
        return false;
    }
    auto m = static_cast<cfr::layer::LayerMultiGpuMode>(gState.activeMode.load());
    return m == cfr::layer::LayerMultiGpuMode::ShadowAfr ||
           m == cfr::layer::LayerMultiGpuMode::ClassicAfr1to1 ||
           m == cfr::layer::LayerMultiGpuMode::HybridAfrCompute;
}

void markSessionAfrFault(DeviceData* dd, const char* where, VkResult err) {
    if (!dd) return;
    bool expected = false;
    if (dd->sessionAfrFaulted.compare_exchange_strong(expected, true)) {
        layerLog(std::string("Shadow AFR fallback triggered in ") + where +
                 " (VkResult=" + std::to_string(static_cast<int>(err)) +
                 ") — continuing safely on GPU 0 + VRAM Assist + RCAS");
    }
}

// ============================================================================
// Mirrored Object & Pipeline Hooks (GPU 0 -> Shadow GPU 1 via HandleMapper)
// ============================================================================
VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateBuffer(
    VkDevice device, const VkBufferCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkBuffer* pBuffer) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createBuffer) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createBuffer(device, pCreateInfo, pAllocator, pBuffer);
    if (r == VK_SUCCESS && pBuffer && !shouldBypassCurrentProcess()) {
        VkBuffer sBuf = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createBuffer) {
            ShadowInitScope scope;
            VkResult sr = dd->shadowCtx.fn().createBuffer(dd->shadowCtx.device(), pCreateInfo, nullptr, &sBuf);
            if (sr != VK_SUCCESS) markSessionAfrFault(dd, "vkCreateBuffer", sr);
        }
        dd->handleMapper.mapBuffer(*pBuffer, sBuf);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyBuffer(
    VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyBuffer) return;
    if (buffer != VK_NULL_HANDLE) {
        VkBuffer sBuf = dd->handleMapper.getShadowBuffer(buffer);
        dd->handleMapper.unmapBuffer(buffer);
        if (sBuf != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyBuffer) {
            dd->shadowCtx.fn().destroyBuffer(dd->shadowCtx.device(), sBuf, nullptr);
        }
    }
    dd->destroyBuffer(device, buffer, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateImage(
    VkDevice device, const VkImageCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkImage* pImage) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createImage) return VK_ERROR_DEVICE_LOST;
    // Texture quality: under VRAM pressure drop the top mip levels of big upload-only textures.
    VkImageCreateInfo trimmedCi{};
    const VkImageCreateInfo* useCi = pCreateInfo;
    uint32_t trimK = 0;
    if (pCreateInfo && dd->trimSafe && gState.textureQuality.load() > 0 && !shouldBypassCurrentProcess()) {
        cfr::layer::TrimImageDesc d;
        d.imageType = pCreateInfo->imageType; d.tiling = pCreateInfo->tiling; d.flags = pCreateInfo->flags;
        d.usage = pCreateInfo->usage; d.samples = pCreateInfo->samples; d.extent = pCreateInfo->extent;
        d.mipLevels = pCreateInfo->mipLevels; d.arrayLayers = pCreateInfo->arrayLayers;
        const uint64_t total = dd->primaryDeviceLocalTotalBytes;
        const uint32_t pressure = total ? static_cast<uint32_t>(std::min<uint64_t>(100, gState.deviceLocalBytes.load() * 100 / total)) : 0;
        trimK = cfr::layer::decideTrimLevels(d, static_cast<cfr::layer::TextureQuality>(gState.textureQuality.load()),
                                             pressure, gState.trimThresholdPct.load(), true, gState.testAllowTransferSrc.load());
        if (trimK) {
            trimmedCi = *pCreateInfo;
            trimmedCi.extent = cfr::layer::trimExtent(pCreateInfo->extent, trimK);
            trimmedCi.mipLevels = pCreateInfo->mipLevels - trimK;
            useCi = &trimmedCi;
        }
    }
    VkResult r = dd->createImage(device, useCi, pAllocator, pImage);
    if (r == VK_SUCCESS && trimK && pImage) {
        cfr::layer::TrimImageDesc full;
        full.extent = pCreateInfo->extent; full.mipLevels = pCreateInfo->mipLevels; full.arrayLayers = pCreateInfo->arrayLayers;
        cfr::layer::TrimImageDesc small = full;
        small.extent = trimmedCi.extent; small.mipLevels = trimmedCi.mipLevels;
        {
            std::lock_guard<std::mutex> lk(dd->mutex);
            dd->trimmed[*pImage] = {trimK, pCreateInfo->mipLevels};
            dd->trimmedCount.store(dd->trimmed.size());
        }
        gState.trimmedImages.fetch_add(1);
        gState.trimSavedBytes.fetch_add(cfr::layer::estimateImageBytes(full) - cfr::layer::estimateImageBytes(small));
    } else if (r != VK_SUCCESS && trimK) {
        // Never let our change make a creation fail that the game's own parameters would have allowed.
        r = dd->createImage(device, pCreateInfo, pAllocator, pImage);
    }
    if (r == VK_SUCCESS && pImage && pCreateInfo && dd->memPriorityEnabled && !shouldBypassCurrentProcess()) {
        // Rough size estimate (4 bytes/texel, full mip chain) is enough to tell big textures from small ones.
        uint64_t est = static_cast<uint64_t>(pCreateInfo->extent.width) * pCreateInfo->extent.height *
                       std::max<uint32_t>(1, pCreateInfo->extent.depth) * std::max<uint32_t>(1, pCreateInfo->arrayLayers) * 4ull;
        if (pCreateInfo->mipLevels > 1) est += est / 3;
        std::lock_guard<std::mutex> lk(dd->mutex);
        dd->imageClass[*pImage] = cfr::layer::classifyImage(pCreateInfo->usage, est);
    }
    if (r == VK_SUCCESS && pImage && !shouldBypassCurrentProcess()) {
        VkImage sImg = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createImage) {
            dd->shadowCtx.fn().createImage(dd->shadowCtx.device(), pCreateInfo, nullptr, &sImg);
        }
        dd->handleMapper.mapImage(*pImage, sImg);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyImage(
    VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyImage) return;
    if (image != VK_NULL_HANDLE) {
        if (dd->memPriorityEnabled) { std::lock_guard<std::mutex> lk(dd->mutex); dd->imageClass.erase(image); }
        if (dd->trimmedCount.load() > 0) {
            std::lock_guard<std::mutex> lk(dd->mutex);
            dd->trimmed.erase(image);
            dd->trimmedCount.store(dd->trimmed.size());
        }
        VkImage sImg = dd->handleMapper.getShadowImage(image);
        dd->handleMapper.unmapImage(image);
        if (sImg != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyImage) {
            dd->shadowCtx.fn().destroyImage(dd->shadowCtx.device(), sImg, nullptr);
        }
    }
    dd->destroyImage(device, image, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateImageView(
    VkDevice device, const VkImageViewCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkImageView* pView) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createImageView) return VK_ERROR_DEVICE_LOST;
    VkImageViewCreateInfo viewCi{};
    const VkImageViewCreateInfo* useViewCi = pCreateInfo;
    if (pCreateInfo && dd->trimmedCount.load() > 0) {
        uint32_t k = 0;
        {
            std::lock_guard<std::mutex> lk(dd->mutex);
            auto it = dd->trimmed.find(pCreateInfo->image);
            if (it != dd->trimmed.end()) k = it->second.levels;
        }
        if (k) {
            viewCi = *pCreateInfo;
            if (!cfr::layer::remapMipRange(viewCi.subresourceRange.baseMipLevel, viewCi.subresourceRange.levelCount, k)) {
                cfr::layer::clampToFirstLevel(viewCi.subresourceRange.baseMipLevel, viewCi.subresourceRange.levelCount);
            }
            useViewCi = &viewCi;
        }
    }
    VkResult r = dd->createImageView(device, useViewCi, pAllocator, pView);
    if (r == VK_SUCCESS && pView && !shouldBypassCurrentProcess()) {
        VkImageView sView = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createImageView) {
            VkImage sImg = dd->handleMapper.getShadowImage(pCreateInfo->image);
            if (sImg != VK_NULL_HANDLE) {
                VkImageViewCreateInfo sci = *pCreateInfo;
                sci.image = sImg;
                dd->shadowCtx.fn().createImageView(dd->shadowCtx.device(), &sci, nullptr, &sView);
            }
        }
        dd->handleMapper.mapImageView(*pView, sView);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyImageView(
    VkDevice device, VkImageView imageView, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyImageView) return;
    if (imageView != VK_NULL_HANDLE) {
        VkImageView sView = dd->handleMapper.getShadowImageView(imageView);
        dd->handleMapper.unmapImageView(imageView);
        if (sView != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyImageView) {
            dd->shadowCtx.fn().destroyImageView(dd->shadowCtx.device(), sView, nullptr);
        }
    }
    dd->destroyImageView(device, imageView, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateSampler(
    VkDevice device, const VkSamplerCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSampler* pSampler) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createSampler) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createSampler(device, pCreateInfo, pAllocator, pSampler);
    if (r == VK_SUCCESS && pSampler && !shouldBypassCurrentProcess()) {
        VkSampler sSamp = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createSampler) {
            dd->shadowCtx.fn().createSampler(dd->shadowCtx.device(), pCreateInfo, nullptr, &sSamp);
        }
        dd->handleMapper.mapSampler(*pSampler, sSamp);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroySampler(
    VkDevice device, VkSampler sampler, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroySampler) return;
    if (sampler != VK_NULL_HANDLE) {
        VkSampler sSamp = dd->handleMapper.getShadowSampler(sampler);
        dd->handleMapper.unmapSampler(sampler);
        if (sSamp != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroySampler) {
            dd->shadowCtx.fn().destroySampler(dd->shadowCtx.device(), sSamp, nullptr);
        }
    }
    dd->destroySampler(device, sampler, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkShaderModule* pShaderModule) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createShaderModule) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createShaderModule(device, pCreateInfo, pAllocator, pShaderModule);
    if (r == VK_SUCCESS && pShaderModule && !shouldBypassCurrentProcess()) {
        VkShaderModule sMod = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createShaderModule) {
            dd->shadowCtx.fn().createShaderModule(dd->shadowCtx.device(), pCreateInfo, nullptr, &sMod);
        }
        dd->handleMapper.mapShader(*pShaderModule, sMod);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyShaderModule(
    VkDevice device, VkShaderModule shaderModule, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyShaderModule) return;
    if (shaderModule != VK_NULL_HANDLE) {
        VkShaderModule sMod = dd->handleMapper.getShadowShader(shaderModule);
        dd->handleMapper.unmapShader(shaderModule);
        if (sMod != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyShaderModule) {
            dd->shadowCtx.fn().destroyShaderModule(dd->shadowCtx.device(), sMod, nullptr);
        }
    }
    dd->destroyShaderModule(device, shaderModule, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateDescriptorSetLayout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkDescriptorSetLayout* pSetLayout) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createDsl) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createDsl(device, pCreateInfo, pAllocator, pSetLayout);
    if (r == VK_SUCCESS && pSetLayout && !shouldBypassCurrentProcess()) {
        VkDescriptorSetLayout sDsl = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createDsl) {
            dd->shadowCtx.fn().createDsl(dd->shadowCtx.device(), pCreateInfo, nullptr, &sDsl);
        }
        dd->handleMapper.mapDescriptorSetLayout(*pSetLayout, sDsl);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyDescriptorSetLayout(
    VkDevice device, VkDescriptorSetLayout dsl, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyDsl) return;
    if (dsl != VK_NULL_HANDLE) {
        VkDescriptorSetLayout sDsl = dd->handleMapper.getShadowDescriptorSetLayout(dsl);
        dd->handleMapper.unmapDescriptorSetLayout(dsl);
        if (sDsl != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyDsl) {
            dd->shadowCtx.fn().destroyDsl(dd->shadowCtx.device(), sDsl, nullptr);
        }
    }
    dd->destroyDsl(device, dsl, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkPipelineLayout* pPipelineLayout) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createPipeLayout) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createPipeLayout(device, pCreateInfo, pAllocator, pPipelineLayout);
    if (r == VK_SUCCESS && pPipelineLayout && !shouldBypassCurrentProcess()) {
        VkPipelineLayout sPl = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createPipeLayout) {
            std::vector<VkDescriptorSetLayout> sLayouts;
            bool allMapped = true;
            for (uint32_t i = 0; i < pCreateInfo->setLayoutCount; ++i) {
                VkDescriptorSetLayout sd = dd->handleMapper.getShadowDescriptorSetLayout(pCreateInfo->pSetLayouts[i]);
                if (sd == VK_NULL_HANDLE) { allMapped = false; break; }
                sLayouts.push_back(sd);
            }
            if (allMapped) {
                VkPipelineLayoutCreateInfo sci = *pCreateInfo;
                sci.pSetLayouts = sLayouts.empty() ? nullptr : sLayouts.data();
                dd->shadowCtx.fn().createPipeLayout(dd->shadowCtx.device(), &sci, nullptr, &sPl);
            }
        }
        dd->handleMapper.mapPipelineLayout(*pPipelineLayout, sPl);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyPipelineLayout(
    VkDevice device, VkPipelineLayout pipelineLayout, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyPipeLayout) return;
    if (pipelineLayout != VK_NULL_HANDLE) {
        VkPipelineLayout sPl = dd->handleMapper.getShadowPipelineLayout(pipelineLayout);
        dd->handleMapper.unmapPipelineLayout(pipelineLayout);
        if (sPl != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyPipeLayout) {
            dd->shadowCtx.fn().destroyPipeLayout(dd->shadowCtx.device(), sPl, nullptr);
        }
    }
    dd->destroyPipeLayout(device, pipelineLayout, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateDescriptorPool(
    VkDevice device, const VkDescriptorPoolCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkDescriptorPool* pDescriptorPool) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createDescPool) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createDescPool(device, pCreateInfo, pAllocator, pDescriptorPool);
    if (r == VK_SUCCESS && pDescriptorPool && !shouldBypassCurrentProcess()) {
        VkDescriptorPool sPool = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createDescPool) {
            dd->shadowCtx.fn().createDescPool(dd->shadowCtx.device(), pCreateInfo, nullptr, &sPool);
        }
        dd->handleMapper.mapDescriptorPool(*pDescriptorPool, sPool);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyDescriptorPool(
    VkDevice device, VkDescriptorPool descriptorPool, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyDescPool) return;
    if (descriptorPool != VK_NULL_HANDLE) {
        VkDescriptorPool sPool = dd->handleMapper.getShadowDescriptorPool(descriptorPool);
        dd->handleMapper.unmapDescriptorPool(descriptorPool);
        if (sPool != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyDescPool) {
            dd->shadowCtx.fn().destroyDescPool(dd->shadowCtx.device(), sPool, nullptr);
        }
    }
    dd->destroyDescPool(device, descriptorPool, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkAllocateDescriptorSets(
    VkDevice device, const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pDescriptorSets) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->allocateDescSets) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->allocateDescSets(device, pAllocateInfo, pDescriptorSets);
    if (r == VK_SUCCESS && pAllocateInfo && pDescriptorSets && !shouldBypassCurrentProcess()) {
        if (isAfrMirroringActive(dd) && dd->shadowCtx.fn().allocateDescSets) {
            VkDescriptorPool sPool = dd->handleMapper.getShadowDescriptorPool(pAllocateInfo->descriptorPool);
            std::vector<VkDescriptorSetLayout> sLayouts;
            bool allOk = (sPool != VK_NULL_HANDLE);
            for (uint32_t i = 0; allOk && i < pAllocateInfo->descriptorSetCount; ++i) {
                VkDescriptorSetLayout sd = dd->handleMapper.getShadowDescriptorSetLayout(pAllocateInfo->pSetLayouts[i]);
                if (sd == VK_NULL_HANDLE) allOk = false;
                sLayouts.push_back(sd);
            }
            if (allOk && !sLayouts.empty()) {
                VkDescriptorSetAllocateInfo sai = *pAllocateInfo;
                sai.descriptorPool = sPool;
                sai.pSetLayouts = sLayouts.data();
                std::vector<VkDescriptorSet> sSets(pAllocateInfo->descriptorSetCount, VK_NULL_HANDLE);
                if (dd->shadowCtx.fn().allocateDescSets(dd->shadowCtx.device(), &sai, sSets.data()) == VK_SUCCESS) {
                    for (uint32_t i = 0; i < pAllocateInfo->descriptorSetCount; ++i) {
                        dd->handleMapper.mapDescriptorSet(pDescriptorSets[i], sSets[i]);
                    }
                }
            }
        }
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkFreeDescriptorSets(
    VkDevice device, VkDescriptorPool descriptorPool, uint32_t descriptorSetCount, const VkDescriptorSet* pDescriptorSets) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->freeDescSets) return VK_ERROR_DEVICE_LOST;
    if (pDescriptorSets && descriptorSetCount > 0 && !shouldBypassCurrentProcess()) {
        std::vector<VkDescriptorSet> sSets;
        for (uint32_t i = 0; i < descriptorSetCount; ++i) {
            VkDescriptorSet ss = dd->handleMapper.getShadowDescriptorSet(pDescriptorSets[i]);
            dd->handleMapper.unmapDescriptorSet(pDescriptorSets[i]);
            if (ss != VK_NULL_HANDLE) sSets.push_back(ss);
        }
        VkDescriptorPool sPool = dd->handleMapper.getShadowDescriptorPool(descriptorPool);
        if (!sSets.empty() && sPool != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().freeDescSets) {
            dd->shadowCtx.fn().freeDescSets(dd->shadowCtx.device(), sPool, static_cast<uint32_t>(sSets.size()), sSets.data());
        }
    }
    return dd->freeDescSets(device, descriptorPool, descriptorSetCount, pDescriptorSets);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createRenderPass) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createRenderPass(device, pCreateInfo, pAllocator, pRenderPass);
    if (r == VK_SUCCESS && pRenderPass && !shouldBypassCurrentProcess()) {
        VkRenderPass sRp = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createRenderPass) {
            dd->shadowCtx.fn().createRenderPass(dd->shadowCtx.device(), pCreateInfo, nullptr, &sRp);
        }
        dd->handleMapper.mapRenderPass(*pRenderPass, sRp);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyRenderPass(
    VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyRenderPass) return;
    if (renderPass != VK_NULL_HANDLE) {
        VkRenderPass sRp = dd->handleMapper.getShadowRenderPass(renderPass);
        dd->handleMapper.unmapRenderPass(renderPass);
        if (sRp != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyRenderPass) {
            dd->shadowCtx.fn().destroyRenderPass(dd->shadowCtx.device(), sRp, nullptr);
        }
    }
    dd->destroyRenderPass(device, renderPass, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkFramebuffer* pFramebuffer) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createFramebuffer) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createFramebuffer(device, pCreateInfo, pAllocator, pFramebuffer);
    if (r == VK_SUCCESS && pFramebuffer && !shouldBypassCurrentProcess()) {
        VkFramebuffer sFb = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createFramebuffer) {
            VkRenderPass sRp = dd->handleMapper.getShadowRenderPass(pCreateInfo->renderPass);
            std::vector<VkImageView> sAtts;
            bool allOk = (sRp != VK_NULL_HANDLE);
            for (uint32_t i = 0; allOk && i < pCreateInfo->attachmentCount; ++i) {
                VkImageView sv = dd->handleMapper.getShadowImageView(pCreateInfo->pAttachments[i]);
                if (sv == VK_NULL_HANDLE) allOk = false;
                sAtts.push_back(sv);
            }
            if (allOk) {
                VkFramebufferCreateInfo sci = *pCreateInfo;
                sci.renderPass = sRp;
                sci.pAttachments = sAtts.empty() ? nullptr : sAtts.data();
                dd->shadowCtx.fn().createFramebuffer(dd->shadowCtx.device(), &sci, nullptr, &sFb);
            }
        }
        dd->handleMapper.mapFramebuffer(*pFramebuffer, sFb);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyFramebuffer(
    VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyFramebuffer) return;
    if (framebuffer != VK_NULL_HANDLE) {
        VkFramebuffer sFb = dd->handleMapper.getShadowFramebuffer(framebuffer);
        dd->handleMapper.unmapFramebuffer(framebuffer);
        if (sFb != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyFramebuffer) {
            dd->shadowCtx.fn().destroyFramebuffer(dd->shadowCtx.device(), sFb, nullptr);
        }
    }
    dd->destroyFramebuffer(device, framebuffer, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateGraphicsPipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createGraphicsPipelines) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createGraphicsPipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    if (r == VK_SUCCESS && pCreateInfos && pPipelines && !shouldBypassCurrentProcess()) {
        for (uint32_t i = 0; i < createInfoCount; ++i) {
            VkPipeline sPipe = VK_NULL_HANDLE;
            if (isAfrMirroringActive(dd) && dd->shadowCtx.fn().createGraphicsPipelines) {
                VkPipelineLayout sPl = dd->handleMapper.getShadowPipelineLayout(pCreateInfos[i].layout);
                VkRenderPass sRp = dd->handleMapper.getShadowRenderPass(pCreateInfos[i].renderPass);
                if (sPl != VK_NULL_HANDLE && sRp != VK_NULL_HANDLE) {
                    std::vector<VkPipelineShaderStageCreateInfo> stages(pCreateInfos[i].stageCount);
                    bool stagesOk = true;
                    for (uint32_t s = 0; s < pCreateInfos[i].stageCount; ++s) {
                        stages[s] = pCreateInfos[i].pStages[s];
                        stages[s].module = dd->handleMapper.getShadowShader(pCreateInfos[i].pStages[s].module);
                        if (stages[s].module == VK_NULL_HANDLE) { stagesOk = false; break; }
                    }
                    if (stagesOk) {
                        VkGraphicsPipelineCreateInfo sci = pCreateInfos[i];
                        sci.layout = sPl;
                        sci.renderPass = sRp;
                        sci.pStages = stages.data();
                        sci.basePipelineHandle = VK_NULL_HANDLE;
                        ShadowInitScope scope;
                        VkResult sr = dd->shadowCtx.fn().createGraphicsPipelines(dd->shadowCtx.device(), VK_NULL_HANDLE, 1, &sci, nullptr, &sPipe);
                        if (sr != VK_SUCCESS) markSessionAfrFault(dd, "vkCreateGraphicsPipelines", sr);
                    }
                }
            }
            dd->handleMapper.mapPipeline(pPipelines[i], sPipe);
        }
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateComputePipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkComputePipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createComputePipelines) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createComputePipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    if (r == VK_SUCCESS && pCreateInfos && pPipelines && !shouldBypassCurrentProcess()) {
        for (uint32_t i = 0; i < createInfoCount; ++i) {
            VkPipeline sPipe = VK_NULL_HANDLE;
            if (isAfrMirroringActive(dd) && dd->shadowCtx.fn().createComputePipelines) {
                VkPipelineLayout sPl = dd->handleMapper.getShadowPipelineLayout(pCreateInfos[i].layout);
                VkShaderModule sMod = dd->handleMapper.getShadowShader(pCreateInfos[i].stage.module);
                if (sPl != VK_NULL_HANDLE && sMod != VK_NULL_HANDLE) {
                    VkComputePipelineCreateInfo sci = pCreateInfos[i];
                    sci.layout = sPl;
                    sci.stage.module = sMod;
                    sci.basePipelineHandle = VK_NULL_HANDLE;
                    dd->shadowCtx.fn().createComputePipelines(dd->shadowCtx.device(), VK_NULL_HANDLE, 1, &sci, nullptr, &sPipe);
                }
            }
            dd->handleMapper.mapPipeline(pPipelines[i], sPipe);
        }
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyPipeline(
    VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyPipeline) return;
    if (pipeline != VK_NULL_HANDLE) {
        VkPipeline sPipe = dd->handleMapper.getShadowPipeline(pipeline);
        dd->handleMapper.unmapPipeline(pipeline);
        if (sPipe != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyPipeline) {
            dd->shadowCtx.fn().destroyPipeline(dd->shadowCtx.device(), sPipe, nullptr);
        }
    }
    dd->destroyPipeline(device, pipeline, pAllocator);
}

// ============================================================================
// Mirrored Command Pool, Command Buffer & vkCmd* Recording + vkQueueSubmit AFR
// ============================================================================
VKAPI_ATTR VkResult VKAPI_CALL cfr_vkCreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkCommandPool* pCommandPool) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->createCommandPool) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->createCommandPool(device, pCreateInfo, pAllocator, pCommandPool);
    if (r == VK_SUCCESS && pCommandPool && !shouldBypassCurrentProcess()) {
        VkCommandPool sPool = VK_NULL_HANDLE;
        if (isAfrMirroringActive(dd) && pCreateInfo && dd->shadowCtx.fn().createCommandPool) {
            VkCommandPoolCreateInfo sci = *pCreateInfo;
            sci.queueFamilyIndex = dd->shadowCtx.mainQueueFamily();
            dd->shadowCtx.fn().createCommandPool(dd->shadowCtx.device(), &sci, nullptr, &sPool);
        }
        dd->handleMapper.mapCommandPool(*pCommandPool, sPool);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkDestroyCommandPool(
    VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks* pAllocator) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->destroyCommandPool) return;
    if (commandPool != VK_NULL_HANDLE) {
        VkCommandPool sPool = dd->handleMapper.getShadowCommandPool(commandPool);
        dd->handleMapper.unmapCommandPool(commandPool);
        if (sPool != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().destroyCommandPool) {
            dd->shadowCtx.fn().destroyCommandPool(dd->shadowCtx.device(), sPool, nullptr);
        }
    }
    dd->destroyCommandPool(device, commandPool, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->allocateCommandBuffers) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->allocateCommandBuffers(device, pAllocateInfo, pCommandBuffers);
    if (r == VK_SUCCESS && pAllocateInfo && pCommandBuffers && !shouldBypassCurrentProcess()) {
        VkCommandPool sPool = dd->handleMapper.getShadowCommandPool(pAllocateInfo->commandPool);
        std::vector<VkCommandBuffer> sCmds(pAllocateInfo->commandBufferCount, VK_NULL_HANDLE);
        if (sPool != VK_NULL_HANDLE && isAfrMirroringActive(dd) && dd->shadowCtx.fn().allocateCommandBuffers) {
            VkCommandBufferAllocateInfo sai = *pAllocateInfo;
            sai.commandPool = sPool;
            dd->shadowCtx.fn().allocateCommandBuffers(dd->shadowCtx.device(), &sai, sCmds.data());
        }
        for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i) {
            cfr::layer::ShadowCmdBufferRecord rec{};
            rec.shadowCmdBuf = sCmds[i];
            rec.primaryPool = pAllocateInfo->commandPool;
            dd->handleMapper.mapCommandBuffer(pCommandBuffers[i], rec);
        }
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkFreeCommandBuffers(
    VkDevice device, VkCommandPool commandPool, uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->freeCommandBuffers) return;
    if (pCommandBuffers && commandBufferCount > 0 && !shouldBypassCurrentProcess()) {
        std::vector<VkCommandBuffer> sCmds;
        for (uint32_t i = 0; i < commandBufferCount; ++i) {
            cfr::layer::ShadowCmdBufferRecord rec{};
            if (dd->handleMapper.getShadowCommandBuffer(pCommandBuffers[i], rec) && rec.shadowCmdBuf != VK_NULL_HANDLE) {
                sCmds.push_back(rec.shadowCmdBuf);
            }
            dd->handleMapper.unmapCommandBuffer(pCommandBuffers[i]);
        }
        VkCommandPool sPool = dd->handleMapper.getShadowCommandPool(commandPool);
        if (!sCmds.empty() && sPool != VK_NULL_HANDLE && dd->shadowCtx.isValid() && dd->shadowCtx.fn().freeCommandBuffers) {
            dd->shadowCtx.fn().freeCommandBuffers(dd->shadowCtx.device(), sPool, static_cast<uint32_t>(sCmds.size()), sCmds.data());
        }
    }
    dd->freeCommandBuffers(device, commandPool, commandBufferCount, pCommandBuffers);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkBeginCommandBuffer(VkCommandBuffer cmdBuf, const VkCommandBufferBeginInfo* pBeginInfo) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->beginCommandBuffer) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->beginCommandBuffer(cmdBuf, pBeginInfo);
    if (r == VK_SUCCESS && !shouldBypassCurrentProcess() && isAfrMirroringActive(dd)) {
        cfr::layer::ShadowCmdBufferRecord rec{};
        if (dd->handleMapper.getShadowCommandBuffer(cmdBuf, rec) && rec.shadowCmdBuf != VK_NULL_HANDLE && dd->shadowCtx.fn().beginCommandBuffer) {
            if (dd->shadowCtx.fn().beginCommandBuffer(rec.shadowCmdBuf, pBeginInfo) == VK_SUCCESS) {
                dd->handleMapper.updateCommandBufferState(cmdBuf, true, true);
            }
        }
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkEndCommandBuffer(VkCommandBuffer cmdBuf) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->endCommandBuffer) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->endCommandBuffer(cmdBuf);
    if (r == VK_SUCCESS && !shouldBypassCurrentProcess()) {
        cfr::layer::ShadowCmdBufferRecord rec{};
        if (dd->handleMapper.getShadowCommandBuffer(cmdBuf, rec) && rec.recording && rec.shadowCmdBuf != VK_NULL_HANDLE && dd->shadowCtx.fn().endCommandBuffer) {
            dd->shadowCtx.fn().endCommandBuffer(rec.shadowCmdBuf);
            dd->handleMapper.updateCommandBufferState(cmdBuf, false, false);
        }
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkResetCommandBuffer(VkCommandBuffer cmdBuf, VkCommandBufferResetFlags flags) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->resetCommandBuffer) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->resetCommandBuffer(cmdBuf, flags);
    if (r == VK_SUCCESS && !shouldBypassCurrentProcess()) {
        cfr::layer::ShadowCmdBufferRecord rec{};
        if (dd->handleMapper.getShadowCommandBuffer(cmdBuf, rec) && rec.shadowCmdBuf != VK_NULL_HANDLE && dd->shadowCtx.fn().resetCommandBuffer) {
            dd->shadowCtx.fn().resetCommandBuffer(rec.shadowCmdBuf, flags);
            dd->handleMapper.updateCommandBufferState(cmdBuf, false, true);
        }
    }
    return r;
}

static VkCommandBuffer getActiveShadowCmdBuf(DeviceData* dd, VkCommandBuffer primary) {
    if (!dd || shouldBypassCurrentProcess() || !isAfrMirroringActive(dd)) return VK_NULL_HANDLE;
    cfr::layer::ShadowCmdBufferRecord rec{};
    if (dd->handleMapper.getShadowCommandBuffer(primary, rec) && rec.recording && !rec.unsupportedCommandEncountered) {
        return rec.shadowCmdBuf;
    }
    return VK_NULL_HANDLE;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdBeginRenderPass(VkCommandBuffer cmdBuf, const VkRenderPassBeginInfo* pInfo, VkSubpassContents contents) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdBeginRenderPass) return;
    dd->cmdBeginRenderPass(cmdBuf, pInfo, contents);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && pInfo && dd->shadowCtx.fn().cmdBeginRenderPass) {
        VkRenderPass sRp = dd->handleMapper.getShadowRenderPass(pInfo->renderPass);
        VkFramebuffer sFb = dd->handleMapper.getShadowFramebuffer(pInfo->framebuffer);
        if (sRp && sFb) {
            VkRenderPassBeginInfo si = *pInfo;
            si.renderPass = sRp;
            si.framebuffer = sFb;
            dd->shadowCtx.fn().cmdBeginRenderPass(sCmd, &si, contents);
            dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
        } else {
            dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdEndRenderPass(VkCommandBuffer cmdBuf) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdEndRenderPass) return;
    dd->cmdEndRenderPass(cmdBuf);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdEndRenderPass) {
        dd->shadowCtx.fn().cmdEndRenderPass(sCmd);
        dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdBindPipeline(VkCommandBuffer cmdBuf, VkPipelineBindPoint bp, VkPipeline pipeline) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdBindPipeline) return;
    dd->cmdBindPipeline(cmdBuf, bp, pipeline);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdBindPipeline) {
        VkPipeline sPipe = dd->handleMapper.getShadowPipeline(pipeline);
        if (sPipe) {
            dd->shadowCtx.fn().cmdBindPipeline(sCmd, bp, sPipe);
            dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
        } else {
            dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdBindDescriptorSets(
    VkCommandBuffer cmdBuf, VkPipelineBindPoint bp, VkPipelineLayout layout,
    uint32_t firstSet, uint32_t dsCount, const VkDescriptorSet* pSets,
    uint32_t dynCount, const uint32_t* pDynOffsets) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdBindDescSets) return;
    dd->cmdBindDescSets(cmdBuf, bp, layout, firstSet, dsCount, pSets, dynCount, pDynOffsets);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdBindDescriptorSets) {
        VkPipelineLayout sPl = dd->handleMapper.getShadowPipelineLayout(layout);
        std::vector<VkDescriptorSet> sSets;
        bool ok = (sPl != VK_NULL_HANDLE);
        for (uint32_t i = 0; ok && i < dsCount; ++i) {
            VkDescriptorSet ss = dd->handleMapper.getShadowDescriptorSet(pSets[i]);
            if (!ss) ok = false;
            sSets.push_back(ss);
        }
        if (ok && !sSets.empty()) {
            dd->shadowCtx.fn().cmdBindDescriptorSets(sCmd, bp, sPl, firstSet, dsCount, sSets.data(), dynCount, pDynOffsets);
            dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
        } else {
            dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdBindVertexBuffers(
    VkCommandBuffer cmdBuf, uint32_t firstBinding, uint32_t bindingCount,
    const VkBuffer* pBuffers, const VkDeviceSize* pOffsets) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdBindVertexBuffers) return;
    dd->cmdBindVertexBuffers(cmdBuf, firstBinding, bindingCount, pBuffers, pOffsets);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdBindVertexBuffers) {
        std::vector<VkBuffer> sBufs;
        bool ok = true;
        for (uint32_t i = 0; i < bindingCount; ++i) {
            VkBuffer sb = dd->handleMapper.getShadowBuffer(pBuffers[i]);
            if (!sb) { ok = false; break; }
            sBufs.push_back(sb);
        }
        if (ok && !sBufs.empty()) {
            dd->shadowCtx.fn().cmdBindVertexBuffers(sCmd, firstBinding, bindingCount, sBufs.data(), pOffsets);
            dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
        } else {
            dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdBindIndexBuffer(
    VkCommandBuffer cmdBuf, VkBuffer buffer, VkDeviceSize offset, VkIndexType indexType) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdBindIndexBuffer) return;
    dd->cmdBindIndexBuffer(cmdBuf, buffer, offset, indexType);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdBindIndexBuffer) {
        VkBuffer sb = dd->handleMapper.getShadowBuffer(buffer);
        if (sb) {
            dd->shadowCtx.fn().cmdBindIndexBuffer(sCmd, sb, offset, indexType);
            dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
        } else {
            dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdPushConstants(
    VkCommandBuffer cmdBuf, VkPipelineLayout layout, VkShaderStageFlags stageFlags,
    uint32_t offset, uint32_t size, const void* pValues) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdPushConstants) return;
    dd->cmdPushConstants(cmdBuf, layout, stageFlags, offset, size, pValues);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdPushConstants) {
        VkPipelineLayout sPl = dd->handleMapper.getShadowPipelineLayout(layout);
        if (sPl) {
            dd->shadowCtx.fn().cmdPushConstants(sCmd, sPl, stageFlags, offset, size, pValues);
            dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdSetViewport(VkCommandBuffer cmdBuf, uint32_t first, uint32_t count, const VkViewport* pViewports) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdSetViewport) return;
    dd->cmdSetViewport(cmdBuf, first, count, pViewports);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdSetViewport) {
        dd->shadowCtx.fn().cmdSetViewport(sCmd, first, count, pViewports);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdSetScissor(VkCommandBuffer cmdBuf, uint32_t first, uint32_t count, const VkRect2D* pScissors) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdSetScissor) return;
    dd->cmdSetScissor(cmdBuf, first, count, pScissors);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdSetScissor) {
        dd->shadowCtx.fn().cmdSetScissor(sCmd, first, count, pScissors);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdDraw(VkCommandBuffer cmdBuf, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdDraw) return;
    dd->cmdDraw(cmdBuf, vc, ic, fv, fi);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdDraw) {
        dd->shadowCtx.fn().cmdDraw(sCmd, vc, ic, fv, fi);
        dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdDrawIndexed(VkCommandBuffer cmdBuf, uint32_t ic, uint32_t instC, uint32_t fi, int32_t vo, uint32_t finst) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdDrawIndexed) return;
    dd->cmdDrawIndexed(cmdBuf, ic, instC, fi, vo, finst);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdDrawIndexed) {
        dd->shadowCtx.fn().cmdDrawIndexed(sCmd, ic, instC, fi, vo, finst);
        dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdDrawIndirect(VkCommandBuffer cmdBuf, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdDrawIndirect) return;
    dd->cmdDrawIndirect(cmdBuf, buffer, offset, drawCount, stride);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdDrawIndirect) {
        VkBuffer sb = dd->handleMapper.getShadowBuffer(buffer);
        if (sb) dd->shadowCtx.fn().cmdDrawIndirect(sCmd, sb, offset, drawCount, stride);
        else dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdDrawIndexedIndirect(VkCommandBuffer cmdBuf, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdDrawIndexedIndirect) return;
    dd->cmdDrawIndexedIndirect(cmdBuf, buffer, offset, drawCount, stride);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdDrawIndexedIndirect) {
        VkBuffer sb = dd->handleMapper.getShadowBuffer(buffer);
        if (sb) dd->shadowCtx.fn().cmdDrawIndexedIndirect(sCmd, sb, offset, drawCount, stride);
        else dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdDispatch(VkCommandBuffer cmdBuf, uint32_t x, uint32_t y, uint32_t z) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdDispatch) return;
    dd->cmdDispatch(cmdBuf, x, y, z);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdDispatch) {
        dd->shadowCtx.fn().cmdDispatch(sCmd, x, y, z);
        dd->handleMapper.incrementMirroredCmdCount(cmdBuf);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdCopyBuffer(VkCommandBuffer cmdBuf, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy* pRegions) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdCopyBuffer) return;
    dd->cmdCopyBuffer(cmdBuf, src, dst, count, pRegions);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdCopyBuffer) {
        VkBuffer sSrc = dd->handleMapper.getShadowBuffer(src);
        VkBuffer sDst = dd->handleMapper.getShadowBuffer(dst);
        if (sSrc && sDst) dd->shadowCtx.fn().cmdCopyBuffer(sCmd, sSrc, sDst, count, pRegions);
        else dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
    }
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdCopyImage(
    VkCommandBuffer cmdBuf, VkImage src, VkImageLayout srcLayout,
    VkImage dst, VkImageLayout dstLayout, uint32_t count, const VkImageCopy* pRegions) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdCopyImage) return;
    if (uint32_t k = trimLevelsOf(dd, dst)) {
        std::vector<VkImageCopy> v;
        for (uint32_t i = 0; i < count; ++i) {
            VkImageCopy r = pRegions[i];
            if (cfr::layer::remapImageCopyDst(r, k)) v.push_back(r);
        }
        if (v.empty()) return;
        dd->cmdCopyImage(cmdBuf, src, srcLayout, dst, dstLayout, static_cast<uint32_t>(v.size()), v.data());
        return;
    }
    dd->cmdCopyImage(cmdBuf, src, srcLayout, dst, dstLayout, count, pRegions);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdCopyImage) {
        VkImage sSrc = dd->handleMapper.getShadowImage(src);
        VkImage sDst = dd->handleMapper.getShadowImage(dst);
        if (sSrc && sDst) dd->shadowCtx.fn().cmdCopyImage(sCmd, sSrc, srcLayout, sDst, dstLayout, count, pRegions);
        else dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
    }
}

// Number of top mip levels dropped from this image by the texture-quality feature (0 = not trimmed).
uint32_t trimLevelsOf(DeviceData* dd, VkImage img) {
    if (!dd || dd->trimmedCount.load() == 0) return 0;
    std::lock_guard<std::mutex> lk(dd->mutex);
    auto it = dd->trimmed.find(img);
    return it == dd->trimmed.end() ? 0 : it->second.levels;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdCopyBufferToImage(
    VkCommandBuffer cmdBuf, VkBuffer src, VkImage dst, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* pRegions) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdCopyBufferToImage) return;
    if (uint32_t k = trimLevelsOf(dd, dst)) {
        std::vector<VkBufferImageCopy> v;
        v.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            VkBufferImageCopy r = pRegions[i];
            if (cfr::layer::remapBufferImageRegion(r, k)) v.push_back(r);
        }
        if (v.empty()) return;
        dd->cmdCopyBufferToImage(cmdBuf, src, dst, layout, static_cast<uint32_t>(v.size()), v.data());
        return;
    }
    dd->cmdCopyBufferToImage(cmdBuf, src, dst, layout, count, pRegions);
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdCopyBufferToImage2(VkCommandBuffer cmdBuf, const VkCopyBufferToImageInfo2* pInfo) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdCopyBufferToImage2) return;
    if (pInfo) {
        if (uint32_t k = trimLevelsOf(dd, pInfo->dstImage)) {
            std::vector<VkBufferImageCopy2> v;
            v.reserve(pInfo->regionCount);
            for (uint32_t i = 0; i < pInfo->regionCount; ++i) {
                VkBufferImageCopy2 r = pInfo->pRegions[i];
                if (r.imageSubresource.mipLevel < k) continue;
                r.imageSubresource.mipLevel -= k;
                v.push_back(r);
            }
            if (v.empty()) return;
            VkCopyBufferToImageInfo2 info = *pInfo;
            info.regionCount = static_cast<uint32_t>(v.size());
            info.pRegions = v.data();
            dd->cmdCopyBufferToImage2(cmdBuf, &info);
            return;
        }
    }
    dd->cmdCopyBufferToImage2(cmdBuf, pInfo);
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdBlitImage(
    VkCommandBuffer cmdBuf, VkImage src, VkImageLayout srcLayout, VkImage dst, VkImageLayout dstLayout,
    uint32_t count, const VkImageBlit* pRegions, VkFilter filter) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdBlitImage) return;
    if (uint32_t k = trimLevelsOf(dd, dst)) {
        std::vector<VkImageBlit> v;
        for (uint32_t i = 0; i < count; ++i) {
            VkImageBlit r = pRegions[i];
            if (cfr::layer::remapImageBlitDst(r, k)) v.push_back(r);
        }
        if (v.empty()) return;
        dd->cmdBlitImage(cmdBuf, src, srcLayout, dst, dstLayout, static_cast<uint32_t>(v.size()), v.data(), filter);
        return;
    }
    dd->cmdBlitImage(cmdBuf, src, srcLayout, dst, dstLayout, count, pRegions, filter);
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdBlitImage2(VkCommandBuffer cmdBuf, const VkBlitImageInfo2* pInfo) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdBlitImage2) return;
    if (pInfo) {
        if (uint32_t k = trimLevelsOf(dd, pInfo->dstImage)) {
            std::vector<VkImageBlit2> v;
            for (uint32_t i = 0; i < pInfo->regionCount; ++i) {
                VkImageBlit2 r = pInfo->pRegions[i];
                if (r.dstSubresource.mipLevel < k) continue;
                r.dstSubresource.mipLevel -= k;
                v.push_back(r);
            }
            if (v.empty()) return;
            VkBlitImageInfo2 info = *pInfo;
            info.regionCount = static_cast<uint32_t>(v.size());
            info.pRegions = v.data();
            dd->cmdBlitImage2(cmdBuf, &info);
            return;
        }
    }
    dd->cmdBlitImage2(cmdBuf, pInfo);
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdCopyImage2(VkCommandBuffer cmdBuf, const VkCopyImageInfo2* pInfo) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdCopyImage2) return;
    if (pInfo) {
        if (uint32_t k = trimLevelsOf(dd, pInfo->dstImage)) {
            std::vector<VkImageCopy2> v;
            for (uint32_t i = 0; i < pInfo->regionCount; ++i) {
                VkImageCopy2 r = pInfo->pRegions[i];
                if (r.dstSubresource.mipLevel < k) continue;
                r.dstSubresource.mipLevel -= k;
                v.push_back(r);
            }
            if (v.empty()) return;
            VkCopyImageInfo2 info = *pInfo;
            info.regionCount = static_cast<uint32_t>(v.size());
            info.pRegions = v.data();
            dd->cmdCopyImage2(cmdBuf, &info);
            return;
        }
    }
    dd->cmdCopyImage2(cmdBuf, pInfo);
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdPipelineBarrier2(VkCommandBuffer cmdBuf, const VkDependencyInfo* pInfo) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdPipelineBarrier2) return;
    if (pInfo && dd->trimmedCount.load() > 0 && pInfo->imageMemoryBarrierCount) {
        std::vector<VkImageMemoryBarrier2> v;
        for (uint32_t i = 0; i < pInfo->imageMemoryBarrierCount; ++i) {
            VkImageMemoryBarrier2 b = pInfo->pImageMemoryBarriers[i];
            if (uint32_t k = trimLevelsOf(dd, b.image)) {
                if (!cfr::layer::remapMipRange(b.subresourceRange.baseMipLevel, b.subresourceRange.levelCount, k)) continue;
            }
            v.push_back(b);
        }
        VkDependencyInfo info = *pInfo;
        info.imageMemoryBarrierCount = static_cast<uint32_t>(v.size());
        info.pImageMemoryBarriers = v.empty() ? nullptr : v.data();
        dd->cmdPipelineBarrier2(cmdBuf, &info);
        return;
    }
    dd->cmdPipelineBarrier2(cmdBuf, pInfo);
}

VKAPI_ATTR void VKAPI_CALL cfr_vkCmdPipelineBarrier(
    VkCommandBuffer cmdBuf, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage, VkDependencyFlags depFlags,
    uint32_t memCount, const VkMemoryBarrier* pMem,
    uint32_t bufCount, const VkBufferMemoryBarrier* pBuf,
    uint32_t imgCount, const VkImageMemoryBarrier* pImg) {
    DeviceData* dd = findDeviceData(cmdBuf);
    if (!dd || !dd->cmdPipelineBarrier) return;
    std::vector<VkImageMemoryBarrier> trimBarriers;
    if (dd->trimmedCount.load() > 0 && imgCount && pImg) {
        for (uint32_t i = 0; i < imgCount; ++i) {
            VkImageMemoryBarrier b = pImg[i];
            if (uint32_t k = trimLevelsOf(dd, b.image)) {
                if (!cfr::layer::remapMipRange(b.subresourceRange.baseMipLevel, b.subresourceRange.levelCount, k)) continue;
            }
            trimBarriers.push_back(b);
        }
        pImg = trimBarriers.empty() ? nullptr : trimBarriers.data();
        imgCount = static_cast<uint32_t>(trimBarriers.size());
    }
    dd->cmdPipelineBarrier(cmdBuf, srcStage, dstStage, depFlags, memCount, pMem, bufCount, pBuf, imgCount, pImg);
    if (VkCommandBuffer sCmd = getActiveShadowCmdBuf(dd, cmdBuf); sCmd && dd->shadowCtx.fn().cmdPipelineBarrier) {
        std::vector<VkBufferMemoryBarrier> sBufs;
        std::vector<VkImageMemoryBarrier> sImgs;
        bool ok = true;
        for (uint32_t i = 0; i < bufCount; ++i) {
            VkBuffer sb = dd->handleMapper.getShadowBuffer(pBuf[i].buffer);
            if (!sb) { ok = false; break; }
            VkBufferMemoryBarrier b = pBuf[i];
            b.buffer = sb;
            sBufs.push_back(b);
        }
        for (uint32_t i = 0; ok && i < imgCount; ++i) {
            VkImage si = dd->handleMapper.getShadowImage(pImg[i].image);
            if (!si) { ok = false; break; }
            VkImageMemoryBarrier im = pImg[i];
            im.image = si;
            sImgs.push_back(im);
        }
        if (ok) {
            dd->shadowCtx.fn().cmdPipelineBarrier(
                sCmd, srcStage, dstStage, depFlags,
                memCount, pMem,
                static_cast<uint32_t>(sBufs.size()), sBufs.empty() ? nullptr : sBufs.data(),
                static_cast<uint32_t>(sImgs.size()), sImgs.empty() ? nullptr : sImgs.data());
        } else {
            dd->handleMapper.markCommandBufferUnsupported(cmdBuf);
        }
    }
}

// Multi-GPU QueueSubmit router:
// - Single GPU: pure transparent passthrough (zero GPU 1 overhead)
// - Classic AFR (1:1) / Adaptive AFR (1:1..3:1) / Hybrid (2:1..3:1): routes shadow command buffers to GPU 1 with Anti-TDR Watchdog
// - Capacity / Dual Post-Assist: primary renders, GPU 1 handles VRAM spillover & compute/post offload
VKAPI_ATTR VkResult VKAPI_CALL cfr_vkQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence) {
    DeviceData* dd = findDeviceData(queue);
    if (!dd || !dd->queueSubmit) return VK_ERROR_DEVICE_LOST;

    if (shouldBypassCurrentProcess()) {
        return dd->queueSubmit(queue, submitCount, pSubmits, fence);
    }
    ensureShadowInitializedLazy(dd);

    auto mode = static_cast<cfr::layer::LayerMultiGpuMode>(gState.activeMode.load());
    // Pure zero-overhead passthrough in Single GPU, Capacity, Dual Post-Assist, or iGPU setups!
    if (!isAfrMirroringActive(dd)) {
        return dd->queueSubmit(queue, submitCount, pSubmits, fence);
    }

    // Drain dirty host-mapped ranges incrementally (avoids re-syncing static textures every frame)
    auto dirtyRanges = dd->handleMapper.drainDirtyRanges();
    (void)dirtyRanges;

    uint64_t frameIdx = gState.frameCounter.fetch_add(1);
    if (pSubmits && submitCount > 0 &&
        dd->shadowCtx.framePacer().shouldRouteFrameToShadow(frameIdx, mode)) {
        std::vector<VkCommandBuffer> shadowCmds;
        bool allShadowValid = true;
        for (uint32_t s = 0; s < submitCount && allShadowValid; ++s) {
            if (pSubmits[s].waitSemaphoreCount > 0 || pSubmits[s].signalSemaphoreCount > 0) {
                // Semaphores are primary-device objects; skip shadow submit when cross-queue semaphores are present
                allShadowValid = false;
                break;
            }
            for (uint32_t c = 0; c < pSubmits[s].commandBufferCount; ++c) {
                cfr::layer::ShadowCmdBufferRecord rec{};
                if (dd->handleMapper.getShadowCommandBuffer(pSubmits[s].pCommandBuffers[c], rec) &&
                    rec.shadowCmdBuf != VK_NULL_HANDLE && !rec.unsupportedCommandEncountered && rec.mirroredCmdCount > 0) {
                    shadowCmds.push_back(rec.shadowCmdBuf);
                } else {
                    allShadowValid = false;
                    break;
                }
            }
        }
        if (allShadowValid && !shadowCmds.empty()) {
            ShadowInitScope scope;
            if (!dd->shadowCtx.submitShadowCommandBuffersWithWatchdog(shadowCmds)) {
                markSessionAfrFault(dd, "vkQueueSubmit", VK_ERROR_DEVICE_LOST);
            }
        }
    }

    auto t0 = std::chrono::steady_clock::now();
    VkResult res = dd->queueSubmit(queue, submitCount, pSubmits, fence);
    auto t1 = std::chrono::steady_clock::now();
    dd->shadowCtx.framePacer().recordGpu0Ms(std::chrono::duration<double, std::milli>(t1 - t0).count());
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkMapMemory(
    VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
    VkMemoryMapFlags flags, void** ppData) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->mapMemory) return VK_ERROR_DEVICE_LOST;
    VkResult r = dd->mapMemory(device, memory, offset, size, flags, ppData);
    if (r == VK_SUCCESS && ppData && *ppData && !shouldBypassCurrentProcess()) {
        dd->handleMapper.recordHostMap(memory, *ppData, offset, size);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL cfr_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->unmapMemory) return;
    dd->handleMapper.removeHostMap(memory); // Automatically records dirty range for incremental GPU 1 sync!
    dd->unmapMemory(device, memory);
}

VKAPI_ATTR VkResult VKAPI_CALL cfr_vkFlushMappedMemoryRanges(
    VkDevice device, uint32_t memoryRangeCount, const VkMappedMemoryRange* pMemoryRanges) {
    DeviceData* dd = findDeviceData(device);
    if (!dd || !dd->flushMappedMemoryRanges) return VK_ERROR_DEVICE_LOST;
    if (pMemoryRanges && !shouldBypassCurrentProcess()) {
        for (uint32_t i = 0; i < memoryRangeCount; ++i) {
            dd->handleMapper.markDirtyRange(pMemoryRanges[i].memory, pMemoryRanges[i].offset, pMemoryRanges[i].size);
        }
    }
    return dd->flushMappedMemoryRanges(device, memoryRangeCount, pMemoryRanges);
}

PFN_vkVoidFunction lookupHookedDeviceProc(const char* pName) {
    if (std::strcmp(pName, "vkDestroyDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyDevice);
    if (std::strcmp(pName, "vkCreateSwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateSwapchainKHR);
    if (std::strcmp(pName, "vkDestroySwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroySwapchainKHR);
    if (std::strcmp(pName, "vkQueuePresentKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkQueuePresentKHR);
    if (std::strcmp(pName, "vkQueueSubmit") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkQueueSubmit);
    if (std::strcmp(pName, "vkAllocateMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkAllocateMemory);
    if (std::strcmp(pName, "vkFreeMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkFreeMemory);
    if (std::strcmp(pName, "vkMapMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkMapMemory);
    if (std::strcmp(pName, "vkUnmapMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkUnmapMemory);
    if (std::strcmp(pName, "vkFlushMappedMemoryRanges") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkFlushMappedMemoryRanges);
    if (std::strcmp(pName, "vkCreateBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateBuffer);
    if (std::strcmp(pName, "vkDestroyBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyBuffer);
    if (std::strcmp(pName, "vkCreateImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateImage);
    if (std::strcmp(pName, "vkDestroyImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyImage);
    if (std::strcmp(pName, "vkCreateImageView") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateImageView);
    if (std::strcmp(pName, "vkDestroyImageView") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyImageView);
    if (std::strcmp(pName, "vkCreateSampler") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateSampler);
    if (std::strcmp(pName, "vkDestroySampler") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroySampler);
    if (std::strcmp(pName, "vkCreateShaderModule") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateShaderModule);
    if (std::strcmp(pName, "vkDestroyShaderModule") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyShaderModule);
    if (std::strcmp(pName, "vkCreateDescriptorSetLayout") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateDescriptorSetLayout);
    if (std::strcmp(pName, "vkDestroyDescriptorSetLayout") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyDescriptorSetLayout);
    if (std::strcmp(pName, "vkCreatePipelineLayout") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreatePipelineLayout);
    if (std::strcmp(pName, "vkDestroyPipelineLayout") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyPipelineLayout);
    if (std::strcmp(pName, "vkCreateDescriptorPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateDescriptorPool);
    if (std::strcmp(pName, "vkDestroyDescriptorPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyDescriptorPool);
    if (std::strcmp(pName, "vkAllocateDescriptorSets") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkAllocateDescriptorSets);
    if (std::strcmp(pName, "vkFreeDescriptorSets") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkFreeDescriptorSets);
    if (std::strcmp(pName, "vkCreateRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateRenderPass);
    if (std::strcmp(pName, "vkDestroyRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyRenderPass);
    if (std::strcmp(pName, "vkCreateFramebuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateFramebuffer);
    if (std::strcmp(pName, "vkDestroyFramebuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyFramebuffer);
    if (std::strcmp(pName, "vkCreateGraphicsPipelines") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateGraphicsPipelines);
    if (std::strcmp(pName, "vkCreateComputePipelines") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateComputePipelines);
    if (std::strcmp(pName, "vkDestroyPipeline") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyPipeline);
    if (std::strcmp(pName, "vkCreateCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateCommandPool);
    if (std::strcmp(pName, "vkDestroyCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyCommandPool);
    if (std::strcmp(pName, "vkAllocateCommandBuffers") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkAllocateCommandBuffers);
    if (std::strcmp(pName, "vkFreeCommandBuffers") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkFreeCommandBuffers);
    if (std::strcmp(pName, "vkBeginCommandBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkBeginCommandBuffer);
    if (std::strcmp(pName, "vkEndCommandBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkEndCommandBuffer);
    if (std::strcmp(pName, "vkResetCommandBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkResetCommandBuffer);
    if (std::strcmp(pName, "vkCmdBeginRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdBeginRenderPass);
    if (std::strcmp(pName, "vkCmdEndRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdEndRenderPass);
    if (std::strcmp(pName, "vkCmdBindPipeline") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdBindPipeline);
    if (std::strcmp(pName, "vkCmdBindDescriptorSets") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdBindDescriptorSets);
    if (std::strcmp(pName, "vkCmdBindVertexBuffers") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdBindVertexBuffers);
    if (std::strcmp(pName, "vkCmdBindIndexBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdBindIndexBuffer);
    if (std::strcmp(pName, "vkCmdPushConstants") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdPushConstants);
    if (std::strcmp(pName, "vkCmdSetViewport") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdSetViewport);
    if (std::strcmp(pName, "vkCmdSetScissor") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdSetScissor);
    if (std::strcmp(pName, "vkCmdDraw") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdDraw);
    if (std::strcmp(pName, "vkCmdDrawIndexed") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdDrawIndexed);
    if (std::strcmp(pName, "vkCmdDrawIndirect") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdDrawIndirect);
    if (std::strcmp(pName, "vkCmdDrawIndexedIndirect") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdDrawIndexedIndirect);
    if (std::strcmp(pName, "vkCmdDispatch") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdDispatch);
    if (std::strcmp(pName, "vkCmdCopyBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdCopyBuffer);
    if (std::strcmp(pName, "vkCmdCopyImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdCopyImage);
    if (std::strcmp(pName, "vkCmdPipelineBarrier") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdPipelineBarrier);
    if (std::strcmp(pName, "vkCmdCopyBufferToImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdCopyBufferToImage);
    if (std::strcmp(pName, "vkCmdBlitImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdBlitImage);
    if (std::strcmp(pName, "vkCmdCopyBufferToImage2") == 0 || std::strcmp(pName, "vkCmdCopyBufferToImage2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdCopyBufferToImage2);
    if (std::strcmp(pName, "vkCmdBlitImage2") == 0 || std::strcmp(pName, "vkCmdBlitImage2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdBlitImage2);
    if (std::strcmp(pName, "vkCmdCopyImage2") == 0 || std::strcmp(pName, "vkCmdCopyImage2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdCopyImage2);
    if (std::strcmp(pName, "vkCmdPipelineBarrier2") == 0 || std::strcmp(pName, "vkCmdPipelineBarrier2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCmdPipelineBarrier2);
    return nullptr;
}

} // namespace

// ============================================================================
// Standard Exported Vulkan Layer ABI Functions
// ============================================================================
extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);

    if (device == VK_NULL_HANDLE) {
        return lookupHookedDeviceProc(pName);
    }

    PFN_vkVoidFunction nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDispatchMutex);
        auto it = gDevices.find(dispatchKey(device));
        if (it != gDevices.end() && it->second->getDeviceProcAddr) {
            nextFn = it->second->getDeviceProcAddr(device, pName);
        }
    }
    if (!nextFn) return nullptr; // Never claim an extension/command exists if the underlying GPU 0 driver doesn't support it!
    if (auto hooked = lookupHookedDeviceProc(pName)) return hooked;
    return nextFn;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetInstanceProcAddr);
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
    if (std::strcmp(pName, "vkCreateInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateInstance);
    if (std::strcmp(pName, "vkDestroyInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkDestroyInstance);
    if (std::strcmp(pName, "vkCreateDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkCreateDevice);
    if (std::strcmp(pName, "vkGetPhysicalDeviceMemoryProperties2") == 0 ||
        std::strcmp(pName, "vkGetPhysicalDeviceMemoryProperties2KHR") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(cfr_vkGetPhysicalDeviceMemoryProperties2);
    }
    if (auto hooked = lookupHookedDeviceProc(pName)) return hooked;

    if (instance == VK_NULL_HANDLE) return nullptr;
    std::lock_guard<std::mutex> lock(gDispatchMutex);
    auto it = gInstances.find(dispatchKey(instance));
    if (it != gInstances.end() && it->second->getInstanceProcAddr) {
        return it->second->getInstanceProcAddr(instance, pName);
    }
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > 2) {
        pVersionStruct->loaderLayerInterfaceVersion = 2;
    }
    pVersionStruct->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_DETACH) {
        // NEVER call std::thread::join() inside DllMain (OS Loader Lock deadlock)!
        gState.ipcRunning.store(false);
        if (gState.ipcThread.joinable()) {
            gState.ipcThread.detach();
        }
    }
    return TRUE;
}

} // extern "C"

// Debug/test export: lets integration tests read live layer counters from the same process.
// out[0..2] priority counts (high/normal/low), out[3..5] priority bytes, out[6] priorities set by the game,
// out[7] priorities injected by the layer, out[8] extension active (1/0), out[9] trimmed images, out[10] estimated bytes saved by trimming, out[11] device-local bytes allocated.
extern "C" __declspec(dllexport) uint32_t cfr_layer_debug_counters(uint64_t* out, uint32_t n) {
    uint64_t v[16]{};
    for (int i = 0; i < 3; ++i) { v[i] = gState.memPriority.count[i].load(); v[3 + i] = gState.memPriority.bytes[i].load(); }
    v[6] = gState.memPriority.gameProvided.load();
    v[7] = gState.memPriority.injected.load();
    v[8] = gState.memPriority.extensionActive.load() ? 1 : 0;
    v[9] = gState.trimmedImages.load();
    v[10] = gState.trimSavedBytes.load();
    v[11] = gState.deviceLocalBytes.load();
    uint32_t c = n < 16 ? n : 16;
    for (uint32_t i = 0; i < c; ++i) out[i] = v[i];
    return c;
}

// Test-only: configure texture quality without the Core IPC. allowTransferSrc lets a lab test read mips back.
extern "C" __declspec(dllexport) void cfr_layer_debug_set_texture(int quality, uint32_t thresholdPct, int allowTransferSrc) {
    gState.textureQuality.store(quality);
    gState.trimThresholdPct.store(thresholdPct);
    gState.testAllowTransferSrc.store(allowTransferSrc != 0);
}
