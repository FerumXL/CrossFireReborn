#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cfr {

enum class EtwFpsProvider {
    None = 0,
    Dxgi = 1,
    D3d9 = 2,
    DwmFallback = 3
};

struct GameFpsMetrics {
    bool active = false;
    uint32_t pid = 0;
    std::string gameName;
    std::string exeName;
    std::string detectedApi = "Unknown"; // DX12, DX11, DX11/12, DX9, Vulkan, OpenGL, Unknown

    bool etwActive = false;
    bool etwAccessDenied = false;
    bool layerConnected = false;
    bool layerFsrActive = false;
    uint32_t layerWidth = 0;
    uint32_t layerHeight = 0;
    uint32_t layerActiveGpuCount = 1;
    std::string layerStrategy = "Single GPU";
    uint64_t layerVramTrackedBytes = 0;
    uint64_t layerVramGpu0Bytes = 0;
    uint64_t layerVramGpu1Bytes = 0;
    uint32_t layerOffloadedCount = 0;
    std::string activeProvider = "None"; // VulkanLayer, DXGI, D3D9, DWM, None
    std::string statusMessage = "Игра не запущена";

    double instantFps = 0.0;
    double avgFps = 0.0;
    double low1PercentFps = 0.0;
    double low01PercentFps = 0.0;
    double frameTimeMs = 0.0;
    uint64_t framesCaptured = 0;
};

// Zero-hook, anti-cheat safe real-time FPS & FrameTime monitor using Windows ETW:
// - Primary providers: Microsoft-Windows-DXGI (DX10/11/12/Vulkan) & Microsoft-Windows-D3D9 (DX9)
// - Fallback provider: Microsoft-Windows-Dwm-Core (OpenGL / borderless apps when no direct Present arrives)
// - Automatically detects the game's Graphics API from loaded modules and ETW events.
class GameFpsMonitor {
public:
    GameFpsMonitor() = default;
    ~GameFpsMonitor();

    GameFpsMonitor(const GameFpsMonitor&) = delete;
    GameFpsMonitor& operator=(const GameFpsMonitor&) = delete;

    // Sets the active game process to monitor (pid == 0 stops monitoring cleanly).
    void setActiveGame(uint32_t pid, const std::string& gameName, const std::string& exeName,
                       const std::string& apiHint = "");
    void stop();

    // Direct telemetry push from CrossFireVulkanLayer.dll (takes highest priority over ETW)
    void updateFromVulkanLayer(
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
        uint64_t vramGpu0Bytes = 0,
        uint64_t vramGpu1Bytes = 0,
        uint32_t offloadedCount = 0,
        uint32_t activeGpuCount = 1,
        const std::string& layerStrategy = "Single GPU");

    void setLayerFsrConfig(bool enabled, float rcasSharpness);
    bool getLayerFsrEnabled() const { return layerFsrConfigEnabled_.load(); }
    float getLayerRcasSharpness() const { return layerRcasSharpness_.load(); }

    GameFpsMetrics getMetrics() const;

    // Exposed for deterministic unit tests: computes real FPS, Avg, 1% Low, 0.1% Low from Present QPC ticks
    // with provider priority (DXGI / D3D9 > DWM fallback).
    void recordPresentTimestampTicks(int64_t qpcTicks, int64_t qpcFrequency,
                                     EtwFpsProvider provider = EtwFpsProvider::Dxgi);

    // Pure classification helpers (shared with unit tests):
    static std::string classifyGraphicsApi(const std::vector<std::string>& loadedModules);
    static bool isLikelyGameProcess(
        const std::string& exeName,
        const std::string& exePath,
        const std::vector<std::string>& loadedModules,
        bool isFullscreenOrBorderless,
        double gpuUsagePercent);

private:
    void startEtwSessionLocked();
    void stopEtwSession();
    void etwTraceThreadMain();
    static std::string detectProcessGraphicsApi(uint32_t pid);

    static void __stdcall onEtwEventRecord(void* eventRecord);

    mutable std::mutex mutex_;
    GameFpsMetrics metrics_{};
    std::deque<double> frameTimesMs_;
    int64_t lastPresentTicks_ = 0;
    int64_t lastDirectProviderTicks_ = 0;
    int64_t qpcFrequency_ = 0;
    EtwFpsProvider lastProvider_ = EtwFpsProvider::None;

    std::atomic<uint32_t> targetPid_{0};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> layerFsrConfigEnabled_{false};
    std::atomic<float> layerRcasSharpness_{0.75f};
    uint64_t layerLastHeartbeatTickMs_ = 0;
    uint64_t sessionHandle_ = 0;
    uint64_t traceHandle_ = 0;
    std::thread traceThread_;

    static std::atomic<GameFpsMonitor*> sActiveInstance_;
};

} // namespace cfr
