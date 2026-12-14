#include "cfr/monitor/GameFpsMonitor.h"
#include "cfr/common/Logger.h"

#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <psapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <numeric>
#include <vector>

namespace cfr {

std::atomic<GameFpsMonitor*> GameFpsMonitor::sActiveInstance_{nullptr};

namespace {

constexpr wchar_t kEtwSessionName[] = L"CrossFireRebornDxgiPresentSession";

// Microsoft-Windows-DXGI: {CA11C036-0102-4A2D-A6AD-F03CFED5D3C9}
constexpr GUID kDxgiProviderGuid = {
    0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}
};

// Microsoft-Windows-D3D9: {783ACA0A-790E-4D7F-8451-AA850511C6B9}
constexpr GUID kD3d9ProviderGuid = {
    0x783ACA0A, 0x790E, 0x4D7F, {0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9}
};

// Microsoft-Windows-Dwm-Core: {9E9BBA3C-2E38-40CB-99F4-9E828142E558}
constexpr GUID kDwmCoreProviderGuid = {
    0x9E9BBA3C, 0x2E38, 0x40CB, {0x99, 0xF4, 0x9E, 0x82, 0x81, 0x42, 0xE5, 0x58}
};

bool guidEquals(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string providerToName(EtwFpsProvider p) {
    switch (p) {
        case EtwFpsProvider::Dxgi: return "DXGI";
        case EtwFpsProvider::D3d9: return "D3D9";
        case EtwFpsProvider::DwmFallback: return "DWM";
        default: return "None";
    }
}

struct TracePropsBuffer {
    EVENT_TRACE_PROPERTIES props;
    wchar_t sessionName[128];
};

void initTraceProperties(TracePropsBuffer& buf) {
    std::memset(&buf, 0, sizeof(buf));
    buf.props.Wnode.BufferSize = sizeof(TracePropsBuffer);
    buf.props.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    buf.props.Wnode.ClientContext = 1; // QPC high-resolution clock
    buf.props.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    buf.props.BufferSize = 64;
    buf.props.MinimumBuffers = 4;
    buf.props.MaximumBuffers = 16;
    buf.props.FlushTimer = 1;
    buf.props.LoggerNameOffset = offsetof(TracePropsBuffer, sessionName);
    wcsncpy_s(buf.sessionName, kEtwSessionName, _TRUNCATE);
}

} // namespace

GameFpsMonitor::~GameFpsMonitor() {
    stop();
}

std::string GameFpsMonitor::classifyGraphicsApi(const std::vector<std::string>& loadedModules) {
    bool hasDx12 = false, hasVulkan = false, hasDx11 = false, hasDx9 = false, hasGl = false, hasDxgi = false;
    for (const auto& mod : loadedModules) {
        std::string m = toLowerAscii(mod);
        if (m.find("d3d12") != std::string::npos) hasDx12 = true;
        else if (m.find("vulkan-1") != std::string::npos) hasVulkan = true;
        else if (m.find("d3d11") != std::string::npos) hasDx11 = true;
        else if (m.find("d3d9") != std::string::npos) hasDx9 = true;
        else if (m.find("opengl32") != std::string::npos) hasGl = true;
        else if (m.find("dxgi") != std::string::npos) hasDxgi = true;
    }
    if (hasDx12) return "DX12";
    if (hasVulkan) return "Vulkan";
    if (hasDx11) return "DX11";
    if (hasDx9) return "DX9";
    if (hasGl) return "OpenGL";
    if (hasDxgi) return "DX11/12";
    return "Unknown";
}

bool GameFpsMonitor::isLikelyGameProcess(
    const std::string& exeName,
    const std::string& exePath,
    const std::vector<std::string>& loadedModules,
    bool isFullscreenOrBorderless,
    double gpuUsagePercent) {
    const std::string name = toLowerAscii(exeName);
    if (name.empty()) return false;

    static const char* kBlacklist[] = {
        "explorer.exe", "dwm.exe", "svchost.exe", "csrss.exe", "wininit.exe", "services.exe",
        "chrome.exe", "msedge.exe", "firefox.exe", "opera.exe", "browser.exe", "brave.exe",
        "discord.exe", "telegram.exe", "steamwebhelper.exe", "steam.exe", "epicgameslauncher.exe",
        "obs64.exe", "obs32.exe", "crossfirecontrolcenter.exe", "crossfirecore.exe",
        "devenv.exe", "code.exe", "windowsterminal.exe", "wt.exe", "powershell.exe", "pwsh.exe",
        "cmd.exe", "conhost.exe", "taskmgr.exe", "searchhost.exe", "shellexperiencehost.exe",
        "startmenuexperiencehost.exe", "applicationframehost.exe", "nvidia overlay.exe"
    };
    for (const char* b : kBlacklist) {
        if (name == b) return false;
    }

    // Must load at least one 3D graphics API DLL
    const std::string api = classifyGraphicsApi(loadedModules);
    if (api == "Unknown") return false;

    // Combine with strong game signals: fullscreen/borderless OR game library path OR GPU usage > 5%
    if (isFullscreenOrBorderless || gpuUsagePercent > 5.0) {
        return true;
    }

    const std::string path = toLowerAscii(exePath);
    static const char* kGamePaths[] = {
        "steamapps", "epic games", "gog galaxy", "xboxgames", "ubisoft", "origin games",
        "ea games", "battle.net", "riot games", "\\games\\", "/games/"
    };
    for (const char* gp : kGamePaths) {
        if (path.find(gp) != std::string::npos) return true;
    }

    return false;
}

std::string GameFpsMonitor::detectProcessGraphicsApi(uint32_t pid) {
    if (pid == 0) return "Unknown";
    HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!hProc) return "Unknown";

