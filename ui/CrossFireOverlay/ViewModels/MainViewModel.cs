using System.Collections.ObjectModel;
using System.IO;
using System.Windows;
using System.Windows.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using CrossFireControlCenter.Models;
using CrossFireControlCenter.Services;
using Microsoft.Win32;
using System.Windows.Media;

namespace CrossFireControlCenter.ViewModels;

public sealed class TelemetryPoint
{
    public double Gpu0 { get; init; }
    public double Gpu1 { get; init; }
    public double Cpu { get; init; }
}

public partial class MainViewModel : ObservableObject, IDisposable
{
    private readonly DatabaseService _db;
    private readonly CoreIpcClient _ipc;
    private readonly DispatcherTimer _pollTimer;
    private ulong _lastLogSeq;
    private bool _pollInFlight;
    private bool _highTempNotified;
    private bool _isLoadingSettings;

    public NotificationService Notifications { get; } = new();

    public string AppVersion => "v0.1.0 (Alpha)";
    public string DatabasePath => _db.DatabasePath;

    // Navigation
    [ObservableProperty] private string _currentPage = "Overview";

    // Never duplicate Toast on Overview (Overview already has the top-right status/notification banner!)
    public bool ShowGlobalToastOverlay => Notifications.IsToastVisible && CurrentPage != "Overview";

    partial void OnCurrentPageChanged(string value) => OnPropertyChanged(nameof(ShowGlobalToastOverlay));

    // Colour of the runtime status dot / text in the overlay (Active, Starting, Error, Stopped)
    public Brush RuntimeStateBrush => RuntimeStateKey switch
    {
        "Active" => new SolidColorBrush(Color.FromRgb(0x34, 0xD3, 0x99)),
        "Starting" => new SolidColorBrush(Color.FromRgb(0x38, 0xBD, 0xF8)),
        "Error" => new SolidColorBrush(Color.FromRgb(0xEF, 0x44, 0x44)),
        _ => new SolidColorBrush(Color.FromRgb(0xF5, 0x9E, 0x0B))
    };
    partial void OnRuntimeStateKeyChanged(string value) => OnPropertyChanged(nameof(RuntimeStateBrush));

    // Runtime & Status Bar (Explicit UI States: Stopped, Starting, Active, Error)
    [ObservableProperty] private string _trialText = "Проба режимов: выключена — второй карты нет или многокарточный режим не включён (CFR_EXPERIMENTAL_MULTI_GPU=1)";
    private ulong _lastTrialCountSeen;
    private string _lastTrialTime = "ещё не было";
    [ObservableProperty] private bool _isDualMeasureRunning;
    [ObservableProperty] private string _dualMeasureText = "Замер ещё не запускался. Нужна пара видеокарт; на одной карте измеряется только пропускная способность.";
    [ObservableProperty] private string _dualMeasureReportPath = string.Empty;
    [ObservableProperty] private int _textureQualityIndex;
    [ObservableProperty] private int _textureTrimThresholdPercent = 85;
    [ObservableProperty] private string _textureTrimText = "Качество текстур: выключено — слой ничего не меняет";
    public ObservableCollection<string> TextureQualityOptions { get; } = new() { "Выкл (по умолчанию)", "Мягко (−1 уровень mip у больших текстур)", "Сильно (−2 уровня mip)" };
    [ObservableProperty] private string _memPriorityText = "Игра не запущена — приоритеты памяти не измеряются";
    [ObservableProperty] private bool _isRuntimeActive;
    [ObservableProperty] private bool _isBusy;
    [ObservableProperty] private bool _isStartingRuntime;
    [ObservableProperty] private bool _isStoppingRuntime;
    [ObservableProperty] private bool _isGameRunning;
    [ObservableProperty] private string _runtimeStateKey = "Stopped";
    [ObservableProperty] private string _runtimeStatusText = "Остановлен";
    [ObservableProperty] private string _startButtonLabel = "Запустить Runtime";
    [ObservableProperty] private string _stopButtonLabel = "Остановить Runtime";
    [ObservableProperty] private string _runtimeBannerTitle = "Runtime остановлен";
    [ObservableProperty] private string _runtimeBannerSubtitle = "Нажмите «Запустить Runtime» для подключения к C++ ядру";
    [ObservableProperty] private string _renderModeHeader = "GPU Detection";
    [ObservableProperty] private string _renderModeCardTitle = "GPU Detection";
    [ObservableProperty] private string _renderModeCardSubtitle = "Ожидание запуска мониторинга адаптеров";
    [ObservableProperty] private string _gpuCountBadge = "0 / 0";
    [ObservableProperty] private string _apiSummary = "DXGI / Vulkan";
    [ObservableProperty] private string _activeGameDisplay = "Не запущена";
    [ObservableProperty] private string _transferStatusDisplay = "Ожидание...";
    [ObservableProperty] private string _syncLatencyDisplay = "N/A";
    [ObservableProperty] private string _syncRouteSubtitle = "Задержка обмена между GPU";
    [ObservableProperty] private string _memoryPoolsBottomSummary = "Dedicated: N/A";
    [ObservableProperty] private string _totalVramSummary = "Dedicated: N/A";
    [ObservableProperty] private string _statusBannerError = string.Empty;
    [ObservableProperty] private string _systemRamSummary = "N/A";
    [ObservableProperty] private double _cpuUsagePercent;
    [ObservableProperty] private string _cpuUsageDisplay = "0%";

    // Workload split bar (honest real 0..100% capacity scale: GPU0 + GPU1 + Idle track!)
    [ObservableProperty] private double _gpu0LoadShare = 0.0;
    [ObservableProperty] private double _gpu1LoadShare = 0.0;
    [ObservableProperty] private double _idleLoadShare = 100.0;
    [ObservableProperty] private string _gpu0ShareLabel = "GPU 0: 0%";
    [ObservableProperty] private string _gpu1ShareLabel = "GPU 1: N/A";

    // Active Adaptive Multi-GPU Scheduler profile (Auto + all manual strategies)
    public ObservableCollection<string> AvailableProfiles { get; } = new()
    {
        "Авто (Адаптивный планировщик)",
        "Performance: Adaptive AFR",
        "Classic AFR (1:1)",
        "Capacity (VRAM + Compute)",
        "Hybrid (AFR + Compute)",
        "VRAM Assist",
        "Compute Assist",
        "Single GPU"
    };

    [ObservableProperty] private string _selectedActiveProfile = "Авто (Адаптивный планировщик)";
    [ObservableProperty] private string _activeProfileDescription = "Адаптивный планировщик оценивает 3 давления (Compute / VRAM / Transfer) и автоматически выбирает Adaptive AFR, Capacity Mode, Hybrid или Single GPU с гистерезисом.";

    // Dual GPU cards on Overview
    public GpuCardViewModel PrimaryGpuCard { get; } = new(isPrimary: true);
    public GpuCardViewModel SecondaryGpuCard { get; } = new(isPrimary: false);

    // Hardware & VRAM collections
    public ObservableCollection<GpuInfoDto> DetectedGpus { get; } = new();
    public ObservableCollection<GpuMemoryPoolDto> VramPools { get; } = new();
    public ObservableCollection<ResourceCatalogItemDto> VramResources { get; } = new();
    public ObservableCollection<ResourceCatalogItemDto> FilteredVramResources { get; } = new();
    public ObservableCollection<CoreLogEntryDto> Logs { get; } = new();
    public ObservableCollection<GameProfileModel> GameProfiles { get; } = new();

    public ObservableCollection<string> VramGpuFilterOptions { get; } = new() { "Все GPU", "GPU 0", "GPU 1" };
    public ObservableCollection<string> VramStateFilterOptions { get; } = new()
    {
        "Все состояния",
        "На основной карте",
        "На второй карте",
        "На обеих картах",
        "Выгружено в ОЗУ",
        "Переносится..."
    };

    // Phase 3 Transfer Engine + Phase 4 Streaming + Phase 5 Dual Assist + Phase 6 Render & FSR 1 state
    public ObservableCollection<TransferBenchmarkRowDto> BenchmarkRows { get; } = new();
    public ObservableCollection<RenderBenchmarkRowDto> RenderBenchmarkRows { get; } = new();
    public ObservableCollection<double> FpsHistory { get; } = new();
    public ObservableCollection<string> RenderModeOptions { get; } = new()
    {
        "Single GPU",
        "Adaptive AFR (Paced)",
        "Classic AFR (1:1)",
        "Capacity Mode (VRAM + FSR)",
        "Dual Render (Composite)"
    };
    public ObservableCollection<string> FsrPresetOptions { get; } = new() { "Off", "Ultra Quality", "Quality", "Balanced", "Performance" };
    public ObservableCollection<string> RenderResolutionOptions { get; } = new() { "1280x720", "1920x1080", "2560x1440" };

    [ObservableProperty] private TransferStatusDto? _transferStatus;
    [ObservableProperty] private StreamingMetricsDto? _streamingMetrics;
    [ObservableProperty] private DualAssistStatusDto? _dualAssistStatus;
    [ObservableProperty] private SchedulerDecisionDto? _schedulerDecision;
    [ObservableProperty] private FrameMetricsDto? _renderMetrics;
    [ObservableProperty] private string _computeAssistTestFeedback = "Нажмите кнопку, чтобы проверить вынесение фоновой вычислительной задачи на GPU 1 через GpuScheduler.";

    // Live FPS card display properties (Overview)
    [ObservableProperty] private string _instantFpsDisplay = "Н/Д";
    [ObservableProperty] private string _avgFpsDisplay = "Н/Д";
    [ObservableProperty] private string _low1FpsDisplay = "Н/Д";
    [ObservableProperty] private string _low01FpsDisplay = "Н/Д";

    // Phase 6 Test Renderer & FSR 1 controls (Performance Lab)
    [ObservableProperty] private bool _isTestRenderRunning;
    [ObservableProperty] private string _testRenderButtonText = "Запустить тестовый рендер";
    [ObservableProperty] private bool _isPreviewWindowOpen;
    [ObservableProperty] private string _previewWindowButtonText = "Открыть 3D-предпросмотр";
    [ObservableProperty] private bool _isSplitCompareEnabled = true;

    // External Game Auto-Detect (GameMonitor) & ETW Present FPS state
    [ObservableProperty] private bool _etwAccessDeniedNoticeVisible;
    [ObservableProperty] private string _fpsWaitingTitle = "Ожидание запуска игры";
    [ObservableProperty] private string _fpsWaitingSubtitle = "FPS и frametime появятся после запуска поддерживаемой игры или тестового рендера";
    private uint _detectedGamePid;
    private string _detectedGameName = string.Empty;
    private string _profileBeforeGame = string.Empty;
    private DateTime _lastGameScanUtc = DateTime.MinValue;
    private uint _pendingGamePid;
    private int _pendingGameHits;
    private int _activeGameMisses;
    private readonly Dictionary<uint, DateTime> _gameNotifyCooldownUtc = new();
    [ObservableProperty] private string _selectedRenderModeOption = "Adaptive AFR (Paced)";
    [ObservableProperty] private string _selectedFsrPresetOption = "Quality";
    [ObservableProperty] private string _selectedRenderResolutionOption = "1920x1080";
    [ObservableProperty] private int _rcasSharpnessPercent = 75;
    [ObservableProperty] private bool _isRenderBenchmarkRunning;
    [ObservableProperty] private int _renderBenchmarkProgress;
    [ObservableProperty] private string _renderBenchmarkButtonText = "Сравнительный тест (Single vs Dual + FSR 1)";
    [ObservableProperty] private string _renderBenchmarkVerdict = "Нажмите кнопку, чтобы честно сравнить Single GPU, Single + FSR 1, Dual GPU и Dual + FSR 1 на вашем оборудовании.";

