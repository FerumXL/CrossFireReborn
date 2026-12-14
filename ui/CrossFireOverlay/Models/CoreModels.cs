using System.Text.Json.Serialization;

namespace CrossFireControlCenter.Models;

public sealed class PcieInfoDto
{
    [JsonPropertyName("bus")] public uint? Bus { get; set; }
    [JsonPropertyName("device")] public uint? Device { get; set; }
    [JsonPropertyName("function")] public uint? Function { get; set; }
    [JsonPropertyName("currentLinkWidth")] public uint? CurrentLinkWidth { get; set; }
    [JsonPropertyName("currentLinkSpeedGen")] public uint? CurrentLinkSpeedGen { get; set; }
    [JsonPropertyName("maxLinkWidth")] public uint? MaxLinkWidth { get; set; }
    [JsonPropertyName("maxLinkSpeedGen")] public uint? MaxLinkSpeedGen { get; set; }
    [JsonPropertyName("pnpDeviceId")] public string PnpDeviceId { get; set; } = string.Empty;

    public string BusLocationDisplay =>
        Bus.HasValue && Device.HasValue
            ? $"Bus {Bus.Value}, Dev {Device.Value}, Fn {Function ?? 0}"
            : "Недоступно";

    public string LinkDisplay =>
        CurrentLinkSpeedGen.HasValue && CurrentLinkWidth.HasValue
            ? $"PCIe Gen{CurrentLinkSpeedGen.Value} x{CurrentLinkWidth.Value}"
            : "Недоступно";
}

public sealed class VulkanMemoryHeapDto
{
    [JsonPropertyName("heapIndex")] public uint HeapIndex { get; set; }
    [JsonPropertyName("sizeBytes")] public ulong SizeBytes { get; set; }
    [JsonPropertyName("deviceLocal")] public bool DeviceLocal { get; set; }
    [JsonPropertyName("multiInstance")] public bool MultiInstance { get; set; }
}

public sealed class VulkanDeviceCapsDto
{
    [JsonPropertyName("supported")] public bool Supported { get; set; }
    [JsonPropertyName("apiVersion")] public string ApiVersion { get; set; } = string.Empty;
    [JsonPropertyName("deviceType")] public string DeviceType { get; set; } = string.Empty;
    [JsonPropertyName("hasGraphicsQueue")] public bool HasGraphicsQueue { get; set; }
    [JsonPropertyName("hasComputeQueue")] public bool HasComputeQueue { get; set; }
    [JsonPropertyName("hasDedicatedTransferQueue")] public bool HasDedicatedTransferQueue { get; set; }
    [JsonPropertyName("graphicsQueueCount")] public uint GraphicsQueueCount { get; set; }
    [JsonPropertyName("computeQueueCount")] public uint ComputeQueueCount { get; set; }
    [JsonPropertyName("transferQueueCount")] public uint TransferQueueCount { get; set; }
    [JsonPropertyName("supportsHostVisibleDeviceLocal")] public bool SupportsHostVisibleDeviceLocal { get; set; }
    [JsonPropertyName("supportsHostCoherent")] public bool SupportsHostCoherent { get; set; }
    [JsonPropertyName("supportsExternalMemoryWin32")] public bool SupportsExternalMemoryWin32 { get; set; }
    [JsonPropertyName("supportsDeviceGroup")] public bool SupportsDeviceGroup { get; set; }
    [JsonPropertyName("memoryHeaps")] public List<VulkanMemoryHeapDto> MemoryHeaps { get; set; } = new();
    [JsonPropertyName("keyExtensions")] public List<string> KeyExtensions { get; set; } = new();
}

public sealed class MultiGpuCapsDto
{
    [JsonPropertyName("vulkanRuntimeAvailable")] public bool VulkanRuntimeAvailable { get; set; }
    [JsonPropertyName("vulkanPhysicalDeviceCount")] public uint VulkanPhysicalDeviceCount { get; set; }
    [JsonPropertyName("vulkanDeviceGroupCount")] public uint VulkanDeviceGroupCount { get; set; }
    [JsonPropertyName("hasMultiDeviceGroup")] public bool HasMultiDeviceGroup { get; set; }
    [JsonPropertyName("subsetAllocationSupported")] public bool SubsetAllocationSupported { get; set; }
    [JsonPropertyName("p2pLikelyAvailable")] public bool P2pLikelyAvailable { get; set; }
    [JsonPropertyName("p2pStatusReason")] public string P2pStatusReason { get; set; } = string.Empty;
    [JsonPropertyName("dxgiMultiAdapterDetected")] public bool DxgiMultiAdapterDetected { get; set; }
    [JsonPropertyName("d3d12Available")] public bool D3d12Available { get; set; }

    public string VulkanRuntimeDisplay => VulkanRuntimeAvailable ? "Доступен" : "Недоступен";
    public string D3d12Display => D3d12Available ? "Поддерживается" : "Недоступно";
}