    HMODULE mods[512]{};
    DWORD cbNeeded = 0;
    std::vector<std::string> modNames;
    if (EnumProcessModulesEx(hProc, mods, sizeof(mods), &cbNeeded, LIST_MODULES_ALL)) {
        const size_t count = std::min<size_t>(512, cbNeeded / sizeof(HMODULE));
        char nameBuf[MAX_PATH]{};
        for (size_t i = 0; i < count; ++i) {
            if (GetModuleBaseNameA(hProc, mods[i], nameBuf, MAX_PATH) > 0) {
                modNames.emplace_back(nameBuf);
            }
        }
    }
    CloseHandle(hProc);
    return classifyGraphicsApi(modNames);
}

void GameFpsMonitor::setActiveGame(uint32_t pid, const std::string& gameName, const std::string& exeName,
                                   const std::string& apiHint) {
    if (pid == 0) {
        stop();
        return;
    }

    const uint32_t prevPid = targetPid_.load();
    if (prevPid == pid && metrics_.active) {
        return;
    }

    stop();

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    std::string detectedApi = !apiHint.empty() && apiHint != "Unknown"
        ? apiHint
        : detectProcessGraphicsApi(pid);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        qpcFrequency_ = freq.QuadPart > 0 ? freq.QuadPart : 10000000LL;
        lastPresentTicks_ = 0;
        lastDirectProviderTicks_ = 0;
        lastProvider_ = EtwFpsProvider::None;
        frameTimesMs_.clear();

        metrics_ = GameFpsMetrics{};
        metrics_.active = true;
        metrics_.pid = pid;
        metrics_.gameName = gameName;
        metrics_.exeName = exeName;
        metrics_.detectedApi = detectedApi;
        metrics_.statusMessage = "Подключение ETW к " + gameName + "...";
        targetPid_.store(pid);
        startEtwSessionLocked();
    }
}

void GameFpsMonitor::stop() {
    targetPid_.store(0);
    stopEtwSession();

    std::lock_guard<std::mutex> lock(mutex_);
    frameTimesMs_.clear();
    lastPresentTicks_ = 0;
    lastDirectProviderTicks_ = 0;
    lastProvider_ = EtwFpsProvider::None;
    metrics_ = GameFpsMetrics{};
    metrics_.statusMessage = "Игра не запущена";
}

