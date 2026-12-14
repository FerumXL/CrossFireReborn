# CrossFire Reborn — Phase 1 Architecture & Hardware Notes

## 1. Overview
CrossFire Reborn consists of two decoupled processes communicating over a Windows Named Pipe (`\\.\pipe\CrossFireRebornCore`) using newline-delimited UTF-8 JSON:

1. **`CrossFireCore.exe` (C++20)** — Native GPU discovery, Vulkan probing, live telemetry polling, VRAM Manager foundation, and rotating `spdlog` logging.
2. **`CrossFireControlCenter.exe` (C#, .NET 8, WPF, MVVM, SQLite)** — Control Center UI reproducing the provided design, managing runtime lifecycle, persisting profiles/settings in SQLite, and visualizing live telemetry.

## 2. Target Hardware Constraints (AMD Radeon R9 270X — GCN 1.0)
- **Driver branch**: Legacy Adrenalin 21.5.2 / 22.6.1.
- **Vulkan**: Supported up to Vulkan 1.2 (never require Vulkan 1.3+). `VulkanProbe` dynamically loads `vulkan-1.dll` and requests Vulkan 1.1 (or 1.0 fallback).
- **Sensors**: AMD ADLX does not support GCN 1.0. `AdlSensorProvider` dynamically loads `atiadlxx.dll` (ADL2) with an OverdriveN → Overdrive6 → **Overdrive5** fallback chain (Overdrive5 is the native telemetry interface on GCN 1.0 Pitcairn/Curacao).
- **VRAM Usage & Budget**: Queried directly via `IDXGIAdapter3::QueryVideoMemoryInfo` (`DXGI_MEMORY_SEGMENT_GROUP_LOCAL` and `NON_LOCAL`), independent of vendor drivers.
- **Per-GPU Utilization**: Queried via Windows PDH (`PdhAddEnglishCounterW("\\GPU Engine(*)\\Utilization Percentage")`), matching by Adapter LUID so localized Windows 10 (including Russian) works without external kernel drivers.
- **Multi-GPU & P2P**: Consumer Intel i5-7500 platforms with dual R9 270X typically do not expose PCIe P2P via `VK_KHR_device_group`. `VulkanProbe` verifies `vkEnumeratePhysicalDeviceGroups` honestly; Phase 3 will default to asynchronous Staging via System RAM (`HOST_VISIBLE`) unless verified P2P proves faster.

## 3. VRAM Management Principle
CrossFire Reborn **never** pretends to merge two physical VRAM pools into a single address space. `IVramManager` / `BasicVramManager` tracks independent per-GPU physical pools (`GpuMemoryPoolState`) under the **Local-first** rule, plus an adaptive Cold Texture Cache ceiling (0..1 GB across both GPUs) that shrinks dynamically as VRAM pressure rises.