public sealed class GpuInfoDto
{
    [JsonPropertyName("id")] public uint Id { get; set; }
    [JsonPropertyName("dxgiAdapterIndex")] public uint DxgiAdapterIndex { get; set; }
    [JsonPropertyName("luid")] public string Luid { get; set; } = string.Empty;
    [JsonPropertyName("name")] public string Name { get; set; } = string.Empty;
    [JsonPropertyName("vendor")] public string Vendor { get; set; } = string.Empty;
    [JsonPropertyName("vendorId")] public uint VendorId { get; set; }
    [JsonPropertyName("deviceId")] public uint DeviceId { get; set; }
    [JsonPropertyName("architecture")] public string Architecture { get; set; } = string.Empty;
    [JsonPropertyName("memoryType")] public string MemoryType { get; set; } = string.Empty;
    [JsonPropertyName("driverVersion")] public string DriverVersion { get; set; } = string.Empty;
    [JsonPropertyName("dedicatedVramBytes")] public ulong DedicatedVramBytes { get; set; }
    [JsonPropertyName("sharedSystemMemoryBytes")] public ulong SharedSystemMemoryBytes { get; set; }
    [JsonPropertyName("isIntegrated")] public bool IsIntegrated { get; set; }
    [JsonPropertyName("hasAttachedDisplay")] public bool HasAttachedDisplay { get; set; }
    [JsonPropertyName("attachedDisplayCount")] public uint AttachedDisplayCount { get; set; }
    [JsonPropertyName("role")] public string Role { get; set; } = string.Empty;
    [JsonPropertyName("state")] public string State { get; set; } = string.Empty;
    [JsonPropertyName("supportsDirectX12")] public bool SupportsDirectX12 { get; set; }
    [JsonPropertyName("notes")] public string Notes { get; set; } = string.Empty;
    [JsonPropertyName("pcie")] public PcieInfoDto Pcie { get; set; } = new();
    [JsonPropertyName("vulkan")] public VulkanDeviceCapsDto Vulkan { get; set; } = new();

    public string DedicatedVramDisplay =>
        DedicatedVramBytes >= 1024UL * 1024 * 1024
            ? $"{DedicatedVramBytes / (1024.0 * 1024.0 * 1024.0):F2} ГБ"
            : $"{DedicatedVramBytes / (1024.0 * 1024.0):F0} МБ";

    public string SubtitleDisplay
    {
        get
        {
            var shortMem = MemoryType switch
            {
                "Shared System RAM" => "Shared",
                "Недоступно" or "" => string.Empty,
                _ => MemoryType
            };
            var shortArch = Architecture.Replace(" (Kaby/Coffee Lake)", "");
            var memSuffix = string.IsNullOrWhiteSpace(shortMem) ? string.Empty : $" {shortMem}";
            return $"{Vendor}  |  {shortArch}  |  {DedicatedVramDisplay}{memSuffix}";
        }
    }

    public string VulkanSummary => Vulkan.Supported ? $"Vulkan {Vulkan.ApiVersion}" : "Недоступно";
    public string PciIdsDisplay => $"VEN_{VendorId:X4} & DEV_{DeviceId:X4}";
}

public sealed class GpuTelemetrySampleDto
{
    [JsonPropertyName("gpuId")] public uint GpuId { get; set; }
    [JsonPropertyName("luid")] public string Luid { get; set; } = string.Empty;
    [JsonPropertyName("state")] public string State { get; set; } = string.Empty;
    [JsonPropertyName("gpuUsagePercent")] public double? GpuUsagePercent { get; set; }
    [JsonPropertyName("vramUsageBytes")] public ulong VramUsageBytes { get; set; }
    [JsonPropertyName("vramBudgetBytes")] public ulong VramBudgetBytes { get; set; }
    [JsonPropertyName("vramDedicatedTotalBytes")] public ulong VramDedicatedTotalBytes { get; set; }
    [JsonPropertyName("sharedMemoryUsageBytes")] public ulong SharedMemoryUsageBytes { get; set; }
    [JsonPropertyName("sharedMemoryBudgetBytes")] public ulong SharedMemoryBudgetBytes { get; set; }
    [JsonPropertyName("temperatureCelsius")] public double? TemperatureCelsius { get; set; }
    [JsonPropertyName("coreClockMHz")] public uint? CoreClockMHz { get; set; }
    [JsonPropertyName("memoryClockMHz")] public uint? MemoryClockMHz { get; set; }
    [JsonPropertyName("fanSpeedPercent")] public double? FanSpeedPercent { get; set; }
    [JsonPropertyName("powerDrawWatts")] public double? PowerDrawWatts { get; set; }
    [JsonPropertyName("sensorProvider")] public string SensorProvider { get; set; } = string.Empty;
}

public sealed class TelemetrySnapshotDto
{
    [JsonPropertyName("timestampMs")] public ulong TimestampMs { get; set; }
    [JsonPropertyName("cpuUsagePercent")] public double? CpuUsagePercent { get; set; }
    [JsonPropertyName("systemRamUsedBytes")] public ulong SystemRamUsedBytes { get; set; }
    [JsonPropertyName("systemRamTotalBytes")] public ulong SystemRamTotalBytes { get; set; }
    [JsonPropertyName("gpus")] public List<GpuTelemetrySampleDto> Gpus { get; set; } = new();
}

public sealed class GpuMemoryPoolDto
{
    [JsonPropertyName("gpuId")] public uint GpuId { get; set; }
    [JsonPropertyName("gpuName")] public string GpuName { get; set; } = string.Empty;
    [JsonPropertyName("role")] public string Role { get; set; } = string.Empty;
    [JsonPropertyName("isIntegrated")] public bool IsIntegrated { get; set; }
    [JsonPropertyName("dedicatedTotalBytes")] public ulong DedicatedTotalBytes { get; set; }
    [JsonPropertyName("osAvailableBudgetBytes")] public ulong OsAvailableBudgetBytes { get; set; }
    [JsonPropertyName("osCurrentUsageBytes")] public ulong OsCurrentUsageBytes { get; set; }
    [JsonPropertyName("trackedActiveBytes")] public ulong TrackedActiveBytes { get; set; }
    [JsonPropertyName("trackedColdCacheBytes")] public ulong TrackedColdCacheBytes { get; set; }
    [JsonPropertyName("reservedHeadroomBytes")] public ulong ReservedHeadroomBytes { get; set; }
    [JsonPropertyName("vramPressure")] public double VramPressure { get; set; }

