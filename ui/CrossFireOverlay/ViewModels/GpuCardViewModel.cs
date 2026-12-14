using CommunityToolkit.Mvvm.ComponentModel;
using CrossFireControlCenter.Models;

namespace CrossFireControlCenter.ViewModels;

public partial class GpuCardViewModel : ObservableObject
{
    [ObservableProperty] private bool _isPresent;
    [ObservableProperty] private bool _isPrimary;
    [ObservableProperty] private bool _isIntegrated;
    [ObservableProperty] private bool _isTelemetryAvailable;
    [ObservableProperty] private uint _gpuId;
    [ObservableProperty] private string _slotBadge = "GPU 0 (Primary)";
    [ObservableProperty] private string _gpuName = "Видеокарта не обнаружена";
    [ObservableProperty] private string _subtitle = "Ожидание обнаружения GPU";
    [ObservableProperty] private double _usagePercent;
    [ObservableProperty] private string _usageDisplay = "N/A";
    [ObservableProperty] private string _temperatureDisplay = "N/A";
    [ObservableProperty] private string _coreClockDisplay = "N/A";
    [ObservableProperty] private string _memoryClockDisplay = "N/A";
    [ObservableProperty] private string _fanSpeedDisplay = "N/A";
    [ObservableProperty] private double _fanSpeedValue = -1;
    [ObservableProperty] private string _powerDrawDisplay = "N/A";
    [ObservableProperty] private double _vramPercent;
    [ObservableProperty] private string _memoryBarLabel = "VRAM";
    [ObservableProperty] private string _vramSummaryDisplay = "N/A";
    [ObservableProperty] private string _memoryDetailTooltip = "Данные о памяти недоступны";
    [ObservableProperty] private string _stateDisplay = "Недоступна";
    [ObservableProperty] private string _sensorProvider = "N/A";
    [ObservableProperty] private string _vulkanDisplay = "N/A";
    [ObservableProperty] private string _pcieDisplay = "N/A";

    public double VramFreePercent => Math.Clamp(100.0 - VramPercent, 0.0, 100.0);
    partial void OnVramPercentChanged(double value) => OnPropertyChanged(nameof(VramFreePercent));

    public GpuCardViewModel(bool isPrimary)
    {
        _isPrimary = isPrimary;
        _slotBadge = isPrimary ? "GPU 0 (Primary)" : "GPU 1 (Secondary)";
        if (!isPrimary)
        {
            _gpuName = "Вторая GPU не обнаружена";
            _subtitle = "Режим Single GPU — система работает с одной видеокартой";
        }
    }

    public void UpdateHardware(GpuInfoDto? info)
    {
        if (info is null)
        {
            IsPresent = false;
            IsIntegrated = false;
            IsTelemetryAvailable = false;
            GpuName = IsPrimary ? "Ведущая GPU не обнаружена" : "Вторая GPU не обнаружена";
            Subtitle = IsPrimary ? "Запустите Runtime для обнаружения адаптеров" : "Режим Single GPU — вспомогательная GPU отсутствует";
            UsagePercent = 0;
            UsageDisplay = "N/A";
            TemperatureDisplay = "N/A";
            CoreClockDisplay = "N/A";
            MemoryClockDisplay = "N/A";
            FanSpeedDisplay = "N/A";
            FanSpeedValue = -1;
            PowerDrawDisplay = "N/A";
            VramPercent = 0;
            MemoryBarLabel = "VRAM";
            VramSummaryDisplay = "N/A";
            MemoryDetailTooltip = "Видеоадаптер не обнаружен";
            StateDisplay = "Недоступна";
            SensorProvider = "N/A";
            VulkanDisplay = "N/A";
            PcieDisplay = "N/A";
            return;
        }

        IsPresent = true;
        IsIntegrated = info.IsIntegrated;
        GpuId = info.Id;
        SlotBadge = IsPrimary ? "GPU 0 (Primary)" : "GPU 1 (Secondary)";
        GpuName = info.Name;
        Subtitle = info.SubtitleDisplay;
        MemoryBarLabel = info.IsIntegrated ? "Shared" : "VRAM";
        VulkanDisplay = info.VulkanSummary;
        PcieDisplay = info.Pcie.LinkDisplay != "Недоступно"
            ? $"{info.Pcie.LinkDisplay} ({info.Pcie.BusLocationDisplay})"
            : info.Pcie.BusLocationDisplay;
    }

