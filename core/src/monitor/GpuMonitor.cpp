#include "cfr/monitor/GpuMonitor.h"
#include "cfr/common/ComPtr.h"
#include "cfr/common/Logger.h"

#include <windows.h>
#include <dxgi1_6.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <map>
#include <string>

namespace cfr {

namespace {

uint64_t nowEpochMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

uint64_t fileTimeToUint64(const FILETIME& ft) {
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

// Parses Windows PDH GPU Engine instance name:
// "pid_1234_luid_0x00000000_0x0000E4C2_phys_0_eng_0_engtype_3D"
bool parseLuidAndEngine(const wchar_t* instanceName, AdapterLuid& outLuid, std::wstring& outEngType, uint32_t& outPhys) {
    if (!instanceName) return false;
    const wchar_t* luidPos = std::wcsstr(instanceName, L"luid_0x");
    if (!luidPos) return false;

    unsigned long high = 0;
    unsigned long low = 0;
    if (std::swscanf(luidPos, L"luid_0x%lx_0x%lx", &high, &low) != 2) {
        return false;
    }
    outLuid.highPart = static_cast<int32_t>(high);
    outLuid.lowPart = static_cast<uint32_t>(low);

    outPhys = 0;
    if (const wchar_t* physPos = std::wcsstr(instanceName, L"_phys_")) {
        unsigned long phys = 0;
        if (std::swscanf(physPos, L"_phys_%lu", &phys) == 1) outPhys = static_cast<uint32_t>(phys);
    }

    const wchar_t* engPos = std::wcsstr(instanceName, L"engtype_");
    if (engPos) {
        outEngType = engPos + 8;
    } else {
        outEngType = L"Unknown";
    }
    return true;
}

} // namespace

GpuMonitor::GpuMonitor(HardwareManager& hardwareManager)
    : hardwareManager_(hardwareManager) {
    adlProvider_.initialize();
    nvmlProvider_.initialize();
    initPdh();
    // Prime CPU time baseline
    sampleCpuUsage();
}

GpuMonitor::~GpuMonitor() {
    stop();
    cleanupPdh();
    adlProvider_.shutdown();
    nvmlProvider_.shutdown();
}

void GpuMonitor::initPdh() {
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) {
        Logger::warn("GpuMonitor", "PdhOpenQueryW failed; per-GPU PDH telemetry disabled");
        return;
    }

    PDH_HCOUNTER engCounter = nullptr;
    PDH_STATUS st = PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &engCounter);
    if (st != ERROR_SUCCESS) {
        Logger::warn("GpuMonitor", "PdhAddEnglishCounterW(GPU Engine) failed: 0x{:08X}", static_cast<uint32_t>(st));
        engCounter = nullptr;
    }

    // System-wide Dedicated & Shared GPU VRAM Usage per Adapter LUID (matches Windows Task Manager!)
    PDH_HCOUNTER dedMemCounter = nullptr;
    st = PdhAddEnglishCounterW(query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &dedMemCounter);
    if (st != ERROR_SUCCESS) {
        Logger::warn("GpuMonitor", "PdhAddEnglishCounterW(GPU Adapter Memory Dedicated) failed: 0x{:08X}", static_cast<uint32_t>(st));
        dedMemCounter = nullptr;
    }

    PDH_HCOUNTER sharedMemCounter = nullptr;
    st = PdhAddEnglishCounterW(query, L"\\GPU Adapter Memory(*)\\Shared Usage", 0, &sharedMemCounter);
    if (st != ERROR_SUCCESS) {
        sharedMemCounter = nullptr;
    }

    if (!engCounter && !dedMemCounter) {
        PdhCloseQuery(query);
        return;
    }

    PdhCollectQueryData(query); // Prime first PDH sample
    pdhQuery_ = query;
    pdhGpuEngineCounter_ = engCounter;
    pdhGpuDedMemCounter_ = dedMemCounter;
    pdhGpuSharedMemCounter_ = sharedMemCounter;
    pdhInitialized_ = true;
    Logger::info("GpuMonitor", "Initialized Windows PDH GPU Engine & Adapter Memory counters");
}

void GpuMonitor::cleanupPdh() {
    if (pdhQuery_) {
        PdhCloseQuery(static_cast<PDH_HQUERY>(pdhQuery_));
        pdhQuery_ = nullptr;
        pdhGpuEngineCounter_ = nullptr;
        pdhGpuDedMemCounter_ = nullptr;
        pdhGpuSharedMemCounter_ = nullptr;
    }
    pdhInitialized_ = false;
}