    public bool IsPrimary => string.Equals(Role, "Primary", StringComparison.OrdinalIgnoreCase);
    public string RoleBadge => IsPrimary ? $"GPU {GpuId} — Основная" : $"GPU {GpuId} — Вспомогательная";
    public string PoolTypeLabel => IsIntegrated
        ? "Общая системная память (встроенная графика — отдельный пул)"
        : "Выделенная физическая видеопамять (локальный пул)";

    public double UsageGb => OsCurrentUsageBytes / (1024.0 * 1024.0 * 1024.0);
    public double BudgetGb => OsAvailableBudgetBytes / (1024.0 * 1024.0 * 1024.0);
    public double DedicatedGb => DedicatedTotalBytes / (1024.0 * 1024.0 * 1024.0);
    public double TrackedActiveMb => TrackedActiveBytes / (1024.0 * 1024.0);
    public double TrackedColdMb => TrackedColdCacheBytes / (1024.0 * 1024.0);
    public double HeadroomMb => ReservedHeadroomBytes / (1024.0 * 1024.0);
    public double PressurePercent => Math.Clamp(VramPressure * 100.0, 0.0, 100.0);
    public string AccentHex => IsPrimary ? "#2583F5" : "#E83E58";
    public string PressureColorHex => PressurePercent >= 80.0 ? "#E83E58" : PressurePercent >= 60.0 ? "#E9AD45" : "#35C982";
    public string PressureHumanStatus => PressurePercent >= 80.0
        ? "Высокая"
        : PressurePercent >= 60.0
            ? "Повышена — идёт оптимизация"
            : "Норма";
}

public sealed class ResourceCatalogItemDto
{
    [JsonPropertyName("id")] public ulong Id { get; set; }
    [JsonPropertyName("name")] public string Name { get; set; } = string.Empty;
    [JsonPropertyName("kind")] public string Kind { get; set; } = string.Empty;
    [JsonPropertyName("format")] public string Format { get; set; } = string.Empty;
    [JsonPropertyName("sizeBytes")] public ulong SizeBytes { get; set; }
    [JsonPropertyName("mipLevels")] public uint MipLevels { get; set; }
    [JsonPropertyName("fallbackMipLevels")] public uint FallbackMipLevels { get; set; }
    [JsonPropertyName("fallbackResidentBytes")] public ulong FallbackResidentBytes { get; set; }
    [JsonPropertyName("assignedGpu")] public uint AssignedGpu { get; set; }
    [JsonPropertyName("sharedByBothGpus")] public bool SharedByBothGpus { get; set; }
    [JsonPropertyName("residency")] public string Residency { get; set; } = string.Empty;
    [JsonPropertyName("priority")] public string Priority { get; set; } = string.Empty;
    [JsonPropertyName("lastUsedFrame")] public ulong LastUsedFrame { get; set; }
    [JsonPropertyName("usageCount")] public ulong UsageCount { get; set; }
    [JsonPropertyName("migrationCount")] public ulong MigrationCount { get; set; }

    public string SizeDisplay =>
        SizeBytes >= 1024UL * 1024 * 1024
            ? $"{SizeBytes / (1024.0 * 1024.0 * 1024.0):F2} ГБ"
            : SizeBytes >= 1024UL * 1024
                ? $"{SizeBytes / (1024.0 * 1024.0):F1} МБ"
                : $"{SizeBytes / 1024.0:F0} КБ";

    public string AssignedGpuDisplay => SharedByBothGpus ? $"GPU {AssignedGpu} (Обе)" : $"GPU {AssignedGpu}";

    public string ResidencyDisplay => Residency switch
    {
        "ResidentPrimary" or "Resident (GPU 0)" => "На основной карте",
        "ResidentSecondary" or "Resident (GPU 1)" => "На второй карте",
        "MirroredBothGpus" or "Mirrored (GPU 0 + GPU 1)" => "На обеих картах",
        "EvictedToSystemRam" or "Evicted (System RAM)" => "Выгружено в ОЗУ",
        "Migrating" => "Переносится...",
        _ => Residency
    };

    public string ResidencyColorHex => Residency switch
    {
        "ResidentPrimary" or "Resident (GPU 0)" => "#35CFFF",
        "ResidentSecondary" or "Resident (GPU 1)" => "#E83E58",
        "MirroredBothGpus" or "Mirrored (GPU 0 + GPU 1)" => "#9657F5",
        "EvictedToSystemRam" or "Evicted (System RAM)" => "#E9AD45",
        "Migrating" => "#35C982",
        _ => "#929EAF"
    };

    public string PriorityDisplay => Priority switch
    {
        "CriticalCurrentFrame" => "Критичный (кадр)",
        "HighActive" => "Активный",
        "Normal" => "Обычный",
        "ColdCacheCandidate" => "Редкий кэш",
        _ => Priority
    };

    public string UsageMigrationDisplay => FallbackMipLevels > 0
        ? $"{UsageCount} / {MigrationCount} (mip:{FallbackMipLevels})"
        : $"{UsageCount} / {MigrationCount}";
}

public sealed class P2PProbeDto
{
    [JsonPropertyName("vulkanAvailable")] public bool VulkanAvailable { get; set; }
    [JsonPropertyName("p2pSupported")] public bool P2pSupported { get; set; }
    [JsonPropertyName("deviceGroupCount")] public uint DeviceGroupCount { get; set; }
    [JsonPropertyName("maxPeerDevicesInGroup")] public uint MaxPeerDevicesInGroup { get; set; }
    [JsonPropertyName("peerCopySrcSupported")] public bool PeerCopySrcSupported { get; set; }
    [JsonPropertyName("peerCopyDstSupported")] public bool PeerCopyDstSupported { get; set; }
    [JsonPropertyName("statusLabel")] public string StatusLabel { get; set; } = string.Empty;
    [JsonPropertyName("reason")] public string Reason { get; set; } = string.Empty;
    [JsonPropertyName("gpuPairDescription")] public string GpuPairDescription { get; set; } = string.Empty;

