#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cfr/render/RenderTypes.h"

namespace cfr {

struct PreviewHudState {
    std::string modeName = "Single GPU";
    std::string fsrPresetName = "Off";
    uint32_t internalWidth = 1280;
    uint32_t internalHeight = 720;
    uint32_t outputWidth = 1920;
    uint32_t outputHeight = 1080;
    double fps = 0.0;
    double frameTimeMs = 0.0;
    float rcasSharpness = 0.75f;
    bool splitCompare = false;
    Fsr1Preset fsrPreset = Fsr1Preset::Off;
};

// Live Win32 3D Preview Window for TestRenderer:
// - Runs its own Win32 message-pump thread (WM_CLOSE, WM_SIZE, keyboard shortcuts)
// - Probes Vulkan Swapchain (VK_KHR_surface + VK_KHR_win32_surface + VK_KHR_swapchain)
//   and uses rock-solid Win32 StretchDIBits presenter fallback so it works on all drivers
// - Renders a detailed 3D perspective scene (checkerboard floor, sharp pillars, glowing torus/sphere,
//   fine grid lines, orbiting blue/red lights) at internal resolution, then applies real Bilinear vs
//   FSR 1.0 (EASU edge-adaptive upscaling + RCAS sharpening) with optional Split-Screen comparison.
class PreviewWindow {
public:
    PreviewWindow() = default;
    ~PreviewWindow();

    PreviewWindow(const PreviewWindow&) = delete;
    PreviewWindow& operator=(const PreviewWindow&) = delete;

    bool open(uint32_t width = 1280, uint32_t height = 720);
    void close();
    bool isOpen() const { return open_.load(); }

    void setSplitCompare(bool enabled) { splitCompare_.store(enabled); }
    bool isSplitCompare() const { return splitCompare_.load(); }

    // Called from TestRenderer live loop to render & present a visual 3D frame matching current FSR/mode state.
    void presentFrame(uint32_t frameIndex, const PreviewHudState& hud);

    void setOnClosedCallback(std::function<void()> cb);

private:
    void windowThreadMain(uint32_t width, uint32_t height);
    bool probeVulkanSurfaceSupport() const;

    // Detailed 3D raymarched + perspective checkerboard scene at internal resolution,
    // followed by real EASU + RCAS upscaling and optional Split-Screen (Bilinear | FSR 1).
    void renderDetailed3DSceneFrame(uint32_t frameIndex, const PreviewHudState& hud);

    std::atomic<bool> open_{false};
    std::atomic<bool> closing_{false};
    std::atomic<bool> splitCompare_{true};
    std::atomic<bool> vulkanSurfaceSupported_{false};

    std::thread uiThread_;
    void* hwnd_ = nullptr; // HWND

    mutable std::mutex frameMutex_;
    PreviewHudState latestHud_{};
    uint32_t latestFrameIndex_ = 0;
    bool hasNewFrame_ = false;

    uint32_t presentWidth_ = 960;
    uint32_t presentHeight_ = 540;
    std::vector<uint32_t> internalRgba_;
    std::vector<uint32_t> easuRgba_;
    std::vector<uint32_t> presentBgra_; // Top-down BGRA for StretchDIBits
    std::string pendingTitle_;
    std::string hudOverlayLeft_;
    std::string hudOverlayRight_;

    mutable std::mutex cbMutex_;
    std::function<void()> onClosed_;
};

} // namespace cfr
