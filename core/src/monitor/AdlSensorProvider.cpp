#include "cfr/monitor/AdlSensorProvider.h"
#include "cfr/common/Logger.h"

#include <windows.h>

#include <cstdlib>
#include <cstring>
#include <vector>

namespace cfr {

namespace {

// Minimal official AMD ADL2 ABI structures (no external SDK required; dynamically loaded from atiadlxx.dll)
using ADL_CONTEXT_HANDLE = void*;
using ADL_MAIN_MALLOC_CALLBACK = void* (__stdcall*)(int);

constexpr int ADL_OK = 0;
constexpr int ADL_MAX_PATH = 256;
constexpr int ADL_DL_FANCTRL_SPEED_TYPE_PERCENT = 1;
constexpr int ADL_PMLOG_TEMPERATURE_EDGE = 1;

struct AdapterInfo {
    int iSize;
    int iAdapterIndex;
    char strUDID[ADL_MAX_PATH];
    int iBusNumber;
    int iDeviceNumber;
    int iFunctionNumber;
    int iVendorID;
    char strAdapterName[ADL_MAX_PATH];
    char strDisplayName[ADL_MAX_PATH];
    int iPresent;
    int iExist;
    char strDriverPath[ADL_MAX_PATH];
    char strDriverPathExt[ADL_MAX_PATH];
    char strPNPString[ADL_MAX_PATH];
    int iOSDisplayIndex;
};

struct ADLTemperature {
    int iSize;
    int iTemperature; // millidegrees Celsius
};

struct ADLFanSpeedValue {
    int iSize;
    int iSpeedType;
    int iFanSpeed;
    int iFlags;
};

struct ADLPMActivity {
    int iSize;
    int iEngineClock; // 10 kHz units (divide by 100 for MHz)
    int iMemoryClock; // 10 kHz units (divide by 100 for MHz)
    int iVddc;
    int iActivityPercent;
    int iCurrentPerformanceLevel;
    int iCurrentBusSpeed;
    int iCurrentBusLanes;
    int iMaximumBusLanes;
    int iReserved;
};

struct ADLOD6CurrentStatus {
    int iEngineClock; // 10 kHz units
    int iMemoryClock; // 10 kHz units
    int iActivityPercent;
    int iCurrentPerformanceLevel;
    int iCurrentBusSpeed;
    int iCurrentBusLanes;
    int iMaximumBusLanes;
};

struct ADLOD6FanSpeedInfo {
    int iSpeedType;
    int iFanSpeedPercent;
    int iFanSpeedRPM;
    int iExtValue;
    int iExtMask;
};

struct ADLODNPerformanceStatus {
    int iCoreClock;   // 10 kHz units
    int iMemoryClock; // 10 kHz units
    int iDCEFClock;
    int iGFXClock;
    int iUVDClock;
    int iVCEClock;
    int iGPUActivityPercent;
    int iCurrentCorePerformanceLevel;
    int iCurrentMemoryPerformanceLevel;
    int iCurrentDCEFPerformanceLevel;
    int iCurrentGFXPerformanceLevel;
    int iUVDPerformanceLevel;
    int iVCEPerformanceLevel;
    int iCurrentBusSpeed;
    int iCurrentBusLanes;
    int iMaximumBusLanes;
    int iVDDC;
    int iVDDCI;
};

using PFN_ADL2_Main_Control_Create = int (*)(ADL_MAIN_MALLOC_CALLBACK, int, ADL_CONTEXT_HANDLE*);
using PFN_ADL2_Main_Control_Destroy = int (*)(ADL_CONTEXT_HANDLE);
using PFN_ADL2_Adapter_NumberOfAdapters_Get = int (*)(ADL_CONTEXT_HANDLE, int*);
using PFN_ADL2_Adapter_AdapterInfo_Get = int (*)(ADL_CONTEXT_HANDLE, AdapterInfo*, int);
using PFN_ADL2_Overdrive_Caps = int (*)(ADL_CONTEXT_HANDLE, int, int*, int*, int*);

// Overdrive 5 (GCN 1.0 - Radeon R9 270X / HD 7870!)
using PFN_ADL2_Overdrive5_Temperature_Get = int (*)(ADL_CONTEXT_HANDLE, int, int, ADLTemperature*);
using PFN_ADL2_Overdrive5_FanSpeed_Get = int (*)(ADL_CONTEXT_HANDLE, int, int, ADLFanSpeedValue*);
using PFN_ADL2_Overdrive5_CurrentActivity_Get = int (*)(ADL_CONTEXT_HANDLE, int, ADLPMActivity*);

// Overdrive 6 (GCN 2.0 / 3.0)
using PFN_ADL2_Overdrive6_Temperature_Get = int (*)(ADL_CONTEXT_HANDLE, int, int*);
using PFN_ADL2_Overdrive6_FanSpeed_Get = int (*)(ADL_CONTEXT_HANDLE, int, ADLOD6FanSpeedInfo*);
using PFN_ADL2_Overdrive6_CurrentStatus_Get = int (*)(ADL_CONTEXT_HANDLE, int, ADLOD6CurrentStatus*);
using PFN_ADL2_Overdrive6_CurrentPower_Get = int (*)(ADL_CONTEXT_HANDLE, int, int, int*);

// Overdrive N (GCN 4.0 Polaris / Vega)
using PFN_ADL2_OverdriveN_Temperature_Get = int (*)(ADL_CONTEXT_HANDLE, int, int, int*);
using PFN_ADL2_OverdriveN_PerformanceStatus_Get = int (*)(ADL_CONTEXT_HANDLE, int, ADLODNPerformanceStatus*);

void* __stdcall adlMalloc(int size) {
    return std::malloc(static_cast<size_t>(size));
}

} // namespace

struct AdlSensorProvider::Impl {
    HMODULE dll = nullptr;
    ADL_CONTEXT_HANDLE ctx = nullptr;
    std::vector<AdapterInfo> adapters;