    public string HumanStatusBadge => P2pSupported
        ? "Прямой мост PCIe P2P поддерживается"
        : "Обмен через оперативную память (ОЗУ)";
}

public sealed class TransferStatusDto
{
    [JsonPropertyName("initialized")] public bool Initialized { get; set; }
    [JsonPropertyName("hasPrimaryDevice")] public bool HasPrimaryDevice { get; set; }
    [JsonPropertyName("hasSecondaryDevice")] public bool HasSecondaryDevice { get; set; }
    [JsonPropertyName("activeRoute")] public string ActiveRoute { get; set; } = string.Empty;
    [JsonPropertyName("routeDisplay")] public string RouteDisplay { get; set; } = string.Empty;
    [JsonPropertyName("primaryQueueType")] public string PrimaryQueueType { get; set; } = string.Empty;
    [JsonPropertyName("secondaryQueueType")] public string SecondaryQueueType { get; set; } = string.Empty;
    [JsonPropertyName("p2p")] public P2PProbeDto P2p { get; set; } = new();
    [JsonPropertyName("activeTransfers")] public ulong ActiveTransfers { get; set; }
    [JsonPropertyName("queuedTransfers")] public ulong QueuedTransfers { get; set; }
    [JsonPropertyName("completedTransfers")] public ulong CompletedTransfers { get; set; }
    [JsonPropertyName("failedTransfers")] public ulong FailedTransfers { get; set; }
    [JsonPropertyName("totalBytesTransferred")] public ulong TotalBytesTransferred { get; set; }
    [JsonPropertyName("transferBandwidthGBps")] public double TransferBandwidthGBps { get; set; }
    [JsonPropertyName("syncLatencyMs")] public double SyncLatencyMs { get; set; }
    [JsonPropertyName("hasMeasuredMetrics")] public bool HasMeasuredMetrics { get; set; }
    [JsonPropertyName("stagingBuffersAllocated")] public uint StagingBuffersAllocated { get; set; }
    [JsonPropertyName("stagingBytesAllocated")] public ulong StagingBytesAllocated { get; set; }

    public string TotalTransferredDisplay =>
        TotalBytesTransferred >= 1024UL * 1024 * 1024
            ? $"{TotalBytesTransferred / (1024.0 * 1024.0 * 1024.0):F2} ГБ"
            : $"{TotalBytesTransferred / (1024.0 * 1024.0):F1} МБ";
}

public sealed class TransferBenchmarkRowDto
{
    [JsonPropertyName("sizeMb")] public uint SizeMb { get; set; }
    [JsonPropertyName("readbackGBps")] public double ReadbackGBps { get; set; }
    [JsonPropertyName("uploadGBps")] public double UploadGBps { get; set; }
    [JsonPropertyName("roundtripGBps")] public double RoundtripGBps { get; set; }
    [JsonPropertyName("avgLatencyMs")] public double AvgLatencyMs { get; set; }
    [JsonPropertyName("p95LatencyMs")] public double P95LatencyMs { get; set; }
    [JsonPropertyName("routeLabel")] public string RouteLabel { get; set; } = string.Empty;
    [JsonPropertyName("verified")] public bool Verified { get; set; }

    public string SizeLabel => $"{SizeMb} МБ";
    public string ReadbackDisplay => $"{ReadbackGBps:F2} ГБ/с";
    public string UploadDisplay => $"{UploadGBps:F2} ГБ/с";
    public string RoundtripDisplay => $"{RoundtripGBps:F2} ГБ/с";
    public string AvgLatencyDisplay => $"{AvgLatencyMs:F2} мс";
    public string P95LatencyDisplay => $"{P95LatencyMs:F2} мс";
    public string VerifiedDisplay => Verified ? "OK" : "—";
    public double VisualBarPercent { get; set; }
}

public sealed class TransferBenchmarkReportDto
{
    [JsonPropertyName("running")] public bool Running { get; set; }
    [JsonPropertyName("completed")] public bool Completed { get; set; }
    [JsonPropertyName("progressPercent")] public int ProgressPercent { get; set; }
    [JsonPropertyName("hasDualGpu")] public bool HasDualGpu { get; set; }
    [JsonPropertyName("primaryGpuName")] public string PrimaryGpuName { get; set; } = string.Empty;
    [JsonPropertyName("secondaryGpuName")] public string SecondaryGpuName { get; set; } = string.Empty;
    [JsonPropertyName("routeUsed")] public string RouteUsed { get; set; } = string.Empty;
    [JsonPropertyName("peakBandwidthGBps")] public double PeakBandwidthGBps { get; set; }
    [JsonPropertyName("avgLatencyMs")] public double AvgLatencyMs { get; set; }
    [JsonPropertyName("p95LatencyMs")] public double P95LatencyMs { get; set; }
    [JsonPropertyName("userVerdict")] public string UserVerdict { get; set; } = string.Empty;
    [JsonPropertyName("errorMessage")] public string ErrorMessage { get; set; } = string.Empty;
    [JsonPropertyName("rows")] public List<TransferBenchmarkRowDto> Rows { get; set; } = new();
}