void GameFpsMonitor::startEtwSessionLocked() {
    stopRequested_.store(false);

    TracePropsBuffer stopBuf{};
    initTraceProperties(stopBuf);
    ControlTraceW(0, kEtwSessionName, &stopBuf.props, EVENT_TRACE_CONTROL_STOP);

    TracePropsBuffer startBuf{};
    initTraceProperties(startBuf);

    TRACEHANDLE hSession = 0;
    ULONG status = StartTraceW(&hSession, kEtwSessionName, &startBuf.props);
    if (status == ERROR_ACCESS_DENIED) {
        metrics_.etwActive = false;
        metrics_.etwAccessDenied = true;
        metrics_.statusMessage = "Для захвата FPS игры запустите CrossFire Control Center от имени администратора";
        Logger::warn("GameFpsMonitor", "ETW StartTraceW returned ERROR_ACCESS_DENIED");
        return;
    }
    if (status != ERROR_SUCCESS) {
        metrics_.etwActive = false;
        metrics_.etwAccessDenied = false;
        metrics_.statusMessage = "ETW-сессия недоступна (код " + std::to_string(status) + ")";
        Logger::warn("GameFpsMonitor", "ETW StartTraceW failed with status {}", status);
        return;
    }

    sessionHandle_ = static_cast<uint64_t>(hSession);

    // Enable all 3 providers: DXGI (DX10/11/12/Vulkan), D3D9 (DX9), and Dwm-Core (OpenGL/borderless fallback)
    ULONG sDxgi = EnableTraceEx2(hSession, &kDxgiProviderGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION, 0, 0, 0, nullptr);
    EnableTraceEx2(hSession, &kD3d9ProviderGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION, 0, 0, 0, nullptr);
    EnableTraceEx2(hSession, &kDwmCoreProviderGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION, 0, 0, 0, nullptr);

    if (sDxgi != ERROR_SUCCESS) {
        ControlTraceW(hSession, kEtwSessionName, &startBuf.props, EVENT_TRACE_CONTROL_STOP);
        sessionHandle_ = 0;
        metrics_.etwActive = false;
        metrics_.etwAccessDenied = (sDxgi == ERROR_ACCESS_DENIED);
        metrics_.statusMessage = metrics_.etwAccessDenied
            ? "Для захвата FPS игры запустите CrossFire Control Center от имени администратора"
            : ("Ошибка подписки ETW (код " + std::to_string(sDxgi) + ")");
        return;
    }

    EVENT_TRACE_LOGFILEW logFile{};
    logFile.LoggerName = const_cast<LPWSTR>(kEtwSessionName);
    logFile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    logFile.EventRecordCallback = reinterpret_cast<PEVENT_RECORD_CALLBACK>(&GameFpsMonitor::onEtwEventRecord);

    TRACEHANDLE hTrace = OpenTraceW(&logFile);
    if (hTrace == INVALID_PROCESSTRACE_HANDLE) {
        ControlTraceW(hSession, kEtwSessionName, &startBuf.props, EVENT_TRACE_CONTROL_STOP);
        sessionHandle_ = 0;
        metrics_.etwActive = false;
        metrics_.statusMessage = "Не удалось открыть поток ETW OpenTraceW";
        return;
    }

    traceHandle_ = static_cast<uint64_t>(hTrace);
    sActiveInstance_.store(this);
    metrics_.etwActive = true;
    metrics_.etwAccessDenied = false;
    metrics_.statusMessage = "Активен ETW-захват (DXGI/D3D9/DWM) — " + metrics_.gameName;

    traceThread_ = std::thread(&GameFpsMonitor::etwTraceThreadMain, this);
    Logger::info("GameFpsMonitor", "Started multi-API ETW session for PID {} ('{}', API='{}')",
        metrics_.pid, metrics_.gameName, metrics_.detectedApi);
}

void GameFpsMonitor::stopEtwSession() {
    stopRequested_.store(true);

    uint64_t hTrace = 0;
    uint64_t hSession = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hTrace = traceHandle_;
        hSession = sessionHandle_;
        traceHandle_ = 0;
        sessionHandle_ = 0;
    }

    if (hSession != 0) {
        TracePropsBuffer stopBuf{};
        initTraceProperties(stopBuf);
        ControlTraceW(static_cast<TRACEHANDLE>(hSession), kEtwSessionName, &stopBuf.props, EVENT_TRACE_CONTROL_STOP);
    }
    if (hTrace != 0) {
        CloseTrace(static_cast<TRACEHANDLE>(hTrace));
    }

    if (traceThread_.joinable()) {
        traceThread_.join();
    }

    GameFpsMonitor* expected = this;
    sActiveInstance_.compare_exchange_strong(expected, nullptr);
}

void GameFpsMonitor::etwTraceThreadMain() {
    TRACEHANDLE h = static_cast<TRACEHANDLE>(traceHandle_);
    if (h != 0 && h != INVALID_PROCESSTRACE_HANDLE) {
        ProcessTrace(&h, 1, nullptr, nullptr);
    }
}