double GpuMonitor::sampleCpuUsage() {
    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (!GetSystemTimes(&idleFt, &kernelFt, &userFt)) {
        return 0.0;
    }

    uint64_t idle = fileTimeToUint64(idleFt);
    uint64_t kernel = fileTimeToUint64(kernelFt);
    uint64_t user = fileTimeToUint64(userFt);

    if (!hasPrevCpuSample_) {
        prevIdleTime_ = idle;
        prevKernelTime_ = kernel;
        prevUserTime_ = user;
        hasPrevCpuSample_ = true;
        return 0.0;
    }

    uint64_t idleDelta = idle - prevIdleTime_;
    uint64_t kernelDelta = kernel - prevKernelTime_;
    uint64_t userDelta = user - prevUserTime_;

    prevIdleTime_ = idle;
    prevKernelTime_ = kernel;
    prevUserTime_ = user;

    uint64_t total = kernelDelta + userDelta;
    if (total == 0) return 0.0;

    double busy = static_cast<double>(total - idleDelta);
    double pct = (busy / static_cast<double>(total)) * 100.0;
    return std::clamp(pct, 0.0, 100.0);
}

void GpuMonitor::sampleGpuPdhMetrics(
    std::vector<std::pair<PdhNodeKey, double>>& outUsage,
    std::vector<std::pair<PdhNodeKey, uint64_t>>& outDedicatedVramUsed,
    std::vector<std::pair<PdhNodeKey, uint64_t>>& outSharedVramUsed) {
    outUsage.clear();
    outDedicatedVramUsed.clear();
    outSharedVramUsed.clear();
    if (!pdhInitialized_ || !pdhQuery_) {
        return;
    }

    if (PdhCollectQueryData(static_cast<PDH_HQUERY>(pdhQuery_)) != ERROR_SUCCESS) {
        return;
    }

    struct LuidKey {
        int32_t high;
        uint32_t low;
        uint32_t node;
        bool operator<(const LuidKey& o) const {
            if (high != o.high) return high < o.high;
            if (low != o.low) return low < o.low;
            return node < o.node;
        }
    };

    // 1. GPU Engine Utilization (%)
    if (pdhGpuEngineCounter_) {
        DWORD bufferSize = 0, itemCount = 0;
        PDH_STATUS st = PdhGetFormattedCounterArrayW(
            static_cast<PDH_HCOUNTER>(pdhGpuEngineCounter_), PDH_FMT_DOUBLE, &bufferSize, &itemCount, nullptr);
        if (st == static_cast<PDH_STATUS>(PDH_MORE_DATA) && bufferSize > 0) {
            std::vector<uint8_t> buf(bufferSize);
            auto* items = reinterpret_cast<PPDH_FMT_COUNTERVALUE_ITEM_W>(buf.data());
            if (PdhGetFormattedCounterArrayW(
                    static_cast<PDH_HCOUNTER>(pdhGpuEngineCounter_), PDH_FMT_DOUBLE, &bufferSize, &itemCount, items) == ERROR_SUCCESS) {
                std::map<LuidKey, std::map<std::wstring, double>> perAdapterEngineSum;
                for (DWORD i = 0; i < itemCount; ++i) {
                    if (items[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                        items[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
                    AdapterLuid luid{};
                    std::wstring engType;
                    uint32_t phys = 0;
                    if (!parseLuidAndEngine(items[i].szName, luid, engType, phys)) continue;
                    double val = std::max(0.0, items[i].FmtValue.doubleValue);
                    perAdapterEngineSum[{luid.highPart, luid.lowPart, phys}][engType] += val;
                }
                for (const auto& [key, engines] : perAdapterEngineSum) {
                    double maxEng = 0.0;
                    for (const auto& [engName, sumVal] : engines) {
                        (void)engName;
                        if (sumVal > maxEng) maxEng = sumVal;
                    }
                    outUsage.emplace_back(PdhNodeKey{AdapterLuid{key.low, key.high}, key.node}, std::clamp(maxEng, 0.0, 100.0));
                }
            }
        }
    }

    // Helper for Adapter Memory counters (Dedicated Usage / Shared Usage in bytes)
    auto readMemCounter = [&](void* counterPtr, std::vector<std::pair<PdhNodeKey, uint64_t>>& dest) {
        if (!counterPtr) return;
        DWORD bufferSize = 0, itemCount = 0;
        PDH_STATUS st = PdhGetFormattedCounterArrayW(
            static_cast<PDH_HCOUNTER>(counterPtr), PDH_FMT_LARGE, &bufferSize, &itemCount, nullptr);
        if (st != static_cast<PDH_STATUS>(PDH_MORE_DATA) || bufferSize == 0) return;

        std::vector<uint8_t> buf(bufferSize);
        auto* items = reinterpret_cast<PPDH_FMT_COUNTERVALUE_ITEM_W>(buf.data());
        if (PdhGetFormattedCounterArrayW(
                static_cast<PDH_HCOUNTER>(counterPtr), PDH_FMT_LARGE, &bufferSize, &itemCount, items) != ERROR_SUCCESS) {
            return;
        }

        std::map<LuidKey, uint64_t> perAdapterBytes;
        for (DWORD i = 0; i < itemCount; ++i) {
            if (items[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                items[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
            AdapterLuid luid{};
            std::wstring dummy;
            uint32_t phys = 0;
            if (!parseLuidAndEngine(items[i].szName, luid, dummy, phys)) continue;
            int64_t bytes = items[i].FmtValue.largeValue;
            if (bytes > 0) {
                perAdapterBytes[{luid.highPart, luid.lowPart, phys}] += static_cast<uint64_t>(bytes);
            }
        }
        for (const auto& [key, bytes] : perAdapterBytes) {
            dest.emplace_back(PdhNodeKey{AdapterLuid{key.low, key.high}, key.node}, bytes);
        }
    };

    readMemCounter(pdhGpuDedMemCounter_, outDedicatedVramUsed);
    readMemCounter(pdhGpuSharedMemCounter_, outSharedVramUsed);
}

SystemTelemetrySnapshot GpuMonitor::sampleOnce() {
    // Detect hotplug / topology changes automatically
    if (hardwareManager_.hasTopologyChanged()) {
        Logger::warn("GpuMonitor", "DXGI adapter topology changed — triggering HardwareManager::refresh()");
        hardwareManager_.refresh();
    }

    SystemTelemetrySnapshot snap;
    snap.timestampMs = nowEpochMs();
    snap.cpuUsagePercent = sampleCpuUsage();

    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus)) {
        snap.systemRamTotalBytes = memStatus.ullTotalPhys;
        snap.systemRamUsedBytes = memStatus.ullTotalPhys - memStatus.ullAvailPhys;
    }

    std::vector<std::pair<PdhNodeKey, double>> pdhUsage;
    std::vector<std::pair<PdhNodeKey, uint64_t>> pdhDedVram;
    std::vector<std::pair<PdhNodeKey, uint64_t>> pdhSharedVram;
    sampleGpuPdhMetrics(pdhUsage, pdhDedVram, pdhSharedVram);

    ComPtr<IDXGIFactory4> factory;
    CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), factory.putVoid());

    auto gpus = hardwareManager_.getGpus();
    snap.gpus.reserve(gpus.size());

    for (const auto& gpu : gpus) {
        GpuTelemetrySample sample;
        sample.gpuId = gpu.id;
        sample.luid = gpu.luid;
        sample.state = gpu.state;
        sample.vramDedicatedTotalBytes = gpu.dedicatedVramBytes;
        sample.sensorProvider = "DXGI+PDH";

        // 1. Live DXGI VRAM Budget (Local + Non-Local)
        if (factory) {
            LUID winLuid{};
            winLuid.LowPart = gpu.luid.lowPart;
            winLuid.HighPart = gpu.luid.highPart;

            ComPtr<IDXGIAdapter3> adapter3;
            if (SUCCEEDED(factory->EnumAdapterByLuid(winLuid, __uuidof(IDXGIAdapter3), adapter3.putVoid()))) {
                DXGI_QUERY_VIDEO_MEMORY_INFO localMem{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(gpu.dxgiNodeIndex, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &localMem))) {
                    sample.vramUsageBytes = localMem.CurrentUsage;
                    sample.vramBudgetBytes = localMem.Budget;
                }
                DXGI_QUERY_VIDEO_MEMORY_INFO nonLocalMem{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(gpu.dxgiNodeIndex, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocalMem))) {
                    sample.sharedMemoryUsageBytes = nonLocalMem.CurrentUsage;
                    sample.sharedMemoryBudgetBytes = nonLocalMem.Budget;
                }
            } else {
                sample.state = DeviceState::Removed;
            }
        }

        // 2. System-wide VRAM usage from Windows PDH (replaces per-process 0 from DXGI)
        for (const auto& [key, bytes] : pdhDedVram) {
            if (key.luid == gpu.luid && key.node == gpu.dxgiNodeIndex && bytes > sample.vramUsageBytes) {
                sample.vramUsageBytes = bytes;
                break;
            }
        }
        for (const auto& [key, bytes] : pdhSharedVram) {
            if (key.luid == gpu.luid && key.node == gpu.dxgiNodeIndex && bytes > sample.sharedMemoryUsageBytes) {
                sample.sharedMemoryUsageBytes = bytes;
                break;
            }
        }
        // For integrated GPUs (where dedicated VRAM is tiny and OS uses shared RAM),
        // if dedicated usage is 0, reflect shared usage against shared budget when appropriate.
        if (gpu.isIntegrated && sample.vramUsageBytes == 0 && sample.sharedMemoryUsageBytes > 0) {
            sample.vramUsageBytes = sample.sharedMemoryUsageBytes;
        }

        // 3. Per-GPU Utilization from Windows PDH
        for (const auto& [key, pct] : pdhUsage) {
            if (key.luid == gpu.luid && key.node == gpu.dxgiNodeIndex) {
                sample.gpuUsagePercent = pct;
                break;
            }
        }

        // 3. Vendor Hardware Sensors (AMD ADL2 for R9 270X/GCN+, NVML for NVIDIA)
        std::optional<VendorSensorReading> vendorSensors;
        if (gpu.vendor == GpuVendor::AMD && adlProvider_.isAvailable()) {
            vendorSensors = adlProvider_.queryGpu(gpu);
            if (vendorSensors) sample.sensorProvider = "DXGI+PDH+ADL2";
        } else if (gpu.vendor == GpuVendor::NVIDIA && nvmlProvider_.isAvailable()) {
            vendorSensors = nvmlProvider_.queryGpu(gpu);
            if (vendorSensors) sample.sensorProvider = "DXGI+PDH+NVML";
        }

        if (vendorSensors) {
            sample.temperatureCelsius = vendorSensors->temperatureCelsius;
            sample.coreClockMHz = vendorSensors->coreClockMHz;
            sample.memoryClockMHz = vendorSensors->memoryClockMHz;
            sample.fanSpeedPercent = vendorSensors->fanSpeedPercent;
            sample.powerDrawWatts = vendorSensors->powerDrawWatts;
            if (!sample.gpuUsagePercent.has_value() && vendorSensors->gpuActivityPercent.has_value()) {
                sample.gpuUsagePercent = vendorSensors->gpuActivityPercent;
            }
        }

        // If GPU has valid usage > 2%, Active; otherwise Idle (when device is present)
        if (sample.state != DeviceState::Removed) {
            if (sample.gpuUsagePercent.has_value() && *sample.gpuUsagePercent >= 2.0) {
                sample.state = DeviceState::Active;
            } else {
                sample.state = DeviceState::Idle;
            }
        }

        snap.gpus.push_back(std::move(sample));
    }

    {
        std::lock_guard<std::mutex> lock(snapshotMutex_);
        latestSnapshot_ = snap;
    }

    return snap;
}