public sealed class StreamingMetricsDto
{
    [JsonPropertyName("activeStreams")] public uint ActiveStreams { get; set; }
    [JsonPropertyName("completedStreamIns")] public ulong CompletedStreamIns { get; set; }
    [JsonPropertyName("completedMipDemotions")] public ulong CompletedMipDemotions { get; set; }
    [JsonPropertyName("frameProtectionBlocks")] public ulong FrameProtectionBlocks { get; set; }
    [JsonPropertyName("hysteresisSuppressions")] public ulong HysteresisSuppressions { get; set; }
    [JsonPropertyName("activeMipFallbackResources")] public uint ActiveMipFallbackResources { get; set; }
    [JsonPropertyName("dynamicHeadroomBytes")] public ulong DynamicHeadroomBytes { get; set; }
    [JsonPropertyName("dynamicHeadroomPercent")] public double DynamicHeadroomPercent { get; set; }
    [JsonPropertyName("headroomSpikeActive")] public bool HeadroomSpikeActive { get; set; }
    [JsonPropertyName("highWatermarkPercent")] public double HighWatermarkPercent { get; set; }
    [JsonPropertyName("lowWatermarkPercent")] public double LowWatermarkPercent { get; set; }
    [JsonPropertyName("hysteresisState")] public string HysteresisState { get; set; } = "Норма (ожидание)";
    [JsonPropertyName("transferBudgetBytesPerFrame")] public ulong TransferBudgetBytesPerFrame { get; set; }
    [JsonPropertyName("lastTickFrame")] public ulong LastTickFrame { get; set; }

    public string DynamicHeadroomDisplay =>
        $"{DynamicHeadroomPercent:F1}% ({DynamicHeadroomBytes / (1024.0 * 1024.0):F0} МБ)";

    public string TransferBudgetDisplay =>
        $"{TransferBudgetBytesPerFrame / (1024.0 * 1024.0):F1} МБ/кадр";
}

public sealed class DualAssistStatusDto
{
    [JsonPropertyName("requestedProfile")] public string RequestedProfile { get; set; } = "Auto";
    [JsonPropertyName("effectiveMode")] public string EffectiveMode { get; set; } = "SingleGpu";
    [JsonPropertyName("effectiveModeDisplay")] public string EffectiveModeDisplay { get; set; } = "Single GPU";
    [JsonPropertyName("schedulerReason")] public string SchedulerReason { get; set; } = string.Empty;
    [JsonPropertyName("secondaryAvailable")] public bool SecondaryAvailable { get; set; }
    [JsonPropertyName("secondaryOverloaded")] public bool SecondaryOverloaded { get; set; }
    [JsonPropertyName("secondaryThermalThrottled")] public bool SecondaryThermalThrottled { get; set; }
    [JsonPropertyName("vramAssistActive")] public bool VramAssistActive { get; set; }
    [JsonPropertyName("computeAssistActive")] public bool ComputeAssistActive { get; set; }
    [JsonPropertyName("vramOffloadedCount")] public ulong VramOffloadedCount { get; set; }
    [JsonPropertyName("vramSavedOnPrimaryBytes")] public ulong VramSavedOnPrimaryBytes { get; set; }
    [JsonPropertyName("computeTasksDispatched")] public ulong ComputeTasksDispatched { get; set; }
    [JsonPropertyName("computeTasksOffloadedToSecondary")] public ulong ComputeTasksOffloadedToSecondary { get; set; }
    [JsonPropertyName("computeTasksKeptOnPrimary")] public ulong ComputeTasksKeptOnPrimary { get; set; }
    [JsonPropertyName("computeTimeSavedMs")] public double ComputeTimeSavedMs { get; set; }
    [JsonPropertyName("currentBusBandwidthGBps")] public double CurrentBusBandwidthGBps { get; set; }

    public string VramSavedDisplay =>
        VramSavedOnPrimaryBytes >= 1024UL * 1024 * 1024
            ? $"{VramSavedOnPrimaryBytes / (1024.0 * 1024.0 * 1024.0):F2} ГБ"
            : $"{VramSavedOnPrimaryBytes / (1024.0 * 1024.0):F1} МБ";

    public string ComputeTimeSavedDisplay => $"{ComputeTimeSavedMs:F2} мс";
}

public sealed class FrameMetricsDto
{
    [JsonPropertyName("running")] public bool Running { get; set; }
    [JsonPropertyName("dualGpuActive")] public bool DualGpuActive { get; set; }
    [JsonPropertyName("fsrEnabled")] public bool FsrEnabled { get; set; }
    [JsonPropertyName("activeRenderMode")] public string ActiveRenderMode { get; set; } = "Ожидание";
    [JsonPropertyName("fsrPresetName")] public string FsrPresetName { get; set; } = "Off";
    [JsonPropertyName("internalWidth")] public uint InternalWidth { get; set; }
    [JsonPropertyName("internalHeight")] public uint InternalHeight { get; set; }
    [JsonPropertyName("outputWidth")] public uint OutputWidth { get; set; }
    [JsonPropertyName("outputHeight")] public uint OutputHeight { get; set; }
    [JsonPropertyName("instantFps")] public double InstantFps { get; set; }
    [JsonPropertyName("avgFps")] public double AvgFps { get; set; }
    [JsonPropertyName("low1PercentFps")] public double Low1PercentFps { get; set; }
    [JsonPropertyName("low01PercentFps")] public double Low01PercentFps { get; set; }
    [JsonPropertyName("frameTimeMs")] public double FrameTimeMs { get; set; }
    [JsonPropertyName("gpu0RenderMs")] public double Gpu0RenderMs { get; set; }
    [JsonPropertyName("gpu1RenderMs")] public double Gpu1RenderMs { get; set; }
    [JsonPropertyName("transferAndComposeMs")] public double TransferAndComposeMs { get; set; }
    [JsonPropertyName("fsrMs")] public double FsrMs { get; set; }
    [JsonPropertyName("framesRendered")] public ulong FramesRendered { get; set; }

    public string ResolutionDisplay => Running && InternalWidth > 0
        ? $"{InternalWidth}×{InternalHeight} → {OutputWidth}×{OutputHeight}"
        : $"{OutputWidth}×{OutputHeight}";