void __stdcall GameFpsMonitor::onEtwEventRecord(void* rawRec) {
    auto* self = sActiveInstance_.load();
    if (!self || !rawRec) return;

    const auto* rec = static_cast<const EVENT_RECORD*>(rawRec);
    const uint32_t wantPid = self->targetPid_.load();
    if (wantPid == 0) return;

    const GUID& prov = rec->EventHeader.ProviderId;
    const uint16_t id = rec->EventHeader.EventDescriptor.Id;

    if (guidEquals(prov, kDxgiProviderGuid)) {
        if (rec->EventHeader.ProcessId == wantPid && (id == 42 || id == 55)) {
            self->recordPresentTimestampTicks(rec->EventHeader.TimeStamp.QuadPart, self->qpcFrequency_, EtwFpsProvider::Dxgi);
        }
    } else if (guidEquals(prov, kD3d9ProviderGuid)) {
        if (rec->EventHeader.ProcessId == wantPid && id == 1) {
            self->recordPresentTimestampTicks(rec->EventHeader.TimeStamp.QuadPart, self->qpcFrequency_, EtwFpsProvider::D3d9);
        }
    } else if (guidEquals(prov, kDwmCoreProviderGuid)) {
        // DWM Present fallback: only when event belongs to targetPid OR targetPid is foreground and no DXGI/D3D9 arrived
        if (id == 15 || id == 46) {
            if (rec->EventHeader.ProcessId == wantPid) {
                self->recordPresentTimestampTicks(rec->EventHeader.TimeStamp.QuadPart, self->qpcFrequency_, EtwFpsProvider::DwmFallback);
            }
        }
    }
}

void GameFpsMonitor::recordPresentTimestampTicks(int64_t qpcTicks, int64_t qpcFrequency, EtwFpsProvider provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (qpcFrequency <= 0) qpcFrequency = 10000000LL;

    // Direct providers (DXGI / D3D9) always take strict priority over DWM fallback!
    // Ignore DWM fallback events if a direct DXGI/D3D9 Present arrived within the last 1.5 seconds.
    if (provider == EtwFpsProvider::DwmFallback && lastDirectProviderTicks_ > 0) {
        double sinceDirectMs = static_cast<double>(qpcTicks - lastDirectProviderTicks_) * 1000.0 / static_cast<double>(qpcFrequency);
        if (sinceDirectMs >= 0.0 && sinceDirectMs < 1500.0) {
            return;
        }
    }

    if (provider == EtwFpsProvider::Dxgi || provider == EtwFpsProvider::D3d9) {
        lastDirectProviderTicks_ = qpcTicks;
        if (metrics_.detectedApi == "Unknown") {
            metrics_.detectedApi = (provider == EtwFpsProvider::D3d9) ? "DX9" : "DX11/12";
        }
    }

    // If switching providers cleanly, reset lastPresentTicks_ so we don't compute a bogus cross-provider delta
    if (lastProvider_ != EtwFpsProvider::None && lastProvider_ != provider) {
        lastPresentTicks_ = qpcTicks;
        lastProvider_ = provider;
        metrics_.activeProvider = providerToName(provider);
        return;
    }

    lastProvider_ = provider;
    metrics_.activeProvider = providerToName(provider);

    if (lastPresentTicks_ == 0 || qpcTicks <= lastPresentTicks_) {
        lastPresentTicks_ = qpcTicks;
        return;
    }

    const double dtMs = static_cast<double>(qpcTicks - lastPresentTicks_) * 1000.0 / static_cast<double>(qpcFrequency);
    lastPresentTicks_ = qpcTicks;

    if (dtMs < 0.1 || dtMs > 1000.0) {
        return;
    }

    frameTimesMs_.push_back(dtMs);
    while (frameTimesMs_.size() > 240) {
        frameTimesMs_.pop_front();
    }

    metrics_.framesCaptured++;
    metrics_.frameTimeMs = dtMs;
    metrics_.instantFps = 1000.0 / dtMs;

    std::vector<double> sorted(frameTimesMs_.begin(), frameTimesMs_.end());
    const double avgMs = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(sorted.size());
    metrics_.avgFps = avgMs > 0.001 ? (1000.0 / avgMs) : 0.0;

    std::sort(sorted.begin(), sorted.end(), std::greater<double>());
    size_t c1 = std::max<size_t>(1, static_cast<size_t>(std::ceil(sorted.size() * 0.01)));
    size_t c01 = std::max<size_t>(1, static_cast<size_t>(std::ceil(sorted.size() * 0.001)));

    double slow1 = std::accumulate(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(c1), 0.0) / static_cast<double>(c1);
    double slow01 = std::accumulate(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(c01), 0.0) / static_cast<double>(c01);

    metrics_.low1PercentFps = slow1 > 0.001 ? (1000.0 / slow1) : 0.0;
    metrics_.low01PercentFps = slow01 > 0.001 ? (1000.0 / slow01) : 0.0;
}