    PFN_ADL2_Main_Control_Create createCtx = nullptr;
    PFN_ADL2_Main_Control_Destroy destroyCtx = nullptr;
    PFN_ADL2_Adapter_NumberOfAdapters_Get getNumAdapters = nullptr;
    PFN_ADL2_Adapter_AdapterInfo_Get getAdapterInfo = nullptr;
    PFN_ADL2_Overdrive_Caps getOdCaps = nullptr;

    PFN_ADL2_Overdrive5_Temperature_Get od5Temp = nullptr;
    PFN_ADL2_Overdrive5_FanSpeed_Get od5Fan = nullptr;
    PFN_ADL2_Overdrive5_CurrentActivity_Get od5Act = nullptr;

    PFN_ADL2_Overdrive6_Temperature_Get od6Temp = nullptr;
    PFN_ADL2_Overdrive6_FanSpeed_Get od6Fan = nullptr;
    PFN_ADL2_Overdrive6_CurrentStatus_Get od6Status = nullptr;
    PFN_ADL2_Overdrive6_CurrentPower_Get od6Power = nullptr;

    PFN_ADL2_OverdriveN_Temperature_Get odnTemp = nullptr;
    PFN_ADL2_OverdriveN_PerformanceStatus_Get odnPerf = nullptr;
};

AdlSensorProvider::AdlSensorProvider() = default;

AdlSensorProvider::~AdlSensorProvider() {
    shutdown();
}

bool AdlSensorProvider::initialize() {
    shutdown();
    HMODULE dll = LoadLibraryW(L"atiadlxx.dll");
    if (!dll) {
        Logger::debug("AdlSensorProvider", "atiadlxx.dll not present (expected on non-AMD systems)");
        return false;
    }

    auto* impl = new Impl();
    impl->dll = dll;
    impl->createCtx = reinterpret_cast<PFN_ADL2_Main_Control_Create>(GetProcAddress(dll, "ADL2_Main_Control_Create"));
    impl->destroyCtx = reinterpret_cast<PFN_ADL2_Main_Control_Destroy>(GetProcAddress(dll, "ADL2_Main_Control_Destroy"));
    impl->getNumAdapters = reinterpret_cast<PFN_ADL2_Adapter_NumberOfAdapters_Get>(GetProcAddress(dll, "ADL2_Adapter_NumberOfAdapters_Get"));
    impl->getAdapterInfo = reinterpret_cast<PFN_ADL2_Adapter_AdapterInfo_Get>(GetProcAddress(dll, "ADL2_Adapter_AdapterInfo_Get"));
    impl->getOdCaps = reinterpret_cast<PFN_ADL2_Overdrive_Caps>(GetProcAddress(dll, "ADL2_Overdrive_Caps"));

    impl->od5Temp = reinterpret_cast<PFN_ADL2_Overdrive5_Temperature_Get>(GetProcAddress(dll, "ADL2_Overdrive5_Temperature_Get"));
    impl->od5Fan = reinterpret_cast<PFN_ADL2_Overdrive5_FanSpeed_Get>(GetProcAddress(dll, "ADL2_Overdrive5_FanSpeed_Get"));
    impl->od5Act = reinterpret_cast<PFN_ADL2_Overdrive5_CurrentActivity_Get>(GetProcAddress(dll, "ADL2_Overdrive5_CurrentActivity_Get"));

    impl->od6Temp = reinterpret_cast<PFN_ADL2_Overdrive6_Temperature_Get>(GetProcAddress(dll, "ADL2_Overdrive6_Temperature_Get"));
    impl->od6Fan = reinterpret_cast<PFN_ADL2_Overdrive6_FanSpeed_Get>(GetProcAddress(dll, "ADL2_Overdrive6_FanSpeed_Get"));
    impl->od6Status = reinterpret_cast<PFN_ADL2_Overdrive6_CurrentStatus_Get>(GetProcAddress(dll, "ADL2_Overdrive6_CurrentStatus_Get"));
    impl->od6Power = reinterpret_cast<PFN_ADL2_Overdrive6_CurrentPower_Get>(GetProcAddress(dll, "ADL2_Overdrive6_CurrentPower_Get"));

    impl->odnTemp = reinterpret_cast<PFN_ADL2_OverdriveN_Temperature_Get>(GetProcAddress(dll, "ADL2_OverdriveN_Temperature_Get"));
    impl->odnPerf = reinterpret_cast<PFN_ADL2_OverdriveN_PerformanceStatus_Get>(GetProcAddress(dll, "ADL2_OverdriveN_PerformanceStatus_Get"));

    if (!impl->createCtx || !impl->destroyCtx || !impl->getNumAdapters || !impl->getAdapterInfo) {
        FreeLibrary(dll);
        delete impl;
        Logger::warn("AdlSensorProvider", "atiadlxx.dll loaded but required ADL2 entry points missing");
        return false;
    }

    if (impl->createCtx(adlMalloc, 1, &impl->ctx) != ADL_OK || !impl->ctx) {
        FreeLibrary(dll);
        delete impl;
        Logger::warn("AdlSensorProvider", "ADL2_Main_Control_Create failed");
        return false;
    }

    int count = 0;
    if (impl->getNumAdapters(impl->ctx, &count) == ADL_OK && count > 0) {
        impl->adapters.resize(static_cast<size_t>(count));
        std::memset(impl->adapters.data(), 0, sizeof(AdapterInfo) * static_cast<size_t>(count));
        if (impl->getAdapterInfo(impl->ctx, impl->adapters.data(),
                                 static_cast<int>(sizeof(AdapterInfo) * static_cast<size_t>(count))) != ADL_OK) {
            impl->adapters.clear();
        }
    }

    impl_ = impl;
    available_ = true;
    Logger::info("AdlSensorProvider", "Initialized AMD ADL2 with {} logical adapter entries", impl_->adapters.size());
    return true;
}

void AdlSensorProvider::shutdown() {
    if (impl_) {
        if (impl_->ctx && impl_->destroyCtx) {
            impl_->destroyCtx(impl_->ctx);
        }
        if (impl_->dll) {
            FreeLibrary(impl_->dll);
        }
        delete impl_;
        impl_ = nullptr;
    }
    available_ = false;
}

std::optional<VendorSensorReading> AdlSensorProvider::queryGpu(const GpuInfo& gpu) const {
    if (!available_ || !impl_ || gpu.vendor != GpuVendor::AMD) {
        return std::nullopt;
    }

    // Match ADL logical adapter to physical GPU by PCI Bus/Device/Function (essential for dual identical R9 270X!)
    int adlIdx = -1;
    for (const auto& a : impl_->adapters) {
        if (a.iVendorID != 0x1002 && a.iVendorID != 1002) continue;
        if (gpu.pcie.bus.has_value() && static_cast<int>(*gpu.pcie.bus) == a.iBusNumber) {
            if (!gpu.pcie.device.has_value() || static_cast<int>(*gpu.pcie.device) == a.iDeviceNumber) {
                adlIdx = a.iAdapterIndex;
                break;
            }
        }
    }
    if (adlIdx < 0) {
        // Fallback: match by adapter order among unique bus numbers
        std::vector<int> uniqueBusAdapters;
        for (const auto& a : impl_->adapters) {
            if (a.iVendorID != 0x1002 && a.iVendorID != 1002) continue;
            bool seen = false;
            for (int existingIdx : uniqueBusAdapters) {
                if (impl_->adapters[static_cast<size_t>(existingIdx)].iBusNumber == a.iBusNumber &&
                    impl_->adapters[static_cast<size_t>(existingIdx)].iDeviceNumber == a.iDeviceNumber) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                uniqueBusAdapters.push_back(a.iAdapterIndex);
            }
        }
        if (gpu.id < uniqueBusAdapters.size()) {
            adlIdx = uniqueBusAdapters[gpu.id];
        }
    }

    if (adlIdx < 0) {
        return std::nullopt;
    }

    int odSupported = 0, odEnabled = 0, odVersion = 0;
    if (impl_->getOdCaps) {
        impl_->getOdCaps(impl_->ctx, adlIdx, &odSupported, &odEnabled, &odVersion);
    }

    VendorSensorReading reading;
    bool gotAny = false;

    // Try OverdriveN (version >= 7)
    if (odVersion >= 7 && impl_->odnPerf && impl_->odnTemp) {
        int tempMilli = 0;
        if (impl_->odnTemp(impl_->ctx, adlIdx, ADL_PMLOG_TEMPERATURE_EDGE, &tempMilli) == ADL_OK && tempMilli > 0) {
            reading.temperatureCelsius = static_cast<double>(tempMilli) / 1000.0;
            gotAny = true;
        }
        ADLODNPerformanceStatus perf{};
        if (impl_->odnPerf(impl_->ctx, adlIdx, &perf) == ADL_OK) {
            if (perf.iCoreClock > 0) { reading.coreClockMHz = static_cast<uint32_t>(perf.iCoreClock / 100); gotAny = true; }
            if (perf.iMemoryClock > 0) { reading.memoryClockMHz = static_cast<uint32_t>(perf.iMemoryClock / 100); gotAny = true; }
            if (perf.iGPUActivityPercent >= 0 && perf.iGPUActivityPercent <= 100) {
                reading.gpuActivityPercent = static_cast<double>(perf.iGPUActivityPercent);
                gotAny = true;
            }
        }
    }

    // Try Overdrive 6 (version == 6)
    if (!gotAny && odVersion == 6 && impl_->od6Status) {
        int tempMilli = 0;
        if (impl_->od6Temp && impl_->od6Temp(impl_->ctx, adlIdx, &tempMilli) == ADL_OK && tempMilli > 0) {
            reading.temperatureCelsius = static_cast<double>(tempMilli) / 1000.0;
            gotAny = true;
        }
        ADLOD6CurrentStatus st{};
        if (impl_->od6Status(impl_->ctx, adlIdx, &st) == ADL_OK) {
            if (st.iEngineClock > 0) { reading.coreClockMHz = static_cast<uint32_t>(st.iEngineClock / 100); gotAny = true; }
            if (st.iMemoryClock > 0) { reading.memoryClockMHz = static_cast<uint32_t>(st.iMemoryClock / 100); gotAny = true; }
            if (st.iActivityPercent >= 0 && st.iActivityPercent <= 100) {
                reading.gpuActivityPercent = static_cast<double>(st.iActivityPercent);
                gotAny = true;
            }
        }
        ADLOD6FanSpeedInfo fan{};
        if (impl_->od6Fan && impl_->od6Fan(impl_->ctx, adlIdx, &fan) == ADL_OK && fan.iFanSpeedPercent >= 0) {
            reading.fanSpeedPercent = static_cast<double>(fan.iFanSpeedPercent);
            gotAny = true;
        }
        int powerRaw = 0;
        if (impl_->od6Power && impl_->od6Power(impl_->ctx, adlIdx, 0, &powerRaw) == ADL_OK && powerRaw > 0) {
            reading.powerDrawWatts = static_cast<double>(powerRaw) / 256.0;
            gotAny = true;
        }
    }

    // Try Overdrive 5 (GCN 1.0 - Radeon R9 270X primary path!)
    if (!gotAny && impl_->od5Act) {
        if (impl_->od5Temp) {
            ADLTemperature temp{};
            temp.iSize = sizeof(ADLTemperature);
            if (impl_->od5Temp(impl_->ctx, adlIdx, 0, &temp) == ADL_OK && temp.iTemperature > 0) {
                reading.temperatureCelsius = static_cast<double>(temp.iTemperature) / 1000.0;
                gotAny = true;
            }
        }
        ADLPMActivity act{};
        act.iSize = sizeof(ADLPMActivity);
        if (impl_->od5Act(impl_->ctx, adlIdx, &act) == ADL_OK) {
            if (act.iEngineClock > 0) { reading.coreClockMHz = static_cast<uint32_t>(act.iEngineClock / 100); gotAny = true; }
            if (act.iMemoryClock > 0) { reading.memoryClockMHz = static_cast<uint32_t>(act.iMemoryClock / 100); gotAny = true; }
            if (act.iActivityPercent >= 0 && act.iActivityPercent <= 100) {
                reading.gpuActivityPercent = static_cast<double>(act.iActivityPercent);
                gotAny = true;
            }
        }
        if (impl_->od5Fan) {
            ADLFanSpeedValue fan{};
            fan.iSize = sizeof(ADLFanSpeedValue);
            fan.iSpeedType = ADL_DL_FANCTRL_SPEED_TYPE_PERCENT;
            if (impl_->od5Fan(impl_->ctx, adlIdx, 0, &fan) == ADL_OK && fan.iFanSpeed >= 0 && fan.iFanSpeed <= 100) {
                reading.fanSpeedPercent = static_cast<double>(fan.iFanSpeed);
                gotAny = true;
            }
        }
    }

    return gotAny ? std::optional<VendorSensorReading>(reading) : std::nullopt;
}

} // namespace cfr