    [JsonPropertyName("previewOpen")] public bool PreviewOpen { get; set; }
    [JsonPropertyName("splitCompare")] public bool SplitCompare { get; set; } = true;
}

public sealed class LayerMemPriorityDto
{
    [JsonPropertyName("active")] public bool Active { get; set; }
    [JsonPropertyName("highCount")] public ulong HighCount { get; set; }
    [JsonPropertyName("normalCount")] public ulong NormalCount { get; set; }
    [JsonPropertyName("lowCount")] public ulong LowCount { get; set; }
    [JsonPropertyName("highBytes")] public ulong HighBytes { get; set; }
    [JsonPropertyName("normalBytes")] public ulong NormalBytes { get; set; }
    [JsonPropertyName("lowBytes")] public ulong LowBytes { get; set; }
    [JsonPropertyName("gameProvided")] public ulong GameProvided { get; set; }
    [JsonPropertyName("injected")] public ulong Injected { get; set; }
}

public sealed class DualGpuMeasureDto
{
    [JsonPropertyName("running")] public bool Running { get; set; }
    [JsonPropertyName("finished")] public bool Finished { get; set; }
    [JsonPropertyName("ok")] public bool Ok { get; set; }
    [JsonPropertyName("progress")] public string Progress { get; set; } = string.Empty;
    [JsonPropertyName("error")] public string Error { get; set; } = string.Empty;
    [JsonPropertyName("gpu0Name")] public string Gpu0Name { get; set; } = string.Empty;
    [JsonPropertyName("gpu1Name")] public string Gpu1Name { get; set; } = string.Empty;
    [JsonPropertyName("hasGpu1")] public bool HasGpu1 { get; set; }
    [JsonPropertyName("gpu0HostToDeviceGBs")] public double Gpu0HostToDeviceGBs { get; set; }
    [JsonPropertyName("gpu0DeviceToHostGBs")] public double Gpu0DeviceToHostGBs { get; set; }
    [JsonPropertyName("gpu1HostToDeviceGBs")] public double Gpu1HostToDeviceGBs { get; set; }
    [JsonPropertyName("gpu1DeviceToHostGBs")] public double Gpu1DeviceToHostGBs { get; set; }
    [JsonPropertyName("frameTransferMs")] public double FrameTransferMs { get; set; }
    [JsonPropertyName("gpu0FrameMs")] public double Gpu0FrameMs { get; set; }
    [JsonPropertyName("gpu1FrameMs")] public double Gpu1FrameMs { get; set; }
    [JsonPropertyName("singleFps")] public double SingleFps { get; set; }
    [JsonPropertyName("afrFps")] public double AfrFps { get; set; }
    [JsonPropertyName("scalingPct")] public double ScalingPct { get; set; }
    [JsonPropertyName("theoreticalMaxPct")] public double TheoreticalMaxPct { get; set; }
    [JsonPropertyName("goalReached")] public bool GoalReached { get; set; }
    [JsonPropertyName("splitRan")] public bool SplitRan { get; set; }
    [JsonPropertyName("splitError")] public string SplitError { get; set; } = string.Empty;
    [JsonPropertyName("splitTexGpu0MB")] public double SplitTexGpu0MB { get; set; }
    [JsonPropertyName("splitTexGpu1MB")] public double SplitTexGpu1MB { get; set; }
    [JsonPropertyName("splitTexSingleMB")] public double SplitTexSingleMB { get; set; }
    [JsonPropertyName("splitFrameMs")] public double SplitFrameMs { get; set; }
    [JsonPropertyName("splitSingleMs")] public double SplitSingleMs { get; set; }
    [JsonPropertyName("splitTransferMs")] public double SplitTransferMs { get; set; }
    [JsonPropertyName("splitGainPct")] public double SplitGainPct { get; set; }
    [JsonPropertyName("verdict")] public string Verdict { get; set; } = string.Empty;
    [JsonPropertyName("reportJsonPath")] public string ReportJsonPath { get; set; } = string.Empty;
    [JsonPropertyName("reportMarkdownPath")] public string ReportMarkdownPath { get; set; } = string.Empty;
}

public sealed class LayerTextureTrimDto
{
    [JsonPropertyName("quality")] public int Quality { get; set; }
    [JsonPropertyName("thresholdPct")] public uint ThresholdPct { get; set; } = 85;
    [JsonPropertyName("images")] public ulong Images { get; set; }
    [JsonPropertyName("savedBytes")] public ulong SavedBytes { get; set; }
    [JsonPropertyName("deviceLocalBytes")] public ulong DeviceLocalBytes { get; set; }
}