void GameFpsMonitor::setLayerMemPriority(const LayerMemPriorityStats& stats) {
    std::lock_guard<std::mutex> lock(mutex_);
    metrics_.layerMemPriority = stats;
}

void GameFpsMonitor::setLayerTextureTrimStats(const LayerTextureTrimStats& stats) {
    std::lock_guard<std::mutex> lock(mutex_);
    metrics_.layerTextureTrim = stats;
}

void GameFpsMonitor::setLayerTextureQuality(int quality, uint32_t thresholdPct) {
    layerTextureQuality_.store(std::clamp(quality, 0, 2));
    layerTrimThresholdPct_.store(std::clamp<uint32_t>(thresholdPct, 1u, 100u));
}

void GameFpsMonitor::setLayerFsrConfig(bool enabled, float rcasSharpness) {
    layerFsrConfigEnabled_.store(enabled);
    layerRcasSharpness_.store(std::clamp(rcasSharpness, 0.0f, 1.0f));
}

void GameFpsMonitor::updateFromVulkanLayer(
    uint32_t pid,
    const std::string& exeName,
    uint32_t width,
    uint32_t height,
    double instantFps,
    double avgFps,
    double low1Fps,
    double low01Fps,
    double frameTimeMs,
    uint64_t framesCaptured,
    bool fsrActive,
    uint64_t vramTrackedBytes,
    uint64_t vramGpu0Bytes,
    uint64_t vramGpu1Bytes,
    uint32_t offloadedCount,
    uint32_t activeGpuCount,
    const std::string& layerStrategy) {
    std::lock_guard<std::mutex> lock(mutex_);
    layerLastHeartbeatTickMs_ = GetTickCount64();

    metrics_.active = true;
    metrics_.pid = pid;
    if (metrics_.gameName.empty() || metrics_.exeName != exeName) {
        metrics_.exeName = exeName;
        size_t dot = exeName.find_last_of('.');
        metrics_.gameName = (dot != std::string::npos) ? exeName.substr(0, dot) : exeName;
    }
    metrics_.detectedApi = "Vulkan";
    metrics_.layerConnected = true;
    metrics_.layerFsrActive = fsrActive;
    metrics_.layerWidth = width;
    metrics_.layerHeight = height;
    metrics_.layerActiveGpuCount = std::max<uint32_t>(1u, activeGpuCount);
    metrics_.layerStrategy = layerStrategy.empty() ? "Single GPU" : layerStrategy;
    metrics_.layerVramTrackedBytes = vramTrackedBytes;
    metrics_.layerVramGpu0Bytes = vramGpu0Bytes > 0 ? vramGpu0Bytes : vramTrackedBytes;
    metrics_.layerVramGpu1Bytes = vramGpu1Bytes;
    metrics_.layerOffloadedCount = offloadedCount;
    metrics_.activeProvider = "VulkanLayer";
    metrics_.etwAccessDenied = false;
    metrics_.statusMessage = "Vulkan Layer (" + metrics_.layerStrategy + ") — " + metrics_.gameName;

    if (framesCaptured > 0) {
        metrics_.instantFps = instantFps;
        metrics_.avgFps = avgFps;
        metrics_.low1PercentFps = low1Fps;
        metrics_.low01PercentFps = low01Fps;
        metrics_.frameTimeMs = frameTimeMs;
        metrics_.framesCaptured = framesCaptured;
    }
}

GameFpsMetrics GameFpsMonitor::getMetrics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    GameFpsMetrics m = metrics_;
    if (m.layerConnected && layerLastHeartbeatTickMs_ > 0) {
        uint64_t ageMs = GetTickCount64() - layerLastHeartbeatTickMs_;
        if (ageMs > 2500ULL) {
            m.layerConnected = false;
            m.layerFsrActive = false;
            if (!m.etwActive) {
                m.active = false;
                m.statusMessage = "Игра не запущена";
            }
        }
    }
    return m;
}

} // namespace cfr