    public void UpdateTelemetry(GpuTelemetrySampleDto? sample)
    {
        if (!IsPresent) return;

        if (sample is null)
        {
            IsTelemetryAvailable = false;
            UsagePercent = 0;
            UsageDisplay = "N/A";
            TemperatureDisplay = "N/A";
            CoreClockDisplay = "N/A";
            MemoryClockDisplay = "N/A";
            FanSpeedDisplay = "N/A";
            FanSpeedValue = -1;
            PowerDrawDisplay = "N/A";
            VramPercent = 0;
            VramSummaryDisplay = "N/A";
            MemoryDetailTooltip = "Телеметрия временно недоступна";
            StateDisplay = "Нет телеметрии";
            return;
        }

        IsTelemetryAvailable = true;

        if (sample.GpuUsagePercent.HasValue)
        {
            UsagePercent = Math.Clamp(sample.GpuUsagePercent.Value, 0.0, 100.0);
            UsageDisplay = $"{Math.Round(UsagePercent):F0}%";
        }
        else
        {
            UsagePercent = 0;
            UsageDisplay = "N/A";
        }

        TemperatureDisplay = sample.TemperatureCelsius.HasValue
            ? $"{sample.TemperatureCelsius.Value:F0} °C"
            : "N/A";

        CoreClockDisplay = sample.CoreClockMHz.HasValue
            ? $"{sample.CoreClockMHz.Value} МГц"
            : "N/A";

        MemoryClockDisplay = sample.MemoryClockMHz.HasValue
            ? $"{sample.MemoryClockMHz.Value} МГц"
            : "N/A";

        FanSpeedDisplay = sample.FanSpeedPercent.HasValue
            ? $"{sample.FanSpeedPercent.Value:F0}%"
            : "N/A";

        FanSpeedValue = sample.FanSpeedPercent.HasValue ? sample.FanSpeedPercent.Value : -1;

        PowerDrawDisplay = sample.PowerDrawWatts.HasValue
            ? $"{sample.PowerDrawWatts.Value:F1} Вт"
            : "N/A";

        // Strictly separate Dedicated Physical VRAM vs Shared GPU Memory (System RAM)
        const double gb = 1024.0 * 1024.0 * 1024.0;
        double dedicatedTotalGb = sample.VramDedicatedTotalBytes / gb;
        double budgetGb = (sample.VramBudgetBytes > 0 ? sample.VramBudgetBytes : sample.VramDedicatedTotalBytes) / gb;
        double currentUsageGb = sample.VramUsageBytes / gb;
        double sharedUsageGb = sample.SharedMemoryUsageBytes / gb;
        double sharedBudgetGb = sample.SharedMemoryBudgetBytes / gb;

        if (IsIntegrated)
        {
            // Integrated GPU uses Shared System Memory — explicitly label as Shared, never pretend it's physical VRAM
            MemoryBarLabel = "Shared";
            double denom = budgetGb > 0 ? budgetGb : sharedBudgetGb;
            double used = currentUsageGb > 0 ? currentUsageGb : sharedUsageGb;
            double pct = denom > 0 ? Math.Clamp(used / denom * 100.0, 0.0, 100.0) : 0.0;
            VramPercent = pct;
            VramSummaryDisplay = denom > 0
                ? $"{used:F2} / {denom:F2} ГБ Shared ({pct:F0}%)"
                : "N/A";
            MemoryDetailTooltip =
                $"Тип пула: Shared GPU Memory (системная RAM)\n" +
                $"Текущее использование: {used:F2} ГБ\n" +
                $"Доступный бюджет ОС: {denom:F2} ГБ\n" +
                $"Dedicated (резерв iGPU): {sample.VramDedicatedTotalBytes / (1024.0 * 1024.0):F0} МБ";
        }
        else
        {
            // Discrete GPU physical Dedicated VRAM pool
            MemoryBarLabel = "VRAM";
            double denom = budgetGb > 0 ? budgetGb : dedicatedTotalGb;
            double pct = denom > 0 ? Math.Clamp(currentUsageGb / denom * 100.0, 0.0, 100.0) : 0.0;
            VramPercent = pct;
            VramSummaryDisplay = denom > 0
                ? $"{currentUsageGb:F2} / {denom:F2} ГБ ({pct:F0}%)"
                : "N/A";
            MemoryDetailTooltip =
                $"Тип пула: Dedicated Physical VRAM\n" +
                $"Физический объём: {dedicatedTotalGb:F2} ГБ\n" +
                $"Доступный бюджет ОС: {denom:F2} ГБ\n" +
                $"Текущее использование: {currentUsageGb:F2} ГБ\n" +
                $"Shared GPU Memory: {sharedUsageGb:F2} / {sharedBudgetGb:F2} ГБ";
        }

        StateDisplay = sample.State switch
        {
            "Active" => "Активна",
            "Idle" => "Простой",
            "Removed" => "Отключена",
            "Error" => "Ошибка",
            _ => "N/A"
        };
        SensorProvider = string.IsNullOrWhiteSpace(sample.SensorProvider) ? "DXGI+PDH" : sample.SensorProvider;
    }
}