public sealed class GameFpsMetricsDto
{
    [JsonPropertyName("active")] public bool Active { get; set; }
    [JsonPropertyName("pid")] public uint Pid { get; set; }
    [JsonPropertyName("gameName")] public string GameName { get; set; } = string.Empty;
    [JsonPropertyName("exeName")] public string ExeName { get; set; } = string.Empty;
    [JsonPropertyName("detectedApi")] public string DetectedApi { get; set; } = "Unknown";
    [JsonPropertyName("etwActive")] public bool EtwActive { get; set; }
    [JsonPropertyName("etwAccessDenied")] public bool EtwAccessDenied { get; set; }
    [JsonPropertyName("layerConnected")] public bool LayerConnected { get; set; }
    [JsonPropertyName("layerFsrActive")] public bool LayerFsrActive { get; set; }
    [JsonPropertyName("layerWidth")] public uint LayerWidth { get; set; }
    [JsonPropertyName("layerHeight")] public uint LayerHeight { get; set; }
    [JsonPropertyName("layerActiveGpuCount")] public uint LayerActiveGpuCount { get; set; } = 1;
    [JsonPropertyName("layerStrategy")] public string LayerStrategy { get; set; } = "Single GPU";
    [JsonPropertyName("layerVramGpu0Bytes")] public ulong LayerVramGpu0Bytes { get; set; }
    [JsonPropertyName("layerVramGpu1Bytes")] public ulong LayerVramGpu1Bytes { get; set; }
    [JsonPropertyName("layerOffloadedCount")] public uint LayerOffloadedCount { get; set; }
    [JsonPropertyName("layerMemPriority")] public LayerMemPriorityDto? LayerMemPriority { get; set; }
    [JsonPropertyName("layerTextureTrim")] public LayerTextureTrimDto? LayerTextureTrim { get; set; }
    [JsonPropertyName("activeProvider")] public string ActiveProvider { get; set; } = "None";
    [JsonPropertyName("statusMessage")] public string StatusMessage { get; set; } = string.Empty;
    [JsonPropertyName("instantFps")] public double InstantFps { get; set; }
    [JsonPropertyName("avgFps")] public double AvgFps { get; set; }
    [JsonPropertyName("low1PercentFps")] public double Low1PercentFps { get; set; }
    [JsonPropertyName("low01PercentFps")] public double Low01PercentFps { get; set; }
    [JsonPropertyName("frameTimeMs")] public double FrameTimeMs { get; set; }
    [JsonPropertyName("framesCaptured")] public ulong FramesCaptured { get; set; }
}

public sealed class RenderBenchmarkRowDto
{
    [JsonPropertyName("modeName")] public string ModeName { get; set; } = string.Empty;
    [JsonPropertyName("internalRes")] public string InternalRes { get; set; } = string.Empty;
    [JsonPropertyName("outputRes")] public string OutputRes { get; set; } = string.Empty;
    [JsonPropertyName("avgFps")] public double AvgFps { get; set; }
    [JsonPropertyName("low1PercentFps")] public double Low1PercentFps { get; set; }
    [JsonPropertyName("low01PercentFps")] public double Low01PercentFps { get; set; }
    [JsonPropertyName("avgFrameTimeMs")] public double AvgFrameTimeMs { get; set; }
    [JsonPropertyName("transferCostMs")] public double TransferCostMs { get; set; }
    [JsonPropertyName("fpsGainPercent")] public double FpsGainPercent { get; set; }

    public string AvgFpsDisplay => $"{AvgFps:F1}";
    public string Low1Display => $"{Low1PercentFps:F1}";
    public string Low01Display => $"{Low01PercentFps:F1}";
    public string FrameTimeDisplay => $"{AvgFrameTimeMs:F2} мс";
    public string TransferDisplay => TransferCostMs > 0.01 ? $"{TransferCostMs:F2} мс" : "—";
    public string GainDisplay => Math.Abs(FpsGainPercent) < 0.05 ? "База" : $"{(FpsGainPercent >= 0 ? "+" : "")}{FpsGainPercent:F1}%";
}

public sealed class RenderBenchmarkReportDto
{
    [JsonPropertyName("running")] public bool Running { get; set; }
    [JsonPropertyName("completed")] public bool Completed { get; set; }
    [JsonPropertyName("progressPercent")] public int ProgressPercent { get; set; }
    [JsonPropertyName("hasDualGpu")] public bool HasDualGpu { get; set; }
    [JsonPropertyName("outputRes")] public string OutputRes { get; set; } = "1920x1080";
    [JsonPropertyName("summaryVerdict")] public string SummaryVerdict { get; set; } = string.Empty;
    [JsonPropertyName("errorMessage")] public string ErrorMessage { get; set; } = string.Empty;
    [JsonPropertyName("rows")] public List<RenderBenchmarkRowDto> Rows { get; set; } = new();
}

public sealed class DiagnosticsStageDto
{
    [JsonPropertyName("passed")] public bool Passed { get; set; }
    [JsonPropertyName("summary")] public string Summary { get; set; } = string.Empty;

    public string BadgeText => Passed ? "PASS" : "—";
    public string BadgeColorHex => Passed ? "#35C982" : "#929EAF";
}

public sealed class DiagnosticsReportDto
{
    [JsonPropertyName("running")] public bool Running { get; set; }
    [JsonPropertyName("completed")] public bool Completed { get; set; }
    [JsonPropertyName("allPassed")] public bool AllPassed { get; set; }
    [JsonPropertyName("progressPercent")] public int ProgressPercent { get; set; }
    [JsonPropertyName("currentStage")] public string CurrentStage { get; set; } = "Готов к проверке";
    [JsonPropertyName("stress")] public DiagnosticsStageDto Stress { get; set; } = new();
    [JsonPropertyName("leaks")] public DiagnosticsStageDto Leaks { get; set; } = new();
    [JsonPropertyName("soak")] public DiagnosticsStageDto Soak { get; set; } = new();
    [JsonPropertyName("comparison")] public RenderBenchmarkReportDto Comparison { get; set; } = new();
    [JsonPropertyName("reportJsonPath")] public string ReportJsonPath { get; set; } = string.Empty;
    [JsonPropertyName("reportMarkdownPath")] public string ReportMarkdownPath { get; set; } = string.Empty;
    [JsonPropertyName("finalVerdict")] public string FinalVerdict { get; set; } = string.Empty;
}