    // Phase 7 Full Diagnostics & Leak/Soak Report
    [ObservableProperty] private DiagnosticsReportDto? _diagnosticsReport;
    [ObservableProperty] private bool _isDiagnosticsRunning;
    [ObservableProperty] private int _diagnosticsProgress;
    [ObservableProperty] private string _diagnosticsButtonText = "Запустить полную диагностику (Фаза 7)";
    [ObservableProperty] private string _diagnosticsStageText = "Готов к проверке стабильности, утечек памяти/хэндлов и формированию отчёта JSON/MD.";
    [ObservableProperty] private string _diagnosticsVerdictText = "Нажмите «Запустить полную диагностику (Фаза 7)», чтобы прогнать стресс-тест, проверку утечек, soak-тест и сохранить отчёт.";
    [ObservableProperty] private string _diagnosticsReportPathDisplay = "Отчёт сохраняется в %LocalAppData%\\CrossFireReborn\\reports\\";
    [ObservableProperty] private TransferBenchmarkReportDto? _benchmarkReport;
    [ObservableProperty] private bool _isBenchmarkRunning;
    [ObservableProperty] private int _benchmarkProgress;
    [ObservableProperty] private string _benchmarkButtonText = "Запустить Benchmark передачи";
    [ObservableProperty] private string _benchmarkVerdict = "Нажмите «Запустить Benchmark передачи», чтобы измерить реальную скорость обмена между видеокартами и ОЗУ на вашем ПК.";
    [ObservableProperty] private string _benchmarkPeakDisplay = "—";
    [ObservableProperty] private string _benchmarkAvgLatencyDisplay = "—";
    [ObservableProperty] private string _benchmarkP95LatencyDisplay = "—";

    [ObservableProperty] private MultiGpuCapsDto? _multiGpuCaps;
    [ObservableProperty] private VramSummaryDto? _vramSummary;
    [ObservableProperty] private string _coldCacheSummary = "0 / 1024 МБ (Адаптивный бюджет: 0 МБ)";
    [ObservableProperty] private string _coldCacheAdaptiveBudgetDisplay = "0 МБ";
    [ObservableProperty] private int _coldCacheSliderMb = 1024;
    [ObservableProperty] private string _selectedVramGpuFilter = "Все GPU";
    [ObservableProperty] private string _selectedVramStateFilter = "Все состояния";
    [ObservableProperty] private ResourceCatalogItemDto? _selectedVramResource;
    [ObservableProperty] private string _vramActionStatus = "Готов к управлению независимыми пулами VRAM";
    [ObservableProperty] private bool _hasSecondaryGpu;

    // Role selection in GPU Manager
    [ObservableProperty] private GpuInfoDto? _selectedPrimaryOption;
    [ObservableProperty] private GpuInfoDto? _selectedSecondaryOption;

    // Settings editor properties
    [ObservableProperty] private int _pollingIntervalMs = 1000;
    [ObservableProperty] private string _selectedLogLevel = "info";
    [ObservableProperty] private bool _autoStartRuntime = true;
    [ObservableProperty] private int _coldCacheMaxMb = 1024;
    [ObservableProperty] private int _vramPressureThresholdPercent = 74;
    [ObservableProperty] private bool _frameProtectionEnabled = true;
    [ObservableProperty] private bool _hysteresisEnabled = true;
    [ObservableProperty] private bool _showToastNotifications = true;
    [ObservableProperty] private bool _autoDetectAnyGame = true;
    [ObservableProperty] private bool _autoAddDetectedGamesToLibrary;
    [ObservableProperty] private bool _minimizeToTrayOnClose = true;

    // Vulkan Implicit Layer (HKCU) registration & live state
    [ObservableProperty] private bool _vulkanLayerEnabled;
    [ObservableProperty] private string _vulkanLayerStatusText = "Проверка файлов слоя...";
    [ObservableProperty] private bool _isVulkanLayerConnected;
    [ObservableProperty] private string _vulkanLayerBadgeText = "Vulkan Layer: Активен";
    [ObservableProperty] private bool _canSaveDetectedGameToLibrary;
    private DetectedGameInfo? _lastDetectedGameInfo;
    [ObservableProperty] private string _settingsSaveStatus = "Изменения синхронизированы";

    public ObservableCollection<string> LogLevels { get; } = new() { "debug", "info", "warn", "error" };

    // Live resource chart history (last 60 ticks)
    public ObservableCollection<TelemetryPoint> ResourceHistory { get; } = new();
    public event Action? TelemetryHistoryUpdated;

    public MainViewModel()
    {
        _db = new DatabaseService();
        _ipc = new CoreIpcClient();

        LoadSettingsFromDb();
        LoadGameProfilesFromDb();

        _pollTimer = new DispatcherTimer
        {
            Interval = TimeSpan.FromMilliseconds(PollingIntervalMs)
        };
        _pollTimer.Tick += async (_, _) => await PollTickAsync();

        AppendUiLog("INFO", "UI", $"SQLite база настроек открыта: {_db.DatabasePath}");
        Notifications.PropertyChanged += (_, e) =>
        {
            if (e.PropertyName == nameof(NotificationService.IsToastVisible))
            {
                OnPropertyChanged(nameof(ShowGlobalToastOverlay));
            }
        };
        Notifications.SetPersistentStatus(NotificationSeverity.Info, "Инициализация", "Подключение к CrossFire Reborn Runtime...");
    }

    public async Task InitializeAsync()
    {
        if (AutoStartRuntime)
        {
            await StartRuntimeAsync();
        }
    }

    partial void OnSelectedActiveProfileChanged(string value)
    {
        ActiveProfileDescription = GetProfileDescription(value);
        if (_isLoadingSettings || string.IsNullOrWhiteSpace(value)) return;
        var s = BuildSettingsModel();
        s.ActiveProfile = value;
        _db.SaveSettings(s);
        AppendUiLog("INFO", "Profile", $"Активный профиль сохранён в SQLite: {value}");
        if (IsRuntimeActive)
        {
            _ = ApplyAssistProfileToCoreAsync(value);
        }
        Notifications.Push(NotificationSeverity.Info, "Профиль обновлён", $"Выбран режим: {value}", autoDismiss: true);
    }

    partial void OnShowToastNotificationsChanged(bool value)
    {
        Notifications.ToastsEnabled = value;
    }

    private static string GetProfileDescription(string profile)
    {
        if (profile.Contains("Adaptive AFR"))
            return "Performance: Adaptive AFR — адаптивное распределение кадров (1:1 / 2:1 / 3:1) с EMA FramePacer для снижения микростаттеринга.";
        if (profile.Contains("Classic AFR"))
            return "Classic AFR (1:1) — жёсткое чередование чётных/нечётных кадров между GPU 0 и GPU 1 для эталонного сравнения.";
        if (profile.Contains("Capacity"))
            return "Capacity Mode (VRAM + Compute) — независимые пулы памяти, Mip Fallback и фоновые вычисления на GPU 1 без задержек AFR.";
        if (profile.Contains("Hybrid"))
            return "Hybrid (AFR + Compute) — асимметричный AFR в сочетании с фоновыми compute-задачами в свободных окнах GPU 1.";
        if (profile.Contains("VRAM Assist"))
            return "VRAM Assist — вторая видеокарта (GPU 1) используется как быстрый второй уровень хранения и кэш редких текстур (Local-first).";
        if (profile.Contains("Compute Assist"))
            return "Compute Assist — подходящие фоновые вычислительные задачи выносятся на GPU 1, только если пересылка дешевле расчёта.";
        if (profile.Contains("Single"))
            return "Single GPU — работает только основная видеокарта (GPU 0). Вторая видеокарта не нагружается.";
        return "Адаптивный планировщик оценивает 3 давления (Compute / VRAM / Transfer) и автоматически выбирает Adaptive AFR, Capacity Mode, Hybrid или Single GPU с гистерезисом.";
    }

    private static string MapProfileToCoreMode(string profile)
    {
        if (profile.Contains("Adaptive AFR")) return "AdaptiveAfr";
        if (profile.Contains("Classic AFR")) return "ClassicAfr1to1";
        if (profile.Contains("Capacity")) return "CapacityMode";
        if (profile.Contains("Hybrid")) return "HybridAfrCompute";
        if (profile.Contains("VRAM Assist")) return "VramAssist";
        if (profile.Contains("Compute Assist")) return "ComputeAssist";
        if (profile.Contains("Single")) return "SingleGpu";
        return "Auto";
    }

    private async Task ApplyAssistProfileToCoreAsync(string profile)
    {
        var modeKey = MapProfileToCoreMode(profile);
        var dec = await _ipc.SetSchedulerStrategyAsync(modeKey);
        if (dec is not null)
        {
            ApplySchedulerDecision(dec);
        }
        var st = await _ipc.SetAssistModeAsync(modeKey);
        if (st is not null)
        {
            DualAssistStatus = st;
        }
    }

    private void ApplySchedulerDecision(SchedulerDecisionDto dec)
    {
        SchedulerDecision = dec;
        if (dec.TrialCount != _lastTrialCountSeen)
        {
            _lastTrialCountSeen = dec.TrialCount;
            _lastTrialTime = DateTime.Now.ToString("HH:mm:ss");
        }
        TrialText = $"Проба режимов: {dec.TrialSummary} • фаза: {dec.TrialPhase} • проб: {dec.TrialCount}, откатов: {dec.TrialRollbacks} • последняя проба: {_lastTrialTime}";
        if (!IsTestRenderRunning)
        {
            RenderModeHeader = dec.ActiveStrategyDisplay;
            RenderModeCardTitle = dec.ActiveStrategyDisplay;
            RenderModeCardSubtitle = string.IsNullOrWhiteSpace(dec.Reason)
                ? $"AFR: {dec.AfrRatioLabel} • Policy: {dec.TemporalPolicy}"
                : dec.Reason;
        }
    }