bool GpuMonitor::start(uint32_t intervalMs) {
    if (running_.load()) return true;
    setPollingIntervalMs(intervalMs);
    running_.store(true);
    worker_ = std::thread(&GpuMonitor::pollingLoop, this);
    Logger::info("GpuMonitor", "Started GPU telemetry polling loop ({} ms)", intervalMs_.load());
    return true;
}

void GpuMonitor::stop() {
    if (!running_.exchange(false)) return;
    if (worker_.joinable()) {
        worker_.join();
    }
    Logger::info("GpuMonitor", "Stopped GPU telemetry polling loop");
}

void GpuMonitor::setPollingIntervalMs(uint32_t intervalMs) {
    intervalMs_.store(std::clamp(intervalMs, 250u, 10000u));
}

SystemTelemetrySnapshot GpuMonitor::getLatestSnapshot() const {
    std::lock_guard<std::mutex> lock(snapshotMutex_);
    return latestSnapshot_;
}

void GpuMonitor::pollingLoop() {
    while (running_.load()) {
        sampleOnce();

        uint32_t sleepTotal = intervalMs_.load();
        uint32_t slept = 0;
        while (running_.load() && slept < sleepTotal) {
            uint32_t chunk = std::min<uint32_t>(100u, sleepTotal - slept);
            std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
            slept += chunk;
        }
    }
}

} // namespace cfr