public sealed class SchedulerDecisionDto
{
    [JsonPropertyName("requestedStrategy")] public string RequestedStrategy { get; set; } = "Auto";
    [JsonPropertyName("activeStrategy")] public string ActiveStrategy { get; set; } = "SingleGpu";
    [JsonPropertyName("activeStrategyDisplay")] public string ActiveStrategyDisplay { get; set; } = "Авто → Single GPU";
    [JsonPropertyName("afrRatioLabel")] public string AfrRatioLabel { get; set; } = "N/A";
    [JsonPropertyName("temporalPolicy")] public string TemporalPolicy { get; set; } = "Independent";
    [JsonPropertyName("computePressure")] public double ComputePressure { get; set; }
    [JsonPropertyName("vramPressure")] public double VramPressure { get; set; }
    [JsonPropertyName("transferPressure")] public double TransferPressure { get; set; }
    [JsonPropertyName("secondaryAvailable")] public bool SecondaryAvailable { get; set; }
    [JsonPropertyName("gpu0EmaMs")] public double Gpu0EmaMs { get; set; }
    [JsonPropertyName("gpu1EffectiveEmaMs")] public double Gpu1EffectiveEmaMs { get; set; }
    [JsonPropertyName("pacedPresentIntervalMs")] public double PacedPresentIntervalMs { get; set; }
    [JsonPropertyName("switchCount")] public ulong SwitchCount { get; set; }
    [JsonPropertyName("trialPhase")] public string TrialPhase { get; set; } = "Disabled";
    [JsonPropertyName("trialSummary")] public string TrialSummary { get; set; } = string.Empty;
    [JsonPropertyName("trialBaselineFps")] public double TrialBaselineFps { get; set; }
    [JsonPropertyName("trialCandidateFps")] public double TrialCandidateFps { get; set; }
    [JsonPropertyName("trialGainPct")] public double TrialGainPct { get; set; }
    [JsonPropertyName("trialCount")] public ulong TrialCount { get; set; }
    [JsonPropertyName("trialRollbacks")] public ulong TrialRollbacks { get; set; }
    [JsonPropertyName("reason")] public string Reason { get; set; } = string.Empty;

    public double ComputePressurePct => Math.Clamp(ComputePressure * 100.0, 0.0, 100.0);
    public double VramPressurePct => Math.Clamp(VramPressure * 100.0, 0.0, 100.0);
    public double TransferPressurePct => Math.Clamp(TransferPressure * 100.0, 0.0, 100.0);
}

public sealed class VramSummaryDto
{
    [JsonPropertyName("pools")] public List<GpuMemoryPoolDto> Pools { get; set; } = new();
    [JsonPropertyName("coldCacheTargetMaxBytes")] public ulong ColdCacheTargetMaxBytes { get; set; }
    [JsonPropertyName("coldCacheCurrentBytes")] public ulong ColdCacheCurrentBytes { get; set; }
    [JsonPropertyName("coldCacheAdaptiveBudgetBytes")] public ulong ColdCacheAdaptiveBudgetBytes { get; set; }
    [JsonPropertyName("totalRegisteredResources")] public int TotalRegisteredResources { get; set; }
    [JsonPropertyName("uniqueResources")] public int UniqueResources { get; set; }
    [JsonPropertyName("duplicatedResources")] public int DuplicatedResources { get; set; }
    [JsonPropertyName("localResidentResources")] public int LocalResidentResources { get; set; }
    [JsonPropertyName("evictedResources")] public int EvictedResources { get; set; }
    [JsonPropertyName("totalMigrations")] public ulong TotalMigrations { get; set; }
    [JsonPropertyName("totalEvictions")] public ulong TotalEvictions { get; set; }
    [JsonPropertyName("currentFrame")] public ulong CurrentFrame { get; set; }
    [JsonPropertyName("placementPolicy")] public string PlacementPolicy { get; set; } = string.Empty;
}

public sealed class CoreLogEntryDto
{
    [JsonPropertyName("seq")] public ulong Seq { get; set; }
    [JsonPropertyName("timestamp")] public string Timestamp { get; set; } = string.Empty;
    [JsonPropertyName("level")] public string Level { get; set; } = string.Empty;
    [JsonPropertyName("source")] public string Source { get; set; } = string.Empty;
    [JsonPropertyName("message")] public string Message { get; set; } = string.Empty;
}

public sealed class AppSettingsModel
{
    public int PollingIntervalMs { get; set; } = 1000;
    public string LogLevel { get; set; } = "info";
    public bool AutoStartRuntime { get; set; } = true;
    public string ActiveProfile { get; set; } = "Авто (рекомендуется)";
    public int ColdCacheMaxMb { get; set; } = 1024;
    public int VramPressureThresholdPercent { get; set; } = 74;
    public bool FrameProtectionEnabled { get; set; } = true;
    public bool HysteresisEnabled { get; set; } = true;
    public bool ShowToastNotifications { get; set; } = true;
    public bool AutoDetectAnyGame { get; set; } = true;
    public bool AutoAddDetectedGamesToLibrary { get; set; } = false;
    public bool MinimizeToTrayOnClose { get; set; } = true;
    public uint? PreferredPrimaryGpuId { get; set; }
    public uint? PreferredSecondaryGpuId { get; set; }
    /// <summary>0 = Off, 1 = Soft (drop 1 top mip of big textures), 2 = Strong (drop 2). Applies only under VRAM pressure.</summary>
    public int TextureQuality { get; set; } = 0;
    public int TextureTrimThresholdPercent { get; set; } = 85;
}

public sealed class GameProfileModel
{
    public long Id { get; set; }
    public string Name { get; set; } = string.Empty;
    public string ExecutablePath { get; set; } = string.Empty;
    public string AssistMode { get; set; } = "Авто (Фаза 5)";
    public bool FsrEnabled { get; set; }
    public int RcasSharpnessPercent { get; set; } = 75;
    public string TargetResolution { get; set; } = "Нативное";
    public string Notes { get; set; } = string.Empty;

    public string FsrRcasDisplay => FsrEnabled ? $"FSR 1 (RCAS {RcasSharpnessPercent}%)" : "Выкл";
}