    [RelayCommand]
    private async Task RunDualMeasureAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен", "Сначала запустите Runtime на вкладке Overview.", autoDismiss: true);
            return;
        }
        if (IsDualMeasureRunning) return;
        IsDualMeasureRunning = true;
        DualMeasureText = "Замер идёт: пропускная способность, пересылка кадра 1080p, AFR в тестовой сцене...";
        try
        {
            var init = await _ipc.StartDualMeasureAsync();
            if (init is null) { DualMeasureText = "Не удалось запустить замер."; return; }
            DualGpuMeasureDto? last = init;
            for (int i = 0; i < 240; i++)
            {
                await Task.Delay(500);
                var cur = await _ipc.GetDualMeasureAsync();
                if (cur is null) break;
                last = cur;
                if (cur.Running) { DualMeasureText = $"Замер идёт: {cur.Progress}"; continue; }
                if (cur.Finished) break;
            }
            if (last is { Finished: true })
            {
                DualMeasureReportPath = last.ReportMarkdownPath;
                var sb = new System.Text.StringBuilder();
                sb.Append($"GPU 0 «{last.Gpu0Name}»: в память {last.Gpu0HostToDeviceGBs:F2} ГБ/с, из памяти {last.Gpu0DeviceToHostGBs:F2} ГБ/с.");
                if (last.HasGpu1)
                {
                    sb.Append($" GPU 1 «{last.Gpu1Name}»: в память {last.Gpu1HostToDeviceGBs:F2} ГБ/с, из памяти {last.Gpu1DeviceToHostGBs:F2} ГБ/с.");
                    sb.Append($" Пересылка кадра 1080p: {last.FrameTransferMs:F1} мс. Single {last.SingleFps:F0} FPS, AFR {last.AfrFps:F0} FPS, прирост {last.ScalingPct:F1}% (предел пары {last.TheoreticalMaxPct:F0}%).");
                }
                if (last.SplitRan)
                    sb.Append($" Раздельный рендер: текстуры {last.SplitTexGpu0MB:F0} + {last.SplitTexGpu1MB:F0} МБ вместо {last.SplitTexSingleMB:F0} МБ, кадр {last.SplitFrameMs:F1} мс против {last.SplitSingleMs:F1} мс, пересылка {last.SplitTransferMs:F1} мс, прирост {last.SplitGainPct:F1}%.");
                sb.Append(' ').Append(last.Verdict);
                DualMeasureText = sb.ToString();
                Notifications.Push(last.GoalReached ? NotificationSeverity.Success : NotificationSeverity.Info,
                    "Замер для двух карт завершён", last.Verdict, autoDismiss: true);
            }
            else
            {
                DualMeasureText = "Замер не завершён.";
            }
        }
        finally
        {
            IsDualMeasureRunning = false;
        }
    }

    [RelayCommand]
    private void OpenDualMeasureReport()
    {
        try
        {
            if (!string.IsNullOrWhiteSpace(DualMeasureReportPath) && System.IO.File.Exists(DualMeasureReportPath))
                System.Diagnostics.Process.Start("explorer.exe", $"/select,\"{DualMeasureReportPath}\"");
        }
        catch { }
    }

    [RelayCommand]
    private async Task RunStrategyBenchmarkAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен", "Сначала запустите Runtime на вкладке Overview.", autoDismiss: true);
            return;
        }
        if (IsRenderBenchmarkRunning) return;

        IsRenderBenchmarkRunning = true;
        RenderBenchmarkProgress = 5;
        RenderBenchmarkVerdict = "Прогон 4 стратегий: Single GPU vs Classic AFR (1:1) vs Adaptive AFR vs Capacity Mode...";
        RenderBenchmarkRows.Clear();

        try
        {
            var init = await _ipc.StartStrategyBenchmarkAsync();
            if (init is null)
            {
                RenderBenchmarkVerdict = "Не удалось запустить сравнение стратегий.";
                return;
            }
            ApplyRenderBenchmarkReport(init);

            for (int i = 0; i < 180; i++)
            {
                await Task.Delay(450);
                var rep = await _ipc.GetRenderBenchmarkAsync();
                if (rep is null) break;
                ApplyRenderBenchmarkReport(rep);
                if (!rep.Running) break;
            }

            if (RenderBenchmarkRows.Count > 0)
            {
                Notifications.Push(NotificationSeverity.Success, "Сравнение стратегий завершено",
                    RenderBenchmarkVerdict, autoDismiss: true);
            }
        }
        finally
        {
            IsRenderBenchmarkRunning = false;
        }
    }

    [RelayCommand]
    private async Task RunComputeAssistTestAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен", "Сначала запустите Runtime на вкладке Overview.", autoDismiss: true);
            return;
        }
        var (ok, onSec, reason, assist) = await _ipc.DispatchComputeAssistTaskAsync();
        if (assist is not null)
        {
            ApplyDualAssistStatus(assist);
        }
        ComputeAssistTestFeedback = reason;
        Notifications.Push(
            onSec ? NotificationSeverity.Success : NotificationSeverity.Info,
            onSec ? "Compute Assist: задача выполнена на GPU 1" : "Compute Assist: задача оставлена на GPU 0",
            reason,
            autoDismiss: true);
    }

    private void ApplyDualAssistStatus(DualAssistStatusDto st)
    {
        DualAssistStatus = st;
        if (!IsTestRenderRunning)
        {
            RenderModeHeader = st.EffectiveModeDisplay;
            RenderModeCardTitle = st.EffectiveModeDisplay;
            RenderModeCardSubtitle = string.IsNullOrWhiteSpace(st.SchedulerReason)
                ? "GpuScheduler активен (Фаза 5)"
                : st.SchedulerReason;
        }
    }

    partial void OnSelectedRenderModeOptionChanged(string value) => _ = PushRenderConfigIfRunningAsync();
    partial void OnSelectedFsrPresetOptionChanged(string value) => _ = PushRenderConfigIfRunningAsync();
    partial void OnSelectedRenderResolutionOptionChanged(string value) => _ = PushRenderConfigIfRunningAsync();
    partial void OnRcasSharpnessPercentChanged(int value) => _ = PushRenderConfigIfRunningAsync();

    private (uint w, uint h) ParseSelectedResolution() => SelectedRenderResolutionOption switch
    {
        "1280x720" => (1280u, 720u),
        "2560x1440" => (2560u, 1440u),
        _ => (1920u, 1080u)
    };

    private string MapRenderModeOption()
    {
        if (SelectedRenderModeOption.Contains("Adaptive AFR", StringComparison.OrdinalIgnoreCase)) return "AdaptiveAfr";
        if (SelectedRenderModeOption.Contains("Classic AFR", StringComparison.OrdinalIgnoreCase)) return "ClassicAfr1to1";
        if (SelectedRenderModeOption.Contains("Capacity", StringComparison.OrdinalIgnoreCase)) return "CapacityMode";
        if (SelectedRenderModeOption.Contains("Dual", StringComparison.OrdinalIgnoreCase)) return "DualAssistRender";
        return "SingleGpu";
    }

    private async Task PushRenderConfigIfRunningAsync()
    {
        if (!IsRuntimeActive || !IsTestRenderRunning) return;
        var (w, h) = ParseSelectedResolution();
        await _ipc.UpdateRenderConfigAsync(MapRenderModeOption(), SelectedFsrPresetOption, RcasSharpnessPercent / 100.0f, w, h);
    }

    partial void OnIsSplitCompareEnabledChanged(bool value)
    {
        if (IsRuntimeActive)
            _ = _ipc.SetRenderSplitCompareAsync(value);
    }

    [RelayCommand]
    private async Task TogglePreviewWindowAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен", "Сначала запустите Runtime на вкладке Обзор.", autoDismiss: true);
            return;
        }

        if (IsPreviewWindowOpen)
        {
            var closed = await _ipc.CloseRenderPreviewAsync();
            if (closed is not null) ApplyRenderMetrics(closed);
            IsPreviewWindowOpen = false;
            PreviewWindowButtonText = "Открыть 3D-предпросмотр";
            Notifications.Push(NotificationSeverity.Info, "3D-предпросмотр закрыт", "Окно визуализации TestRenderer закрыто.", autoDismiss: true);
        }
        else
        {
            var (w, h) = ParseSelectedResolution();
            await _ipc.UpdateRenderConfigAsync(MapRenderModeOption(), SelectedFsrPresetOption, RcasSharpnessPercent / 100.0f, w, h);
            var opened = await _ipc.OpenRenderPreviewAsync(IsSplitCompareEnabled);
            if (opened is not null) ApplyRenderMetrics(opened);
            IsPreviewWindowOpen = true;
            PreviewWindowButtonText = "Закрыть 3D-предпросмотр";
            Notifications.Push(NotificationSeverity.Success, "3D-предпросмотр открыт",
                "Клавиша Space переключает Split-сравнение (Bilinear vs FSR 1), Esc — закрыть окно.", autoDismiss: true);
        }
    }

    [RelayCommand]
    private async Task ToggleTestRenderAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен", "Сначала запустите Runtime на вкладке Overview.", autoDismiss: true);
            return;
        }

        if (IsTestRenderRunning)
        {
            var stopped = await _ipc.StopTestRenderAsync();
            if (stopped is not null) ApplyRenderMetrics(stopped);
            IsTestRenderRunning = false;
            IsGameRunning = false;
            TestRenderButtonText = "Запустить тестовый рендер";
            ActiveGameDisplay = "Не запущена";
            Notifications.Push(NotificationSeverity.Info, "Тестовый рендер остановлен", "График FPS переведён в режим ожидания.", autoDismiss: true);
        }
        else
        {
            var (w, h) = ParseSelectedResolution();
            FpsHistory.Clear();
            var started = await _ipc.StartTestRenderAsync(MapRenderModeOption(), SelectedFsrPresetOption, RcasSharpnessPercent / 100.0f, w, h);
            if (started is not null)
            {
                IsTestRenderRunning = true;
                IsGameRunning = true;
                TestRenderButtonText = "Остановить тестовый рендер";
                ActiveGameDisplay = $"TestRenderer ({SelectedRenderResolutionOption})";
                ApplyRenderMetrics(started);
                Notifications.Push(NotificationSeverity.Success, "Тестовый рендер запущен",
                    $"Режим: {SelectedRenderModeOption} • FSR 1: {SelectedFsrPresetOption} • {SelectedRenderResolutionOption}", autoDismiss: true);
            }
        }
    }

    [RelayCommand]
    private async Task RunRenderBenchmarkAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен", "Сначала запустите Runtime на вкладке Overview.", autoDismiss: true);
            return;
        }
        if (IsRenderBenchmarkRunning) return;

        IsRenderBenchmarkRunning = true;
        RenderBenchmarkProgress = 5;
        RenderBenchmarkButtonText = "Выполняется сравнительный тест...";
        RenderBenchmarkVerdict = "Прогон 4 режимов Vulkan (Single GPU, Single + FSR 1, Dual GPU, Dual + FSR 1)...";
        RenderBenchmarkRows.Clear();

        try
        {
            var (w, h) = ParseSelectedResolution();
            var fsrForBench = SelectedFsrPresetOption == "Off" ? "Quality" : SelectedFsrPresetOption;
            var init = await _ipc.StartRenderBenchmarkAsync(fsrForBench, RcasSharpnessPercent / 100.0f, w, h);
            if (init is null)
            {
                RenderBenchmarkVerdict = "Не удалось запустить сравнительный тест рендеринга.";
                return;
            }
            ApplyRenderBenchmarkReport(init);

            for (int i = 0; i < 180; i++)
            {
                await Task.Delay(450);
                var rep = await _ipc.GetRenderBenchmarkAsync();
                if (rep is null) break;
                ApplyRenderBenchmarkReport(rep);
                if (!rep.Running) break;
            }

            if (RenderBenchmarkRows.Count > 0)
            {
                Notifications.Push(NotificationSeverity.Success, "Сравнительный тест завершён",
                    RenderBenchmarkVerdict, autoDismiss: true);
            }
        }
        finally
        {
            IsRenderBenchmarkRunning = false;
            RenderBenchmarkButtonText = "Сравнительный тест (Single vs Dual + FSR 1)";
        }
    }

    private void ApplyRenderMetrics(FrameMetricsDto rm)
    {
        RenderMetrics = rm;
        IsTestRenderRunning = rm.Running;
        IsGameRunning = rm.Running;
        TestRenderButtonText = rm.Running ? "Остановить тестовый рендер" : "Запустить тестовый рендер";
        IsPreviewWindowOpen = rm.PreviewOpen;
        PreviewWindowButtonText = rm.PreviewOpen ? "Закрыть 3D-предпросмотр" : "Открыть 3D-предпросмотр";

        if (rm.Running && rm.FramesRendered > 0)
        {
            InstantFpsDisplay = $"{Math.Round(rm.InstantFps):F0}";
            AvgFpsDisplay = $"{rm.AvgFps:F1}";
            Low1FpsDisplay = $"{rm.Low1PercentFps:F1}";
            Low01FpsDisplay = $"{rm.Low01PercentFps:F1}";
            ActiveGameDisplay = $"TestRenderer ({rm.ResolutionDisplay})";
            RenderModeHeader = rm.ActiveRenderMode;
            RenderModeCardTitle = rm.ActiveRenderMode;
            RenderModeCardSubtitle = $"Внутр. {rm.InternalWidth}×{rm.InternalHeight} → {rm.OutputWidth}×{rm.OutputHeight} • {rm.FrameTimeMs:F1} мс";

            FpsHistory.Add(rm.InstantFps);
            while (FpsHistory.Count > 60) FpsHistory.RemoveAt(0);
        }
        else if (_detectedGamePid == 0)
        {
            InstantFpsDisplay = "Н/Д";
            AvgFpsDisplay = "Н/Д";
            Low1FpsDisplay = "Н/Д";
            Low01FpsDisplay = "Н/Д";
            ActiveGameDisplay = "Не запущена";
            EtwAccessDeniedNoticeVisible = false;
            FpsWaitingTitle = "Ожидание запуска игры";
            FpsWaitingSubtitle = "FPS и frametime появятся после запуска поддерживаемой игры или тестового рендера";
        }
    }

    partial void OnVulkanLayerEnabledChanged(bool value)
    {
        if (_isLoadingSettings) return;
        var (ok, msg) = VulkanLayerRegistrar.SetRegistered(value);
        if (!ok)
        {
            _isLoadingSettings = true;
            VulkanLayerEnabled = VulkanLayerRegistrar.IsRegistered();
            _isLoadingSettings = false;
            VulkanLayerStatusText = msg;
            Notifications.Push(NotificationSeverity.Warning, "Игровой слой Vulkan", msg, autoDismiss: true);
            return;
        }
        RefreshVulkanLayerStatus();
        Notifications.Push(NotificationSeverity.Success, "Игровой слой Vulkan", msg, autoDismiss: true);
    }

    private void RefreshVulkanLayerStatus()
    {
        bool filesOk = VulkanLayerRegistrar.AreLayerFilesPresent();
        bool regOk = VulkanLayerRegistrar.IsRegistered();
        if (!filesOk)
        {
            VulkanLayerStatusText = "Файлы CrossFireVulkanLayer.dll / JSON не найдены рядом с приложением";
        }
        else if (IsVulkanLayerConnected)
        {
            VulkanLayerStatusText = $"Подключён к игре: {ActiveGameDisplay}";
        }
        else if (regOk)
        {
            VulkanLayerStatusText = "Установлен и готов (HKCU — без прав администратора)";
        }
        else
        {
            VulkanLayerStatusText = "Отключён (включите тумблер для активации в Vulkan / DXVK играх)";
        }
    }

    private void ApplyGameFpsMetrics(GameFpsMetricsDto gf)
    {
        // Priority: TestRenderer takes precedence over external GameFps when active
        if (IsTestRenderRunning) return;

        IsVulkanLayerConnected = gf.LayerConnected;
        if (gf.LayerConnected)
        {
            var tt = gf.LayerTextureTrim;
            if (tt is null || tt.Quality == 0)
                TextureTrimText = "Качество текстур: выключено — слой ничего не меняет";
            else
                TextureTrimText = $"Качество текстур: {(tt.Quality == 1 ? "мягко" : "сильно")} с {tt.ThresholdPct}% заполнения VRAM • урезано текстур: {tt.Images} • экономия ≈ {tt.SavedBytes / 1048576.0:F0} МБ";
            var mp = gf.LayerMemPriority;
            if (mp is null || !mp.Active)
                MemPriorityText = "Игра не включила VK_EXT_memory_priority — приоритеты не назначаются (слой ничего не меняет)";
            else
                MemPriorityText = $"Приоритеты аллокаций: высокий {mp.HighCount} ({mp.HighBytes / 1048576.0:F0} МБ) • обычный {mp.NormalCount} ({mp.NormalBytes / 1048576.0:F0} МБ) • низкий {mp.LowCount} ({mp.LowBytes / 1048576.0:F0} МБ) • добавлено слоем {mp.Injected}, задано игрой {mp.GameProvided}";
            double g0Mb = gf.LayerVramGpu0Bytes / (1024.0 * 1024.0);
            double g1Mb = gf.LayerVramGpu1Bytes / (1024.0 * 1024.0);
            VulkanLayerBadgeText = $"{gf.LayerStrategy} • GPU {gf.LayerActiveGpuCount}/{Math.Max(1, DetectedGpus.Count)}" +
                                   (gf.LayerFsrActive ? " • FSR 1" : "");
            VulkanLayerStatusText = $"Подключён к {gf.GameName} ({gf.LayerWidth}×{gf.LayerHeight}) • {gf.LayerStrategy} • VRAM GPU0: {g0Mb:F0} МБ / GPU1: {g1Mb:F0} МБ";
        }

        if (!gf.Active)
        {
            EtwAccessDeniedNoticeVisible = false;
            return;
        }

        ActiveGameDisplay = string.IsNullOrWhiteSpace(gf.GameName) ? gf.ExeName : gf.GameName;
        if (!string.IsNullOrWhiteSpace(gf.DetectedApi) && gf.DetectedApi != "Unknown")
        {
            ActiveGameDisplay = $"{ActiveGameDisplay} ({gf.DetectedApi})";
        }

        // Priority: Vulkan Layer exact Present FPS overrides ETW (works without Admin!)
        if (gf.LayerConnected && gf.FramesCaptured > 0)
        {
            EtwAccessDeniedNoticeVisible = false;
            IsGameRunning = true;
            InstantFpsDisplay = $"{Math.Round(gf.InstantFps):F0}";
            AvgFpsDisplay = $"{gf.AvgFps:F1}";
            Low1FpsDisplay = $"{gf.Low1PercentFps:F1}";
            Low01FpsDisplay = $"{gf.Low01PercentFps:F1}";
            FpsHistory.Add(gf.InstantFps);
            while (FpsHistory.Count > 60) FpsHistory.RemoveAt(0);
            return;
        }

        if (gf.EtwAccessDenied)
        {
            IsGameRunning = false;
            EtwAccessDeniedNoticeVisible = true;
            FpsWaitingTitle = $"Игра запущена: {ActiveGameDisplay}";
            FpsWaitingSubtitle = "Для захвата FPS игры запустите CrossFire Control Center от имени администратора";
            InstantFpsDisplay = "Н/Д";
            AvgFpsDisplay = "Н/Д";
            Low1FpsDisplay = "Н/Д";
            Low01FpsDisplay = "Н/Д";
            return;
        }

        EtwAccessDeniedNoticeVisible = false;
        if (gf.EtwActive && gf.FramesCaptured > 0)
        {
            IsGameRunning = true;
            InstantFpsDisplay = $"{Math.Round(gf.InstantFps):F0}";
            AvgFpsDisplay = $"{gf.AvgFps:F1}";
            Low1FpsDisplay = $"{gf.Low1PercentFps:F1}";
            Low01FpsDisplay = $"{gf.Low01PercentFps:F1}";
            FpsHistory.Add(gf.InstantFps);
            while (FpsHistory.Count > 60) FpsHistory.RemoveAt(0);
        }
        else
        {
            IsGameRunning = false;
            FpsWaitingTitle = $"Игра запущена: {ActiveGameDisplay}";
            FpsWaitingSubtitle = "Ожидание первых кадров DXGI Present от игры...";
        }
    }

    private bool CanNotifyGamePid(uint pid)
    {
        if (_gameNotifyCooldownUtc.TryGetValue(pid, out var last) && (DateTime.UtcNow - last).TotalSeconds < 60.0)
            return false;
        _gameNotifyCooldownUtc[pid] = DateTime.UtcNow;
        return true;
    }

    private async Task PollGameProcessesAsync()
    {
        if ((DateTime.UtcNow - _lastGameScanUtc).TotalSeconds < 1.8) return;
        _lastGameScanUtc = DateTime.UtcNow;

        var detected = UniversalGameDetector.DetectActiveGame(GameProfiles, AutoDetectAnyGame);

        // If already tracking a game and it's still running (even if Alt-Tabbed away), keep it active!
        if (_detectedGamePid != 0 && detected is null)
        {
            bool stillAlive = false;
            try
            {
                using var p = System.Diagnostics.Process.GetProcessById((int)_detectedGamePid);
                stillAlive = !p.HasExited;
            }
            catch { stillAlive = false; }

            if (stillAlive)
            {
                _activeGameMisses = 0;
                return;
            }
        }

        if (detected is not null && detected.Pid != _detectedGamePid)
        {
            _activeGameMisses = 0;
            // Debounce non-library detections: require 2 consecutive ticks to avoid transient spikes!
            if (!detected.IsFromLibrary)
            {
                if (_pendingGamePid == detected.Pid)
                {
                    _pendingGameHits++;
                }
                else
                {
                    _pendingGamePid = detected.Pid;
                    _pendingGameHits = 1;
                }
                if (_pendingGameHits < 2) return;
            }

            _pendingGamePid = 0;
            _pendingGameHits = 0;
            _detectedGamePid = detected.Pid;
            _detectedGameName = detected.Name;
            _lastDetectedGameInfo = detected;
            _profileBeforeGame = SelectedActiveProfile;
            FpsHistory.Clear();

            var gf = await _ipc.SetActiveGameAsync(detected.Pid, detected.Name, detected.ExeName, detected.DetectedApi);
            if (gf is not null) ApplyGameFpsMetrics(gf);

            if (detected.IsFromLibrary && detected.MatchedLibraryProfile is not null)
            {
                CanSaveDetectedGameToLibrary = false;
                string gameStrat = MapGameAssistProfileToStrategy(detected.MatchedLibraryProfile.AssistMode);
                await _ipc.SetSchedulerStrategyAsync(gameStrat);
                await _ipc.SetVulkanLayerConfigAsync(
                    detected.MatchedLibraryProfile.FsrEnabled,
                    detected.MatchedLibraryProfile.RcasSharpnessPercent / 100.0f);
                if (!IsTestRenderRunning)
                {
                    ActiveGameDisplay = detected.DetectedApi != "Unknown"
                        ? $"{detected.Name} ({detected.DetectedApi})"
                        : detected.Name;
                }
                if (CanNotifyGamePid(detected.Pid))
                {
                    Notifications.Push(NotificationSeverity.Success,
                        $"Обнаружен запуск: {detected.Name}",
                        $"Применён профиль «{detected.MatchedLibraryProfile.AssistMode}» (PID {detected.Pid}).",
                        autoDismiss: true);
                }
            }
            else
            {
                if (AutoAddDetectedGamesToLibrary && !string.IsNullOrWhiteSpace(detected.ExecutablePath))
                {
                    SaveDetectedGameToLibraryInternal(detected, silent: true);
                    CanSaveDetectedGameToLibrary = false;
                }
                else
                {
                    CanSaveDetectedGameToLibrary = !string.IsNullOrWhiteSpace(detected.ExecutablePath);
                }

                if (!IsTestRenderRunning)
                {
                    ActiveGameDisplay = detected.DetectedApi != "Unknown"
                        ? $"{detected.Name} ({detected.DetectedApi})"
                        : detected.Name;
                }
                if (CanNotifyGamePid(detected.Pid))
                {
                    Notifications.Push(NotificationSeverity.Info,
                        $"Обнаружена игра: {detected.Name}",
                        $"API: {detected.DetectedApi} • 3D GPU: {detected.ProcessGpu3dPercent:F0}% • CPU: {detected.ProcessCpuPercent:F0}%",
                        autoDismiss: true);
                }
            }
        }
        else if (detected is null && _detectedGamePid != 0)
        {
            _pendingGamePid = 0;
            _pendingGameHits = 0;
            _activeGameMisses++;
            if (_activeGameMisses < 2) return;
            _activeGameMisses = 0;

            string closedName = _detectedGameName;
            _detectedGamePid = 0;
            _detectedGameName = string.Empty;
            _lastDetectedGameInfo = null;
            CanSaveDetectedGameToLibrary = false;
            EtwAccessDeniedNoticeVisible = false;

            await _ipc.SetActiveGameAsync(0, "", "");
            if (!string.IsNullOrWhiteSpace(_profileBeforeGame))
            {
                await _ipc.SetSchedulerStrategyAsync(MapGameAssistProfileToStrategy(_profileBeforeGame));
            }
            if (!IsTestRenderRunning)
            {
                IsGameRunning = false;
                ActiveGameDisplay = "Не запущена";
                InstantFpsDisplay = "Н/Д";
                AvgFpsDisplay = "Н/Д";
                Low1FpsDisplay = "Н/Д";
                Low01FpsDisplay = "Н/Д";
                FpsWaitingTitle = "Ожидание запуска игры";
                FpsWaitingSubtitle = "FPS и frametime появятся после запуска поддерживаемой игры или тестового рендера";
            }

            Notifications.Push(NotificationSeverity.Info,
                $"Игра завершена: {closedName}",
                "Восстановлен профиль по умолчанию из настроек.",
                autoDismiss: true);
        }
        else if (detected is null)
        {
            _pendingGamePid = 0;
            _pendingGameHits = 0;
        }
    }

    private bool _isDxvkDownloading;

    [RelayCommand]
    private async Task InstallDxvkForGameAsync(GameProfileModel? game)
    {
        if (game is null) return;
        if (_isDxvkDownloading)
        {
            Notifications.Push(NotificationSeverity.Info, "DXVK уже загружается",
                "Дождитесь окончания текущей загрузки DXVK с GitHub.", autoDismiss: true);
            return;
        }

        if (!TranslatorManagerService.HasDxvkFiles())
        {
            _isDxvkDownloading = true;
            try
            {
                Notifications.Push(NotificationSeverity.Info, "Скачивание DXVK с GitHub...",
                    $"Файлы в tools\\dxvk не найдены — загружаем последний релиз для «{game.Name}»...", autoDismiss: false);
                var progress = new Progress<string>(status =>
                {
                    AppendUiLog("INFO", "DXVK", status);
                });
                var (dlOk, dlMsg) = await TranslatorManagerService.EnsureDxvkDownloadedAsync(progress, forceUpdate: false);
                if (!dlOk)
                {
                    TranslatorManagerService.OpenToolsFolder(vkd3d: false);
                    Notifications.Push(NotificationSeverity.Warning, "Ошибка автозагрузки DXVK",
                        dlMsg + " Открыта папка tools\\dxvk для ручного копирования.", autoDismiss: true);
                    return;
                }
                AppendUiLog("INFO", "DXVK", dlMsg);
            }
            finally
            {
                _isDxvkDownloading = false;
            }
        }

        var (ok, empty, msg) = TranslatorManagerService.InstallDxvk(game.ExecutablePath);
        if (empty) TranslatorManagerService.OpenToolsFolder(vkd3d: false);
        Notifications.Push(ok ? NotificationSeverity.Success : NotificationSeverity.Warning,
            ok ? $"DXVK скачан и подключён: {game.Name}" : "DXVK — требуются файлы", msg, autoDismiss: true);
        AppendUiLog(ok ? "INFO" : "WARN", "DXVK", $"{game.Name}: {msg}");
    }

    [RelayCommand]
    private async Task DownloadOrUpdateDxvkAsync()
    {
        if (_isDxvkDownloading)
        {
            Notifications.Push(NotificationSeverity.Info, "DXVK уже загружается",
                "Идёт скачивание и распаковка архива с GitHub...", autoDismiss: true);
            return;
        }

        _isDxvkDownloading = true;
        try
        {
            Notifications.Push(NotificationSeverity.Info, "Загрузка DXVK с GitHub...",
                "Запрашиваем последний релиз doitsujin/dxvk и распаковываем x64 DLL...", autoDismiss: false);
            var progress = new Progress<string>(status => AppendUiLog("INFO", "DXVK", status));
            var (ok, msg) = await TranslatorManagerService.EnsureDxvkDownloadedAsync(progress, forceUpdate: true);
            if (!ok)
            {
                TranslatorManagerService.OpenToolsFolder(vkd3d: false);
            }
            Notifications.Push(ok ? NotificationSeverity.Success : NotificationSeverity.Warning,
                ok ? "DXVK обновлён и готов" : "Не удалось скачать DXVK", msg, autoDismiss: true);
            AppendUiLog(ok ? "INFO" : "WARN", "DXVK", msg);
        }
        finally
        {
            _isDxvkDownloading = false;
        }
    }

    private bool _isVkd3dDownloading;

    [RelayCommand]
    private async Task InstallVkd3dForGameAsync(GameProfileModel? game)
    {
        if (game is null) return;
        if (_isVkd3dDownloading)
        {
            Notifications.Push(NotificationSeverity.Info, "VKD3D-Proton уже загружается",
                "Дождитесь окончания текущей загрузки VKD3D-Proton с GitHub.", autoDismiss: true);
            return;
        }

        if (!TranslatorManagerService.HasVkd3dFiles())
        {
            _isVkd3dDownloading = true;
            try
            {
                Notifications.Push(NotificationSeverity.Info, "Скачивание VKD3D-Proton с GitHub...",
                    $"Файлы в tools\\vkd3d не найдены — загружаем .tar.zst релиз для «{game.Name}»...", autoDismiss: false);
                var progress = new Progress<string>(status => AppendUiLog("INFO", "VKD3D", status));
                var (dlOk, dlMsg) = await TranslatorManagerService.EnsureVkd3dDownloadedAsync(progress, forceUpdate: false);
                if (!dlOk)
                {
                    TranslatorManagerService.OpenVkd3dReleasePage();
                    TranslatorManagerService.OpenToolsFolder(vkd3d: true);
                    Notifications.Push(NotificationSeverity.Warning, "Ошибка автозагрузки VKD3D-Proton",
                        dlMsg + " Открыты страница GitHub и папка tools\\vkd3d.", autoDismiss: true);
                    return;
                }
                AppendUiLog("INFO", "VKD3D", dlMsg);
            }
            finally
            {
                _isVkd3dDownloading = false;
            }
        }

        var (ok, empty, msg) = TranslatorManagerService.InstallVkd3d(game.ExecutablePath);
        if (empty) TranslatorManagerService.OpenToolsFolder(vkd3d: true);
        Notifications.Push(ok ? NotificationSeverity.Success : NotificationSeverity.Warning,
            ok ? $"VKD3D-Proton скачан и подключён: {game.Name}" : "VKD3D — ошибка", msg, autoDismiss: true);
        AppendUiLog(ok ? "INFO" : "WARN", "VKD3D", $"{game.Name}: {msg}");
    }

    [RelayCommand]
    private void UninstallTranslatorForGame(GameProfileModel? game)
    {
        if (game is null) return;
        var (ok, msg) = TranslatorManagerService.UninstallAll(game.ExecutablePath);
        Notifications.Push(ok ? NotificationSeverity.Info : NotificationSeverity.Warning,
            $"Откат транслятора: {game.Name}", msg, autoDismiss: true);
    }

    [RelayCommand]
    private void OpenDxvkToolsFolder() => TranslatorManagerService.OpenToolsFolder(vkd3d: false);

    [RelayCommand]
    private void SaveDetectedGameToLibrary()
    {
        if (_lastDetectedGameInfo is null) return;
        SaveDetectedGameToLibraryInternal(_lastDetectedGameInfo, silent: false);
    }

    private void SaveDetectedGameToLibraryInternal(DetectedGameInfo info, bool silent)
    {
        if (string.IsNullOrWhiteSpace(info.ExecutablePath)) return;
        if (GameProfiles.Any(g => string.Equals(g.ExecutablePath, info.ExecutablePath, StringComparison.OrdinalIgnoreCase)))
        {
            CanSaveDetectedGameToLibrary = false;
            return;
        }

        var profile = new GameProfileModel
        {
            Name = info.Name,
            ExecutablePath = info.ExecutablePath,
            AssistMode = SelectedActiveProfile,
            FsrEnabled = SelectedFsrPresetOption != "Off",
            TargetResolution = SelectedRenderResolutionOption,
            Notes = $"Автодобавлено ({info.DetectedApi})"
        };
        _db.UpsertGameProfile(profile);
        LoadGameProfilesFromDb();
        CanSaveDetectedGameToLibrary = false;

        if (!silent)
        {
            Notifications.Push(NotificationSeverity.Success,
                $"Сохранено в Game Library: {info.Name}",
                $"Закреплён профиль «{SelectedActiveProfile}».",
                autoDismiss: true);
        }
    }

    [RelayCommand]
    private void RestartAsAdmin()
    {
        try
        {
            string? exe = Environment.ProcessPath;
            if (string.IsNullOrWhiteSpace(exe)) return;
            System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo
            {
                FileName = exe,
                UseShellExecute = true,
                Verb = "runas"
            });
            System.Windows.Application.Current.Shutdown();
        }
        catch (Exception ex)
        {
            Notifications.Push(NotificationSeverity.Warning, "Перезапуск отменён", ex.Message, autoDismiss: true);
        }
    }

    private static string MapGameAssistProfileToStrategy(string profile)
    {
        if (profile.Contains("Adaptive AFR", StringComparison.OrdinalIgnoreCase)) return "AdaptiveAfr";
        if (profile.Contains("Classic AFR", StringComparison.OrdinalIgnoreCase)) return "ClassicAfr1to1";
        if (profile.Contains("Capacity", StringComparison.OrdinalIgnoreCase)) return "CapacityMode";
        if (profile.Contains("Hybrid", StringComparison.OrdinalIgnoreCase)) return "HybridAfrCompute";
        if (profile.Contains("VRAM Assist", StringComparison.OrdinalIgnoreCase)) return "VramAssist";
        if (profile.Contains("Compute Assist", StringComparison.OrdinalIgnoreCase)) return "ComputeAssist";
        if (profile.Contains("Single", StringComparison.OrdinalIgnoreCase)) return "SingleGpu";
        return "Auto";
    }

    [RelayCommand]
    private async Task SetGpuAsPrimaryAsync(GpuInfoDto? gpu)
    {
        if (gpu is null || !IsRuntimeActive) return;
        uint? secId = DetectedGpus.FirstOrDefault(g => g.Id != gpu.Id && g.Role == "Secondary")?.Id
                      ?? DetectedGpus.FirstOrDefault(g => g.Id != gpu.Id)?.Id;
        if (await _ipc.SetGpuRolesAsync(gpu.Id, secId))
        {
            await RefreshHardwareInternalAsync();
            Notifications.Push(NotificationSeverity.Success, "Primary GPU обновлён",
                $"Основной адаптер: {gpu.Name}", autoDismiss: true);
        }
    }

    [RelayCommand]
    private async Task SetGpuAsSecondaryAsync(GpuInfoDto? gpu)
    {
        if (gpu is null || !IsRuntimeActive) return;
        var primary = DetectedGpus.FirstOrDefault(g => g.Role == "Primary" && g.Id != gpu.Id)
                      ?? DetectedGpus.FirstOrDefault(g => g.Id != gpu.Id);
        if (primary is null) return;
        if (await _ipc.SetGpuRolesAsync(primary.Id, gpu.Id))
        {
            await RefreshHardwareInternalAsync();
            Notifications.Push(NotificationSeverity.Success, "Secondary / Assist GPU обновлён",
                $"Вспомогательный адаптер: {gpu.Name}", autoDismiss: true);
        }
    }

    private void ApplyRenderBenchmarkReport(RenderBenchmarkReportDto rep)
    {
        RenderBenchmarkProgress = Math.Clamp(rep.ProgressPercent, 0, 100);
        if (!string.IsNullOrWhiteSpace(rep.SummaryVerdict))
        {
            RenderBenchmarkVerdict = rep.SummaryVerdict;
        }
        RenderBenchmarkRows.Clear();
        foreach (var r in rep.Rows)
        {
            RenderBenchmarkRows.Add(r);
        }
    }

    [RelayCommand]
    private async Task RunFullDiagnosticsAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен", "Сначала запустите Runtime на вкладке Overview.", autoDismiss: true);
            return;
        }
        if (IsDiagnosticsRunning) return;

        IsDiagnosticsRunning = true;
        DiagnosticsProgress = 4;
        DiagnosticsButtonText = "Выполняется диагностика...";
        DiagnosticsStageText = "Этап 1/4: Стресс-тест памяти, стриминга и очередей...";
        DiagnosticsVerdictText = "Идёт полная проверка стабильности, утечек памяти/хэндлов и сравнительный тест...";

        try
        {
            var init = await _ipc.StartFullDiagnosticsAsync();
            if (init is null)
            {
                DiagnosticsVerdictText = "Не удалось запустить диагностику Фазы 7 в CrossFireCore.";
                return;
            }
            ApplyDiagnosticsReport(init);

            for (int i = 0; i < 240; i++)
            {
                await Task.Delay(500);
                var rep = await _ipc.GetDiagnosticsReportAsync();
                if (rep is null) break;
                ApplyDiagnosticsReport(rep);
                if (!rep.Running) break;
            }

            if (DiagnosticsReport is { Completed: true })
            {
                Notifications.Push(
                    DiagnosticsReport.AllPassed ? NotificationSeverity.Success : NotificationSeverity.Warning,
                    DiagnosticsReport.AllPassed ? "Диагностика Фазы 7: ВСЕ ТЕСТЫ ПРОЙДЕНЫ" : "Диагностика завершена с замечаниями",
                    DiagnosticsReport.FinalVerdict,
                    autoDismiss: true);
            }
        }
        finally
        {
            IsDiagnosticsRunning = false;
            DiagnosticsButtonText = "Запустить полную диагностику (Фаза 7)";
        }
    }

    private void ApplyDiagnosticsReport(DiagnosticsReportDto rep)
    {
        DiagnosticsReport = rep;
        DiagnosticsProgress = Math.Clamp(rep.ProgressPercent, 0, 100);
        if (!string.IsNullOrWhiteSpace(rep.CurrentStage))
        {
            DiagnosticsStageText = rep.CurrentStage;
        }
        if (!string.IsNullOrWhiteSpace(rep.FinalVerdict))
        {
            DiagnosticsVerdictText = rep.FinalVerdict;
        }
        if (!string.IsNullOrWhiteSpace(rep.ReportMarkdownPath))
        {
            DiagnosticsReportPathDisplay = $"Отчёт сохранён: {rep.ReportMarkdownPath}";
        }
        if (rep.Comparison?.Rows?.Count > 0)
        {
            ApplyRenderBenchmarkReport(rep.Comparison);
        }
    }

    [RelayCommand]
    private void DismissNotificationBanner() => Notifications.DismissBanner();

    [RelayCommand]
    private void DismissToast() => Notifications.DismissToast();

    [RelayCommand]
    private void ToggleNotificationsPopup() => Notifications.TogglePopup();

    [RelayCommand]
    private void ClearAllNotifications() => Notifications.ClearAll();

    partial void OnSelectedVramGpuFilterChanged(string value) => ApplyVramResourceFilters();
    partial void OnSelectedVramStateFilterChanged(string value) => ApplyVramResourceFilters();

    [RelayCommand]
    private void Navigate(string? page)
    {
        if (!string.IsNullOrWhiteSpace(page))
        {
            CurrentPage = page;
            if (page == "VramManager" && IsRuntimeActive)
            {
                _ = RefreshVramDetailsInternalAsync();
            }
            else if (page == "PerformanceLab" && IsRuntimeActive)
            {
                _ = RefreshTransferStatusInternalAsync();
            }
        }
    }

    [RelayCommand]
    private async Task RunTransferBenchmarkAsync()
    {
        if (!IsRuntimeActive)
        {
            BenchmarkVerdict = "Сначала запустите Runtime на вкладке Overview, чтобы выполнить реальный замер.";
            return;
        }
        if (IsBenchmarkRunning) return;

        IsBenchmarkRunning = true;
        BenchmarkProgress = 5;
        BenchmarkButtonText = "Выполняется замер...";
        BenchmarkVerdict = "Идёт реальный тест обмена Vulkan (4 / 16 / 64 / 128 МБ через Staging + VkFence)...";
        BenchmarkRows.Clear();

        try
        {
            var initial = await _ipc.StartTransferBenchmarkAsync();
            if (initial is null)
            {
                BenchmarkVerdict = "Не удалось запустить бенчмарк в CrossFireCore.";
                return;
            }
            ApplyBenchmarkReport(initial);

            // Poll progress smoothly until completed (up to 60s)
            for (int tick = 0; tick < 150; tick++)
            {
                await Task.Delay(400);
                var rep = await _ipc.GetTransferBenchmarkAsync();
                if (rep is null) break;
                ApplyBenchmarkReport(rep);
                if (!rep.Running) break;
            }

            await RefreshTransferStatusInternalAsync();
            if (BenchmarkReport is { Completed: true })
            {
                Notifications.Push(NotificationSeverity.Success, "Benchmark передачи завершён",
                    $"Пиковая скорость: {BenchmarkReport.PeakBandwidthGBps:F2} ГБ/с • Средняя задержка: {BenchmarkReport.AvgLatencyMs:F2} мс",
                    autoDismiss: true);
            }
        }
        finally
        {
            IsBenchmarkRunning = false;
            BenchmarkButtonText = "Запустить Benchmark передачи";
        }
    }

    private async Task RefreshTransferStatusInternalAsync()
    {
        var st = await _ipc.GetTransferStatusAsync();
        if (st is not null)
        {
            ApplyTransferStatus(st);
        }
    }

    private void ApplyTransferStatus(TransferStatusDto st)
    {
        TransferStatus = st;
        if (st.HasMeasuredMetrics && st.TransferBandwidthGBps > 0.0)
        {
            TransferStatusDisplay = $"{st.TransferBandwidthGBps:F2} ГБ/с";
            SyncLatencyDisplay = $"{st.SyncLatencyMs:F2} мс";
        }
        else if (st.Initialized)
        {
            TransferStatusDisplay = "Готов (ОЗУ)";
            SyncLatencyDisplay = "Готов";
        }
        else
        {
            TransferStatusDisplay = "Н/Д";
            SyncLatencyDisplay = "Н/Д";
        }

        SyncRouteSubtitle = st.P2p.P2pSupported
            ? "Прямой мост PCIe P2P (VkFence)"
            : st.HasSecondaryDevice
                ? "Обмен через ОЗУ (Staging + VkFence)"
                : "Обмен GPU ↔ ОЗУ (Single GPU)";
    }

    private void ApplyBenchmarkReport(TransferBenchmarkReportDto report)
    {
        BenchmarkReport = report;
        BenchmarkProgress = Math.Clamp(report.ProgressPercent, 0, 100);
        if (!string.IsNullOrWhiteSpace(report.UserVerdict))
        {
            BenchmarkVerdict = report.UserVerdict;
        }
        if (report.PeakBandwidthGBps > 0)
        {
            BenchmarkPeakDisplay = $"{report.PeakBandwidthGBps:F2} ГБ/с";
            BenchmarkAvgLatencyDisplay = $"{report.AvgLatencyMs:F2} мс";
            BenchmarkP95LatencyDisplay = $"{report.P95LatencyMs:F2} мс";
        }

        double maxSpeed = Math.Max(0.1, report.Rows.Select(r => Math.Max(r.RoundtripGBps, Math.Max(r.ReadbackGBps, r.UploadGBps))).DefaultIfEmpty(1.0).Max());
        BenchmarkRows.Clear();
        foreach (var row in report.Rows)
        {
            row.VisualBarPercent = Math.Clamp((row.RoundtripGBps / maxSpeed) * 100.0, 4.0, 100.0);
            BenchmarkRows.Add(row);
        }
    }

    [RelayCommand]
    private async Task ApplyColdCacheSliderAsync()
    {
        if (!IsRuntimeActive)
        {
            VramActionStatus = "Запустите Runtime для изменения бюджета Cold Texture Cache";
            return;
        }
        int clamped = Math.Clamp(ColdCacheSliderMb, 0, 1024);
        ColdCacheSliderMb = clamped;
        ColdCacheMaxMb = clamped;

        var s = BuildSettingsModel();
        s.ColdCacheMaxMb = clamped;
        _db.SaveSettings(s);

        var updated = await _ipc.SetColdCacheMaxAsync(clamped);
        if (updated is not null)
        {
            ApplyVramSummary(updated);
            await RefreshVramDetailsInternalAsync();
            VramActionStatus = $"Лимит Cold Texture Cache установлен: {clamped} МБ";
            Notifications.Push(NotificationSeverity.Info, "Cold Texture Cache",
                $"Потолок холодного кэша обновлён: {clamped} МБ (адаптивный: {ColdCacheAdaptiveBudgetDisplay})", autoDismiss: true);
        }
    }

    [RelayCommand]
    private async Task SeedVramWorkloadAsync()
    {
        if (!IsRuntimeActive)
        {
            VramActionStatus = "Запустите Runtime для регистрации тестовой нагрузки";
            return;
        }
        var (ok, added, vram) = await _ipc.SeedVramWorkloadAsync(highPressure: false);
        if (ok)
        {
            if (vram is not null) ApplyVramSummary(vram);
            await RefreshVramDetailsInternalAsync();
            VramActionStatus = $"Добавлено тестовых ресурсов: {added} (Local-first распределение)";
            Notifications.Push(NotificationSeverity.Success, "VRAM Workload",
                $"Зарегистрировано {added} тестовых ресурсов в Resource Catalog", autoDismiss: true);
        }
    }

    [RelayCommand]
    private async Task SeedHighPressureWorkloadAsync()
    {
        if (!IsRuntimeActive)
        {
            VramActionStatus = "Запустите Runtime для теста давления VRAM";
            return;
        }
        var (ok, added, vram) = await _ipc.SeedVramWorkloadAsync(highPressure: true);
        if (ok)
        {
            if (vram is not null) ApplyVramSummary(vram);
            await RefreshVramDetailsInternalAsync();
            VramActionStatus = $"Стресс-нагрузка (+{added} ресурсов): сработало вытеснение/оффлоад при давлении VRAM";
            Notifications.Push(NotificationSeverity.Warning, "VRAM High Pressure",
                $"Добавлено {added} тяжёлых ресурсов — проверьте миграции на GPU 1 / System RAM", autoDismiss: true);
        }
    }

    [RelayCommand]
    private async Task RebalanceVramAsync()
    {
        if (!IsRuntimeActive)
        {
            Notifications.Push(NotificationSeverity.Warning, "Runtime не запущен",
                "Сначала запустите Runtime на вкладке Overview.", autoDismiss: true);
            return;
        }
        var (ok, migrations, evictions, vram) = await _ipc.RebalanceVramAsync();
        if (ok)
        {
            if (vram is not null) ApplyVramSummary(vram);
            await RefreshVramDetailsInternalAsync();

            if (migrations > 0 || evictions > 0)
            {
                VramActionStatus = $"Ребалансировка выполнена: перенесено {migrations}, выгружено в ОЗУ {evictions}";
                Notifications.Push(NotificationSeverity.Success, "Ребалансировка выполнена",
                    $"Перенесено ресурсов: {migrations} • Выгружено в ОЗУ: {evictions}", autoDismiss: true);
            }
            else
            {
                double maxPressure = VramPools.Count > 0 ? VramPools.Max(p => p.PressurePercent) : 0.0;
                VramActionStatus = $"Ребалансировка не требуется: нагрузка на память в норме ({maxPressure:F0}%)";
                Notifications.Push(NotificationSeverity.Info, "Ребалансировка не требуется",
                    $"Нагрузка на видеопамять в норме ({maxPressure:F0}% < 78%). Чтобы проверить перенос, нажмите «+ Нагрузка (Давление)».", autoDismiss: true);
            }
        }
    }

    [RelayCommand]
    private async Task ClearVramCatalogAsync()
    {
        if (!IsRuntimeActive) return;
        var vram = await _ipc.ClearVramCatalogAsync();
        if (vram is not null)
        {
            ApplyVramSummary(vram);
            await RefreshVramDetailsInternalAsync();
            VramActionStatus = "Каталог ресурсов VRAM очищен";
        }
    }

    [RelayCommand]
    private async Task EvictResourceAsync(ResourceCatalogItemDto? item)
    {
        var target = item ?? SelectedVramResource;
        if (!IsRuntimeActive || target is null) return;
        if (await _ipc.EvictVramResourceAsync(target.Id))
        {
            await RefreshVramDetailsInternalAsync();
            VramActionStatus = $"Ресурс «{target.Name}» вытеснен в System RAM";
        }
    }

    [RelayCommand]
    private async Task MigrateResourceToPrimaryAsync(ResourceCatalogItemDto? item)
    {
        var target = item ?? SelectedVramResource;
        if (!IsRuntimeActive || target is null) return;
        if (await _ipc.MigrateVramResourceAsync(target.Id, "ResidentPrimary"))
        {
            await RefreshVramDetailsInternalAsync();
            VramActionStatus = $"Ресурс «{target.Name}» перенесён на GPU 0 (Primary)";
        }
        else
        {
            VramActionStatus = $"Не удалось перенести «{target.Name}» на GPU 0 (недостаточно бюджета или cooldown)";
        }
    }

    [RelayCommand]
    private async Task MigrateResourceToSecondaryAsync(ResourceCatalogItemDto? item)
    {
        var target = item ?? SelectedVramResource;
        if (!IsRuntimeActive || target is null) return;
        if (await _ipc.MigrateVramResourceAsync(target.Id, "ResidentSecondary"))
        {
            await RefreshVramDetailsInternalAsync();
            VramActionStatus = $"Ресурс «{target.Name}» перенесён на GPU 1 (Secondary)";
        }
        else
        {
            VramActionStatus = HasSecondaryGpu
                ? $"Не удалось перенести «{target.Name}» на GPU 1 (лимит бюджета или cooldown)"
                : "GPU 1 (Secondary) отсутствует в системе";
        }
    }

    private async Task RefreshVramDetailsInternalAsync()
    {
        var details = await _ipc.GetVramDetailsAsync();
        if (details is null) return;
        var (vram, resources) = details.Value;
        ApplyVramSummary(vram);

        VramResources.Clear();
        foreach (var r in resources)
        {
            VramResources.Add(r);
        }
        ApplyVramResourceFilters();
    }

    private void ApplyVramSummary(VramSummaryDto vram)
    {
        VramSummary = vram;
        VramPools.Clear();
        foreach (var p in vram.Pools)
        {
            VramPools.Add(p);
        }
        double curMb = vram.ColdCacheCurrentBytes / (1024.0 * 1024.0);
        double maxMb = vram.ColdCacheTargetMaxBytes / (1024.0 * 1024.0);
        double adaptMb = vram.ColdCacheAdaptiveBudgetBytes / (1024.0 * 1024.0);
        ColdCacheSummary = $"{curMb:F0} / {maxMb:F0} МБ (Адаптивный потолок: {adaptMb:F0} МБ)";
        ColdCacheAdaptiveBudgetDisplay = $"{adaptMb:F0} МБ";
    }

    private void ApplyVramResourceFilters()
    {
        var selectedId = SelectedVramResource?.Id;
        FilteredVramResources.Clear();
        foreach (var r in VramResources)
        {
            if (SelectedVramGpuFilter == "GPU 0" && r.AssignedGpu != 0) continue;
            if (SelectedVramGpuFilter == "GPU 1" && r.AssignedGpu != 1) continue;
            if (SelectedVramStateFilter != "Все состояния" && r.ResidencyDisplay != SelectedVramStateFilter) continue;
            FilteredVramResources.Add(r);
        }
        if (selectedId.HasValue)
        {
            SelectedVramResource = FilteredVramResources.FirstOrDefault(r => r.Id == selectedId.Value);
        }
    }

    [RelayCommand]
    private async Task StartRuntimeAsync()
    {
        if (IsBusy) return;
        IsBusy = true;
        IsStartingRuntime = true;
        StartButtonLabel = "Запуск Runtime...";
        RuntimeStateKey = "Starting";
        RuntimeStatusText = "Запуск...";
        StatusBannerError = string.Empty;
        Notifications.SetPersistentStatus(NotificationSeverity.Info, "Запуск Runtime", "Инициализация CrossFireCore (DXGI + Vulkan + PDH)...");
        try
        {
            AppendUiLog("INFO", "Runtime", "Запуск CrossFireCore (C++20)...");
            var settings = BuildSettingsModel();
            var (started, msg) = await _ipc.StartCoreAsync(settings);
            if (!started)
            {
                IsRuntimeActive = false;
                RuntimeStateKey = "Error";
                RuntimeStatusText = "Ошибка";
                RuntimeBannerTitle = "Core недоступен";
                RuntimeBannerSubtitle = msg;
                StatusBannerError = msg;
                AppendUiLog("ERROR", "Runtime", msg);
                Notifications.SetPersistentStatus(NotificationSeverity.Error, "Ошибка запуска Core", msg);
                return;
            }

            IsRuntimeActive = true;
            RuntimeStateKey = "Active";
            RuntimeStatusText = "Активен";
            AppendUiLog("INFO", "Runtime", msg);

            await _ipc.ApplyConfigAsync(settings);
            await RefreshHardwareInternalAsync();
            await PollTickAsync();

            _pollTimer.Interval = TimeSpan.FromMilliseconds(PollingIntervalMs);
            _pollTimer.Start();
        }
        finally
        {
            IsStartingRuntime = false;
            StartButtonLabel = "Запустить Runtime";
            IsBusy = false;
        }
    }

    [RelayCommand]
    private async Task StopRuntimeAsync()
    {
        if (IsBusy) return;
        IsBusy = true;
        IsStoppingRuntime = true;
        StopButtonLabel = "Остановка...";
        try
        {
            _pollTimer.Stop();
            await _ipc.StopCoreAsync();
            IsRuntimeActive = false;
            RuntimeStateKey = "Stopped";
            RuntimeStatusText = "Остановлен";
            RenderModeHeader = "GPU Detection";
            RenderModeCardTitle = "Остановлен";
            RenderModeCardSubtitle = "Мониторинг и телеметрия приостановлены";
            RuntimeBannerTitle = "Runtime остановлен";
            RuntimeBannerSubtitle = "Мониторинг приостановлен пользователем";
            PrimaryGpuCard.UpdateTelemetry(null);
            SecondaryGpuCard.UpdateTelemetry(null);
            AppendUiLog("INFO", "Runtime", "CrossFireCore остановлен");
            Notifications.SetPersistentStatus(NotificationSeverity.Warning, "Runtime остановлен", "Мониторинг приостановлен пользователем");
        }
        finally
        {
            IsStoppingRuntime = false;
            StopButtonLabel = "Остановить Runtime";
            IsBusy = false;
        }
    }

    [RelayCommand]
    private async Task RescanHardwareAsync()
    {
        if (!IsRuntimeActive)
        {
            AppendUiLog("WARN", "Hardware", "Сначала запустите Runtime для сканирования видеокарт");
            return;
        }

        IsBusy = true;
        try
        {
            AppendUiLog("INFO", "Hardware", "Выполняется повторное сканирование DXGI / Vulkan / PCIe...");
            await _ipc.RescanHardwareAsync();
            await RefreshHardwareInternalAsync();
            await PollTickAsync();
        }
        finally
        {
            IsBusy = false;
        }
    }

    [RelayCommand]
    private async Task ApplyGpuRolesAsync()
    {
        if (!IsRuntimeActive || SelectedPrimaryOption is null) return;

        uint primaryId = SelectedPrimaryOption.Id;
        uint? secondaryId = SelectedSecondaryOption is not null && SelectedSecondaryOption.Id != primaryId
            ? SelectedSecondaryOption.Id
            : null;

        bool ok = await _ipc.SetGpuRolesAsync(primaryId, secondaryId);
        if (ok)
        {
            var s = BuildSettingsModel();
            s.PreferredPrimaryGpuId = primaryId;
            s.PreferredSecondaryGpuId = secondaryId;
            _db.SaveSettings(s);
            AppendUiLog("INFO", "Hardware", $"Роли GPU обновлены: Primary=GPU {primaryId}, Secondary={(secondaryId.HasValue ? $"GPU {secondaryId}" : "Нет")}");
            await RefreshHardwareInternalAsync();
            await PollTickAsync();
        }
        else
        {
            AppendUiLog("ERROR", "Hardware", "Не удалось применить выбранные роли GPU");
        }
    }

    [RelayCommand]
    private async Task SaveSettingsAsync()
    {
        PollingIntervalMs = Math.Clamp(PollingIntervalMs, 250, 10000);
        ColdCacheMaxMb = Math.Clamp(ColdCacheMaxMb, 0, 1024);
        ColdCacheSliderMb = ColdCacheMaxMb;
        VramPressureThresholdPercent = Math.Clamp(VramPressureThresholdPercent, 55, 90);
        Notifications.ToastsEnabled = ShowToastNotifications;

        var model = BuildSettingsModel();
        _db.SaveSettings(model);

        _pollTimer.Interval = TimeSpan.FromMilliseconds(PollingIntervalMs);
        if (IsRuntimeActive)
        {
            await _ipc.ApplyConfigAsync(model);
            await ApplyAssistProfileToCoreAsync(SelectedActiveProfile);
        }

        SettingsSaveStatus = $"Настройки сохранены и применены ({DateTime.Now:HH:mm:ss})";
        AppendUiLog("INFO", "Settings", $"Сохранены настройки: poll={PollingIntervalMs}мс, log={SelectedLogLevel}, coldCacheMax={ColdCacheMaxMb}МБ, profile={SelectedActiveProfile}");
        Notifications.Push(NotificationSeverity.Success, "Настройки сохранены",
            $"Профиль: {SelectedActiveProfile} • Кэш: {ColdCacheMaxMb} МБ • Опрос: {PollingIntervalMs} мс", autoDismiss: true);
    }

    [RelayCommand]
    private async Task ResetSettingsToDefaultAsync()
    {
        var confirm = MessageBox.Show(
            "Сбросить все настройки CrossFire Reborn к заводским значениям по умолчанию?",
            "Сброс настроек",
            MessageBoxButton.YesNo,
            MessageBoxImage.Question);
        if (confirm != MessageBoxResult.Yes) return;

        var def = new AppSettingsModel();
        _isLoadingSettings = true;
        try
        {
            PollingIntervalMs = def.PollingIntervalMs;
            SelectedLogLevel = def.LogLevel;
            AutoStartRuntime = def.AutoStartRuntime;
            SelectedActiveProfile = def.ActiveProfile;
            ColdCacheMaxMb = def.ColdCacheMaxMb;
            ColdCacheSliderMb = def.ColdCacheMaxMb;
            VramPressureThresholdPercent = def.VramPressureThresholdPercent;
            TextureQualityIndex = def.TextureQuality;
            TextureTrimThresholdPercent = def.TextureTrimThresholdPercent;
            FrameProtectionEnabled = def.FrameProtectionEnabled;
            HysteresisEnabled = def.HysteresisEnabled;
            ShowToastNotifications = def.ShowToastNotifications;
            Notifications.ToastsEnabled = def.ShowToastNotifications;
            ActiveProfileDescription = GetProfileDescription(def.ActiveProfile);
        }
        finally
        {
            _isLoadingSettings = false;
        }

        await SaveSettingsAsync();
        Notifications.Push(NotificationSeverity.Info, "Настройки сброшены", "Восстановлены заводские параметры по умолчанию.", autoDismiss: true);
    }

    [RelayCommand]
    private void AddGameProfile()
    {
        var dlg = new OpenFileDialog
        {
            Title = "Выберите исполняемый файл игры или приложения (.exe)",
            Filter = "Исполняемые файлы (*.exe)|*.exe|Все файлы (*.*)|*.*"
        };

        if (dlg.ShowDialog() == true)
        {
            var profile = new GameProfileModel
            {
                Name = Path.GetFileNameWithoutExtension(dlg.FileName),
                ExecutablePath = dlg.FileName,
                AssistMode = "Авто (Фаза 5)",
                FsrEnabled = false,
                TargetResolution = "Нативное",
                Notes = "Профиль готов; инъекция/рендер подключаются на Фазах 5–6"
            };
            _db.UpsertGameProfile(profile);
            LoadGameProfilesFromDb();
            AppendUiLog("INFO", "GameLibrary", $"Добавлен профиль: {profile.Name}");
        }
    }

    [RelayCommand]
    private void ScanGames()
    {
        // Real non-fake local scan for Steam common game folders on local drives
        var candidateRoots = new List<string>
        {
            @"C:\Program Files (x86)\Steam\steamapps\common",
            @"D:\SteamLibrary\steamapps\common",
            @"E:\SteamLibrary\steamapps\common",
            @"G:\SteamLibrary\steamapps\common"
        };

        int added = 0;
        foreach (var root in candidateRoots)
        {
            if (!Directory.Exists(root)) continue;
            try
            {
                foreach (var gameDir in Directory.GetDirectories(root))
                {
                    var exes = Directory.GetFiles(gameDir, "*.exe", SearchOption.TopDirectoryOnly)
                        .Where(f => !Path.GetFileName(f).Contains("unins", StringComparison.OrdinalIgnoreCase)
                                 && !Path.GetFileName(f).Contains("crash", StringComparison.OrdinalIgnoreCase))
                        .ToList();
                    if (exes.Count == 0) continue;

                    var mainExe = exes.OrderByDescending(f => new FileInfo(f).Length).First();
                    var name = Path.GetFileName(gameDir);
                    _db.UpsertGameProfile(new GameProfileModel
                    {
                        Name = name,
                        ExecutablePath = mainExe,
                        AssistMode = "Авто (Фаза 5)",
                        FsrEnabled = false,
                        TargetResolution = "Нативное",
                        Notes = "Найдено при сканировании SteamLibrary"
                    });
                    added++;
                }
            }
            catch
            {
                // skip inaccessible directories
            }
        }

        LoadGameProfilesFromDb();
        CurrentPage = "GameLibrary";
        AppendUiLog("INFO", "GameLibrary", added > 0
            ? $"Сканирование завершено: добавлено/обновлено профилей — {added}"
            : "Сканирование завершено: папки SteamLibrary не найдены. Вы можете добавить .exe вручную.");
    }

    [RelayCommand]
    private void DeleteGameProfile(GameProfileModel? profile)
    {
        if (profile is null) return;
        _db.DeleteGameProfile(profile.Id);
        LoadGameProfilesFromDb();
        AppendUiLog("INFO", "GameLibrary", $"Удалён профиль: {profile.Name}");
    }

    [RelayCommand]
    private void ClearLogsView()
    {
        Logs.Clear();
    }

    private async Task RefreshHardwareInternalAsync()
    {
        var hw = await _ipc.GetHardwareAsync();
        if (hw is null) return;

        var (gpus, multiGpu) = hw.Value;
        DetectedGpus.Clear();
        foreach (var g in gpus)
        {
            DetectedGpus.Add(g);
        }

        MultiGpuCaps = multiGpu;

        var primary = gpus.FirstOrDefault(g => g.Role == "Primary") ?? gpus.FirstOrDefault();
        var secondary = gpus.FirstOrDefault(g => g.Role == "Secondary");

        PrimaryGpuCard.UpdateHardware(primary);
        SecondaryGpuCard.UpdateHardware(secondary);
        HasSecondaryGpu = secondary is not null;

        SelectedPrimaryOption = primary;
        SelectedSecondaryOption = secondary;

        int detectedCount = gpus.Count;
        int activeSlots = (primary is not null ? 1 : 0) + (secondary is not null ? 1 : 0);
        GpuCountBadge = $"{activeSlots} / {Math.Max(detectedCount, 2)}";

        if (primary is not null && secondary is not null)
        {
            bool bothDiscrete = !primary.IsIntegrated && !secondary.IsIntegrated;
            RuntimeBannerTitle = "Система готова";
            RuntimeBannerSubtitle = $"Мониторинг 2 GPU активен • {primary.Vendor} + {secondary.Vendor}";
            RenderModeHeader = bothDiscrete ? "Dual GPU Monitoring" : "Dual GPU Monitoring";
            RenderModeCardTitle = "Dual GPU Monitoring";
            RenderModeCardSubtitle = "Раздельные пулы памяти • Multi-GPU рендер не активен (Фаза 6)";
            Notifications.SetPersistentStatus(NotificationSeverity.Success, RuntimeBannerTitle, RuntimeBannerSubtitle);
        }
        else if (primary is not null)
        {
            RuntimeBannerTitle = "Система готова (Single GPU)";
            RuntimeBannerSubtitle = "Мониторинг 1 GPU активен • Вторая видеокарта отсутствует";
            RenderModeHeader = "GPU Monitoring";
            RenderModeCardTitle = "GPU Monitoring (Single)";
            RenderModeCardSubtitle = "Вторая видеокарта не обнаружена • Мониторинг активен";
            Notifications.SetPersistentStatus(NotificationSeverity.Success, RuntimeBannerTitle, RuntimeBannerSubtitle);
        }
        else
        {
            RuntimeBannerTitle = "GPU не обнаружены";
            RuntimeBannerSubtitle = "DXGI не вернул аппаратных видеоадаптеров";
            RenderModeHeader = "GPU Not Available";
            RenderModeCardTitle = "GPU не обнаружены";
            RenderModeCardSubtitle = "Нет доступных графических адаптеров";
            Notifications.SetPersistentStatus(NotificationSeverity.Error, RuntimeBannerTitle, RuntimeBannerSubtitle);
        }

        var vkVersions = gpus.Where(g => g.Vulkan.Supported).Select(g => g.Vulkan.ApiVersion).Distinct().ToList();
        ApiSummary = vkVersions.Count > 0 ? $"Vulkan {vkVersions[0]} + DXGI" : "DXGI 1.6 (Vulkan Н/Д)";
    }

    private async Task PollTickAsync()
    {
        if (_pollInFlight || !IsRuntimeActive) return;
        _pollInFlight = true;
        try
        {
            var result = await _ipc.GetTelemetryAsync();
            if (result is null)
            {
                // Core disconnected unexpectedly
                IsRuntimeActive = false;
                RuntimeStatusText = "Отключён";
                RuntimeBannerTitle = "Потеряна связь с Core";
                RuntimeBannerSubtitle = "Named Pipe недоступен. Перезапустите Runtime.";
                _pollTimer.Stop();
                AppendUiLog("WARN", "IPC", "Связь с CrossFireCore потеряна");
                return;
            }

            var (snap, vram, transfer, streaming, assist, render, scheduler, gameFps) = result.Value;
            if (transfer is not null)
            {
                ApplyTransferStatus(transfer);
            }
            if (streaming is not null)
            {
                StreamingMetrics = streaming;
            }
            if (assist is not null)
            {
                DualAssistStatus = assist;
            }
            if (scheduler is not null)
            {
                ApplySchedulerDecision(scheduler);
            }
            if (render is not null)
            {
                ApplyRenderMetrics(render);
            }
            if (gameFps is not null)
            {
                ApplyGameFpsMetrics(gameFps);
            }
            await PollGameProcessesAsync();

            // Update CPU & RAM
            CpuUsagePercent = snap.CpuUsagePercent ?? 0.0;
            CpuUsageDisplay = snap.CpuUsagePercent.HasValue ? $"{Math.Round(CpuUsagePercent):F0}%" : "Н/Д";

            if (snap.SystemRamTotalBytes > 0)
            {
                double ramUsed = snap.SystemRamUsedBytes / (1024.0 * 1024.0 * 1024.0);
                double ramTotal = snap.SystemRamTotalBytes / (1024.0 * 1024.0 * 1024.0);
                SystemRamSummary = $"{ramUsed:F1} / {ramTotal:F1} ГБ";
            }

            // Update Primary & Secondary GPU cards
            var pSample = PrimaryGpuCard.IsPresent ? snap.Gpus.FirstOrDefault(s => s.GpuId == PrimaryGpuCard.GpuId) : null;
            var sSample = SecondaryGpuCard.IsPresent ? snap.Gpus.FirstOrDefault(s => s.GpuId == SecondaryGpuCard.GpuId) : null;

            PrimaryGpuCard.UpdateTelemetry(pSample);
            SecondaryGpuCard.UpdateTelemetry(sSample);

            // Real thermal alert if any GPU exceeds 82°C
            var hotGpu = snap.Gpus.FirstOrDefault(g => g.TemperatureCelsius is >= 82.0);
            if (hotGpu is not null && !_highTempNotified)
            {
                _highTempNotified = true;
                Notifications.Push(NotificationSeverity.Warning, "Высокая температура GPU",
                    $"GPU {hotGpu.GpuId}: {hotGpu.TemperatureCelsius:F0} °C — проверьте охлаждение");
            }
            else if (hotGpu is null)
            {
                _highTempNotified = false;
            }

            // Honest proportional GPU workload bar on real 0..100% capacity scale (never fakes 50/50 or 100/0!)
            double g0 = PrimaryGpuCard.IsPresent ? Math.Clamp(PrimaryGpuCard.UsagePercent, 0.0, 100.0) : 0.0;
            double g1 = SecondaryGpuCard.IsPresent ? Math.Clamp(SecondaryGpuCard.UsagePercent, 0.0, 100.0) : 0.0;
            if (!SecondaryGpuCard.IsPresent)
            {
                Gpu0LoadShare = g0;
                Gpu1LoadShare = 0.0;
                IdleLoadShare = Math.Max(0.0, 100.0 - g0);
                Gpu0ShareLabel = $"GPU 0: {PrimaryGpuCard.UsageDisplay}";
                Gpu1ShareLabel = "GPU 1: Отсутствует";
            }
            else
            {
                // Combined 2-GPU capacity = 200%, mapped proportionally to 0..100% bar width
                // Example: GPU0=0%, GPU1=24% -> Blue=0%, Red=12%, Idle=88%
                Gpu0LoadShare = g0 / 2.0;
                Gpu1LoadShare = g1 / 2.0;
                IdleLoadShare = Math.Max(0.0, 100.0 - Gpu0LoadShare - Gpu1LoadShare);
                Gpu0ShareLabel = $"GPU 0: {PrimaryGpuCard.UsageDisplay}";
                Gpu1ShareLabel = $"GPU 1: {SecondaryGpuCard.UsageDisplay}";
            }

            // Separate physical Dedicated VRAM pools vs Shared GPU Memory — NEVER merge Dedicated + Shared!
            const double gb = 1024.0 * 1024.0 * 1024.0;
            var poolParts = new List<string>();
            foreach (var gpuInfo in DetectedGpus.Take(2))
            {
                var sample = snap.Gpus.FirstOrDefault(s => s.GpuId == gpuInfo.Id);
                if (sample is null) continue;

                ulong budget = sample.VramBudgetBytes > 0 ? sample.VramBudgetBytes : sample.VramDedicatedTotalBytes;
                double usedGb = sample.VramUsageBytes / gb;
                double budgetGb = budget / gb;
                if (gpuInfo.IsIntegrated)
                {
                    poolParts.Add($"Shared (GPU {gpuInfo.Id}): {usedGb:F2}/{budgetGb:F2} ГБ");
                }
                else
                {
                    poolParts.Add($"VRAM (GPU {gpuInfo.Id}): {usedGb:F2}/{budgetGb:F2} ГБ");
                }
            }
            MemoryPoolsBottomSummary = poolParts.Count > 0 ? string.Join("  •  ", poolParts) : "VRAM: N/A";
            TotalVramSummary = MemoryPoolsBottomSummary;

            // Update VRAM pools (and full catalog if user is viewing VRAM Manager)
            if (vram is not null)
            {
                ApplyVramSummary(vram);
            }
            if (CurrentPage == "VramManager")
            {
                await RefreshVramDetailsInternalAsync();
            }

            // Append live history point
            ResourceHistory.Add(new TelemetryPoint
            {
                Gpu0 = g0,
                Gpu1 = g1,
                Cpu = CpuUsagePercent
            });
            while (ResourceHistory.Count > 60)
            {
                ResourceHistory.RemoveAt(0);
            }
            TelemetryHistoryUpdated?.Invoke();

            // Pull new logs from C++ Core
            var newLogs = await _ipc.GetLogsAsync(_lastLogSeq);
            foreach (var entry in newLogs)
            {
                _lastLogSeq = Math.Max(_lastLogSeq, entry.Seq);
                Logs.Insert(0, entry);
                while (Logs.Count > 400)
                {
                    Logs.RemoveAt(Logs.Count - 1);
                }
            }
        }
        catch (Exception ex)
        {
            App.WriteCrashLog("MainViewModel.PollTickAsync", ex);
            AppendUiLog("ERROR", "Telemetry", $"Ошибка обновления телеметрии: {ex.Message}");
        }
        finally
        {
            _pollInFlight = false;
        }
    }

    private void LoadSettingsFromDb()
    {
        _isLoadingSettings = true;
        try
        {
            var s = _db.LoadSettings();
            PollingIntervalMs = s.PollingIntervalMs;
            SelectedLogLevel = s.LogLevel;
            AutoStartRuntime = s.AutoStartRuntime;
            SelectedActiveProfile = AvailableProfiles.Contains(s.ActiveProfile) ? s.ActiveProfile : AvailableProfiles[0];
            ActiveProfileDescription = GetProfileDescription(SelectedActiveProfile);
            ColdCacheMaxMb = s.ColdCacheMaxMb;
            ColdCacheSliderMb = Math.Clamp(s.ColdCacheMaxMb, 0, 1024);
            VramPressureThresholdPercent = s.VramPressureThresholdPercent;
            TextureQualityIndex = Math.Clamp(s.TextureQuality, 0, 2);
            TextureTrimThresholdPercent = s.TextureTrimThresholdPercent;
            FrameProtectionEnabled = s.FrameProtectionEnabled;
            HysteresisEnabled = s.HysteresisEnabled;
            ShowToastNotifications = s.ShowToastNotifications;
            Notifications.ToastsEnabled = s.ShowToastNotifications;
            AutoDetectAnyGame = s.AutoDetectAnyGame;
            AutoAddDetectedGamesToLibrary = s.AutoAddDetectedGamesToLibrary;
            MinimizeToTrayOnClose = s.MinimizeToTrayOnClose;
            VulkanLayerEnabled = VulkanLayerRegistrar.IsRegistered();
            RefreshVulkanLayerStatus();
        }
        finally
        {
            _isLoadingSettings = false;
        }
    }

    private void LoadGameProfilesFromDb()
    {
        GameProfiles.Clear();
        foreach (var p in _db.LoadGameProfiles())
        {
            GameProfiles.Add(p);
        }
    }

    private AppSettingsModel BuildSettingsModel() => new()
    {
        PollingIntervalMs = PollingIntervalMs,
        LogLevel = SelectedLogLevel,
        AutoStartRuntime = AutoStartRuntime,
        ActiveProfile = SelectedActiveProfile,
        ColdCacheMaxMb = ColdCacheMaxMb,
        VramPressureThresholdPercent = VramPressureThresholdPercent,
        TextureQuality = TextureQualityIndex,
        TextureTrimThresholdPercent = TextureTrimThresholdPercent,
        FrameProtectionEnabled = FrameProtectionEnabled,
        HysteresisEnabled = HysteresisEnabled,
        ShowToastNotifications = ShowToastNotifications,
        AutoDetectAnyGame = AutoDetectAnyGame,
        AutoAddDetectedGamesToLibrary = AutoAddDetectedGamesToLibrary,
        MinimizeToTrayOnClose = MinimizeToTrayOnClose,
        PreferredPrimaryGpuId = SelectedPrimaryOption?.Id,
        PreferredSecondaryGpuId = SelectedSecondaryOption?.Id
    };

    private void AppendUiLog(string level, string source, string message)
    {
        Logs.Insert(0, new CoreLogEntryDto
        {
            Seq = 0,
            Timestamp = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss.fff"),
            Level = level,
            Source = $"UI.{source}",
            Message = message
        });
        while (Logs.Count > 400)
        {
            Logs.RemoveAt(Logs.Count - 1);
        }
    }

    public void Dispose()
    {
        _pollTimer.Stop();
        _ipc.StopCoreSynchronously();
        _ipc.Dispose();
    }
}
