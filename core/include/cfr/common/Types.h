#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace cfr {

using GpuId = uint32_t;
constexpr GpuId kInvalidGpuId = UINT32_MAX;
constexpr uint32_t kMaxSupportedGpus = 4;

struct AdapterLuid {
    uint32_t lowPart = 0;
    int32_t highPart = 0;

    bool operator==(const AdapterLuid& other) const = default;

    std::string toHexString() const;
};

enum class GpuVendor : uint32_t {
    Unknown = 0,
    AMD = 0x1002,
    NVIDIA = 0x10DE,
    Intel = 0x8086,
    Microsoft = 0x1414
};

enum class GpuRole {
    Unassigned = 0,
    Primary = 1,
    Secondary = 2,
    Auxiliary = 3
};

enum class DeviceState {
    Active = 0,
    Idle = 1,
    Removed = 2,
    Error = 3,
    Unavailable = 4
};

inline const char* toString(GpuVendor v) {
    switch (v) {
        case GpuVendor::AMD: return "AMD";
        case GpuVendor::NVIDIA: return "NVIDIA";
        case GpuVendor::Intel: return "Intel";
        case GpuVendor::Microsoft: return "Microsoft";
        default: return "Unknown";
    }
}

inline const char* toString(GpuRole r) {
    switch (r) {
        case GpuRole::Primary: return "Primary";
        case GpuRole::Secondary: return "Secondary";
        case GpuRole::Auxiliary: return "Auxiliary";
        default: return "Unassigned";
    }
}

inline const char* toString(DeviceState s) {
    switch (s) {
        case DeviceState::Active: return "Active";
        case DeviceState::Idle: return "Idle";
        case DeviceState::Removed: return "Removed";
        case DeviceState::Error: return "Error";
        default: return "Unavailable";
    }
}

} // namespace cfr
