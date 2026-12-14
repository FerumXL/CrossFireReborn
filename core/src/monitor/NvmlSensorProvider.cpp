#include "cfr/monitor/NvmlSensorProvider.h"
#include "cfr/common/Logger.h"

#include <windows.h>

#include <cstdio>
#include <string>

namespace cfr {

namespace {

using nvmlReturn_t = int;
using nvmlDevice_t = void*;
constexpr nvmlReturn_t NVML_SUCCESS = 0;
constexpr int NVML_TEMPERATURE_GPU = 0;
constexpr int NVML_CLOCK_GRAPHICS = 0;
constexpr int NVML_CLOCK_MEM = 2;

struct nvmlUtilization_t {
    unsigned int gpu;
    unsigned int memory;
};

using PFN_nvmlInit_v2 = nvmlReturn_t (*)();
using PFN_nvmlShutdown = nvmlReturn_t (*)();
using PFN_nvmlDeviceGetHandleByPciBusId_v2 = nvmlReturn_t (*)(const char*, nvmlDevice_t*);
using PFN_nvmlDeviceGetHandleByIndex_v2 = nvmlReturn_t (*)(unsigned int, nvmlDevice_t*);
using PFN_nvmlDeviceGetTemperature = nvmlReturn_t (*)(nvmlDevice_t, int, unsigned int*);
using PFN_nvmlDeviceGetClockInfo = nvmlReturn_t (*)(nvmlDevice_t, int, unsigned int*);
using PFN_nvmlDeviceGetFanSpeed = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using PFN_nvmlDeviceGetPowerUsage = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using PFN_nvmlDeviceGetUtilizationRates = nvmlReturn_t (*)(nvmlDevice_t, nvmlUtilization_t*);

} // namespace

struct NvmlSensorProvider::Impl {
    HMODULE dll = nullptr;
    PFN_nvmlInit_v2 init = nullptr;
    PFN_nvmlShutdown shutdown = nullptr;
    PFN_nvmlDeviceGetHandleByPciBusId_v2 getByPci = nullptr;
    PFN_nvmlDeviceGetHandleByIndex_v2 getByIndex = nullptr;
    PFN_nvmlDeviceGetTemperature getTemp = nullptr;
    PFN_nvmlDeviceGetClockInfo getClock = nullptr;
    PFN_nvmlDeviceGetFanSpeed getFan = nullptr;
    PFN_nvmlDeviceGetPowerUsage getPower = nullptr;
    PFN_nvmlDeviceGetUtilizationRates getUtil = nullptr;
};

NvmlSensorProvider::NvmlSensorProvider() = default;

NvmlSensorProvider::~NvmlSensorProvider() {
    shutdown();
}

bool NvmlSensorProvider::initialize() {
    shutdown();
    HMODULE dll = LoadLibraryW(L"nvml.dll");
    if (!dll) {
        dll = LoadLibraryW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    }
    if (!dll) {
        return false;
    }

    auto* impl = new Impl();
    impl->dll = dll;
    impl->init = reinterpret_cast<PFN_nvmlInit_v2>(GetProcAddress(dll, "nvmlInit_v2"));
    impl->shutdown = reinterpret_cast<PFN_nvmlShutdown>(GetProcAddress(dll, "nvmlShutdown"));
    impl->getByPci = reinterpret_cast<PFN_nvmlDeviceGetHandleByPciBusId_v2>(GetProcAddress(dll, "nvmlDeviceGetHandleByPciBusId_v2"));
    impl->getByIndex = reinterpret_cast<PFN_nvmlDeviceGetHandleByIndex_v2>(GetProcAddress(dll, "nvmlDeviceGetHandleByIndex_v2"));
    impl->getTemp = reinterpret_cast<PFN_nvmlDeviceGetTemperature>(GetProcAddress(dll, "nvmlDeviceGetTemperature"));
    impl->getClock = reinterpret_cast<PFN_nvmlDeviceGetClockInfo>(GetProcAddress(dll, "nvmlDeviceGetClockInfo"));
    impl->getFan = reinterpret_cast<PFN_nvmlDeviceGetFanSpeed>(GetProcAddress(dll, "nvmlDeviceGetFanSpeed"));
    impl->getPower = reinterpret_cast<PFN_nvmlDeviceGetPowerUsage>(GetProcAddress(dll, "nvmlDeviceGetPowerUsage"));
    impl->getUtil = reinterpret_cast<PFN_nvmlDeviceGetUtilizationRates>(GetProcAddress(dll, "nvmlDeviceGetUtilizationRates"));

    if (!impl->init || !impl->shutdown || impl->init() != NVML_SUCCESS) {
        FreeLibrary(dll);
        delete impl;
        return false;
    }

    impl_ = impl;
    available_ = true;
    Logger::info("NvmlSensorProvider", "Initialized NVML sensor provider dynamically");
    return true;
}

void NvmlSensorProvider::shutdown() {
    if (impl_) {
        if (impl_->shutdown) {
            impl_->shutdown();
        }
        if (impl_->dll) {
            FreeLibrary(impl_->dll);
        }
        delete impl_;
        impl_ = nullptr;
    }
    available_ = false;
}

std::optional<VendorSensorReading> NvmlSensorProvider::queryGpu(const GpuInfo& gpu) const {
    if (!available_ || !impl_ || gpu.vendor != GpuVendor::NVIDIA) {
        return std::nullopt;
    }

    nvmlDevice_t dev = nullptr;
    if (impl_->getByPci && gpu.pcie.bus.has_value() && gpu.pcie.device.has_value()) {
        char pciBuf[32];
        std::snprintf(pciBuf, sizeof(pciBuf), "0000:%02X:%02X.0", *gpu.pcie.bus, *gpu.pcie.device);
        if (impl_->getByPci(pciBuf, &dev) != NVML_SUCCESS) {
            dev = nullptr;
        }
    }
    if (!dev && impl_->getByIndex) {
        if (impl_->getByIndex(0, &dev) != NVML_SUCCESS) {
            dev = nullptr;
        }
    }
    if (!dev) {
        return std::nullopt;
    }

    VendorSensorReading r;
    bool gotAny = false;
    unsigned int val = 0;

    if (impl_->getTemp && impl_->getTemp(dev, NVML_TEMPERATURE_GPU, &val) == NVML_SUCCESS) {
        r.temperatureCelsius = static_cast<double>(val);
        gotAny = true;
    }
    if (impl_->getClock && impl_->getClock(dev, NVML_CLOCK_GRAPHICS, &val) == NVML_SUCCESS) {
        r.coreClockMHz = val;
        gotAny = true;
    }
    if (impl_->getClock && impl_->getClock(dev, NVML_CLOCK_MEM, &val) == NVML_SUCCESS) {
        r.memoryClockMHz = val;
        gotAny = true;
    }
    if (impl_->getFan && impl_->getFan(dev, &val) == NVML_SUCCESS) {
        r.fanSpeedPercent = static_cast<double>(val);
        gotAny = true;
    }
    if (impl_->getPower && impl_->getPower(dev, &val) == NVML_SUCCESS) {
        r.powerDrawWatts = static_cast<double>(val) / 1000.0; // milliwatts -> Watts
        gotAny = true;
    }
    nvmlUtilization_t util{};
    if (impl_->getUtil && impl_->getUtil(dev, &util) == NVML_SUCCESS) {
        r.gpuActivityPercent = static_cast<double>(util.gpu);
        gotAny = true;
    }

    return gotAny ? std::optional<VendorSensorReading>(r) : std::nullopt;
}

} // namespace cfr
