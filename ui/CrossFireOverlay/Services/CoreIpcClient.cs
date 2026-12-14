using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Text;
using System.Text.Json;
using CrossFireControlCenter.Models;

namespace CrossFireControlCenter.Services;

public sealed class CoreIpcClient : IDisposable
{
    private const string PipeName = "CrossFireRebornCore";
    private readonly SemaphoreSlim _ioLock = new(1, 1);
    private Process? _coreProcess;
    private readonly JsonSerializerOptions _jsonOpts = new() { PropertyNameCaseInsensitive = true };

    public bool IsCoreProcessRunning => _coreProcess is { HasExited: false };
    public string? LastCoreExecutablePath { get; private set; }

    public string? FindCoreExecutable()
    {
        var baseDir = AppDomain.CurrentDomain.BaseDirectory;
        var candidates = new[]
        {
            Path.Combine(baseDir, "CrossFireCore.exe"),
            Path.GetFullPath(Path.Combine(baseDir, @"..\..\..\..\..\core\build\CrossFireCore.exe")),
            Path.GetFullPath(Path.Combine(baseDir, @"..\..\..\..\..\core\build\Release\CrossFireCore.exe")),
            Path.GetFullPath(Path.Combine(baseDir, @"..\..\..\..\core\build\CrossFireCore.exe")),
            Path.GetFullPath(Path.Combine(baseDir, @"..\..\..\..\core\build\Release\CrossFireCore.exe")),
            @"g:\Users\Documents\Antigravity\CrossFireReborn\core\build\CrossFireCore.exe",
            @"g:\Users\Documents\Antigravity\CrossFireReborn\core\build\Release\CrossFireCore.exe"
        };

        foreach (var path in candidates)
        {
            if (File.Exists(path))
            {
                LastCoreExecutablePath = path;
                return path;
            }
        }
        return null;
    }

    public async Task<(bool started, string message)> StartCoreAsync(AppSettingsModel settings)
    {
        // Check if an instance is already listening on the Named Pipe
        if (await PingAsync())
        {
            return (true, "Подключено к запущенному процессу CrossFireCore");
        }

        var exePath = FindCoreExecutable();
        if (exePath is null)
        {
            return (false, "CrossFireCore.exe не найден. Соберите C++-ядро (core/build/CrossFireCore.exe).");
        }

        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = exePath,
                Arguments = $"--poll-ms {settings.PollingIntervalMs} --log-level {settings.LogLevel}",
                UseShellExecute = false,
                CreateNoWindow = true,
                WorkingDirectory = Path.GetDirectoryName(exePath) ?? AppDomain.CurrentDomain.BaseDirectory
            };

            _coreProcess = Process.Start(psi);
            if (_coreProcess is null)
            {
                return (false, "Не удалось запустить процесс CrossFireCore.exe");
            }

            // Wait up to 4 seconds for Named Pipe server to initialize
            for (int i = 0; i < 20; i++)
            {
                await Task.Delay(200);
                if (_coreProcess.HasExited)
                {
                    return (false, $"CrossFireCore.exe завершился с кодом {_coreProcess.ExitCode}");
                }
                if (await PingAsync())
                {
                    return (true, $"CrossFireCore запущен (PID {_coreProcess.Id})");
                }
            }

            return (false, "Таймаут ожидания Named Pipe от CrossFireCore");
        }
        catch (Exception ex)
        {
            return (false, $"Ошибка запуска CrossFireCore: {ex.Message}");
        }
    }

    public async Task StopCoreAsync()
    {
        try
        {
            await SendRawAsync("{\"cmd\":\"shutdown\"}", timeoutMs: 900).ConfigureAwait(false);
        }
        catch
        {
            // Core may already be disconnected
        }

        if (_coreProcess is { HasExited: false })
        {
            try
            {
                if (!_coreProcess.WaitForExit(1200))
                {
                    _coreProcess.Kill(entireProcessTree: true);
                }
            }
            catch
            {
                // ignore
            }
        }
        _coreProcess?.Dispose();
        _coreProcess = null;
    }

    /// <summary>
    /// Deadlock-free synchronous shutdown safe to call from WPF OnClosed/Dispose without blocking SynchronizationContext.
    /// </summary>
    public void StopCoreSynchronously()
    {
        try
        {
            Task.Run(() => StopCoreAsync()).Wait(1800);
        }
        catch
        {
            // Fallback force-kill if pipe hung
        }

        if (_coreProcess is { HasExited: false })
        {
            try { _coreProcess.Kill(entireProcessTree: true); } catch { }
        }
        _coreProcess?.Dispose();
        _coreProcess = null;
    }

    public async Task<bool> PingAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"ping\"}", timeoutMs: 800);
        if (resp is null) return false;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            return doc.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }
        catch
        {
            return false;
        }
    }

    public async Task<(List<GpuInfoDto> gpus, MultiGpuCapsDto? multiGpu)?> GetHardwareAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"get_hardware\"}");
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return null;

            var gpus = JsonSerializer.Deserialize<List<GpuInfoDto>>(
                doc.RootElement.GetProperty("gpus").GetRawText(), _jsonOpts) ?? new();
            var multiGpu = JsonSerializer.Deserialize<MultiGpuCapsDto>(
                doc.RootElement.GetProperty("multiGpu").GetRawText(), _jsonOpts);
            return (gpus, multiGpu);
        }
        catch
        {
            return null;
        }
    }

    public async Task<(TelemetrySnapshotDto telemetry, VramSummaryDto? vram, TransferStatusDto? transfer, StreamingMetricsDto? streaming, DualAssistStatusDto? assist, FrameMetricsDto? render, SchedulerDecisionDto? scheduler, GameFpsMetricsDto? gameFps)?> GetTelemetryAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"get_telemetry\"}");
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return null;

            var telemetry = JsonSerializer.Deserialize<TelemetrySnapshotDto>(
                doc.RootElement.GetProperty("telemetry").GetRawText(), _jsonOpts);
            VramSummaryDto? vram = null;
            if (doc.RootElement.TryGetProperty("vram", out var vramEl))
            {
                vram = JsonSerializer.Deserialize<VramSummaryDto>(vramEl.GetRawText(), _jsonOpts);
            }
            TransferStatusDto? transfer = null;
            if (doc.RootElement.TryGetProperty("transfer", out var trEl))
            {
                transfer = JsonSerializer.Deserialize<TransferStatusDto>(trEl.GetRawText(), _jsonOpts);
            }
            StreamingMetricsDto? streaming = null;
            if (doc.RootElement.TryGetProperty("streaming", out var stEl))
            {
                streaming = JsonSerializer.Deserialize<StreamingMetricsDto>(stEl.GetRawText(), _jsonOpts);
            }
            DualAssistStatusDto? assist = null;
            if (doc.RootElement.TryGetProperty("assist", out var asEl))
            {
                assist = JsonSerializer.Deserialize<DualAssistStatusDto>(asEl.GetRawText(), _jsonOpts);
            }
            FrameMetricsDto? render = null;
            if (doc.RootElement.TryGetProperty("render", out var rnEl))
            {
                render = JsonSerializer.Deserialize<FrameMetricsDto>(rnEl.GetRawText(), _jsonOpts);
            }
            SchedulerDecisionDto? scheduler = null;
            if (doc.RootElement.TryGetProperty("scheduler", out var scEl))
            {
                scheduler = JsonSerializer.Deserialize<SchedulerDecisionDto>(scEl.GetRawText(), _jsonOpts);
            }
            GameFpsMetricsDto? gameFps = null;
            if (doc.RootElement.TryGetProperty("gameFps", out var gfEl))
            {
                gameFps = JsonSerializer.Deserialize<GameFpsMetricsDto>(gfEl.GetRawText(), _jsonOpts);
            }
            return telemetry is not null ? (telemetry, vram, transfer, streaming, assist, render, scheduler, gameFps) : null;
        }
        catch
        {
            return null;
        }
    }

    public async Task<bool> SetVulkanLayerConfigAsync(bool fsrEnabled, float rcasSharpness)
    {
        var req = JsonSerializer.Serialize(new { cmd = "layer_set_config", fsrEnabled, rcasSharpness });
        var resp = await SendRawAsync(req, timeoutMs: 2000);
        if (resp is null) return false;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            return doc.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }
        catch { return false; }
    }

    public async Task<GameFpsMetricsDto?> SetActiveGameAsync(uint pid, string gameName, string exeName, string apiHint = "")
    {
        var req = JsonSerializer.Serialize(new { cmd = "game_set_active", pid, gameName, exeName, apiHint });
        var resp = await SendRawAsync(req, timeoutMs: 2500);
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return null;
            if (doc.RootElement.TryGetProperty("gameFps", out var gfEl))
            {
                return JsonSerializer.Deserialize<GameFpsMetricsDto>(gfEl.GetRawText(), _jsonOpts);
            }
            return null;
        }
        catch { return null; }
    }

    public async Task<SchedulerDecisionDto?> SetSchedulerStrategyAsync(string strategy)
    {
        var req = JsonSerializer.Serialize(new { cmd = "scheduler_set_strategy", strategy });
        var resp = await SendRawAsync(req);
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("scheduler", out var scEl)) return null;
            return JsonSerializer.Deserialize<SchedulerDecisionDto>(scEl.GetRawText(), _jsonOpts);
        }
        catch { return null; }
    }

    public async Task<RenderBenchmarkReportDto?> StartStrategyBenchmarkAsync()
    {
        var req = JsonSerializer.Serialize(new { cmd = "render_start_strategy_benchmark", framesPerMode = 18u });
        var resp = await SendRawAsync(req, timeoutMs: 3000);
        return ParseRenderBenchmark(resp);
    }

    public async Task<FrameMetricsDto?> StartTestRenderAsync(string mode, string fsrPreset, float sharpness, uint width, uint height)
    {
        var req = JsonSerializer.Serialize(new
        {
            cmd = "render_start",
            mode,
            fsrPreset,
            sharpness,
            outputWidth = width,
            outputHeight = height
        });
        var resp = await SendRawAsync(req, timeoutMs: 3000);
        return ParseRenderMetrics(resp);
    }

    public async Task<FrameMetricsDto?> UpdateRenderConfigAsync(string mode, string fsrPreset, float sharpness, uint width, uint height)
    {
        var req = JsonSerializer.Serialize(new
        {
            cmd = "render_set_config",
            mode,
            fsrPreset,
            sharpness,
            outputWidth = width,
            outputHeight = height
        });
        var resp = await SendRawAsync(req, timeoutMs: 2500);
        return ParseRenderMetrics(resp);
    }

    public async Task<FrameMetricsDto?> StopTestRenderAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"render_stop\"}", timeoutMs: 2500);
        return ParseRenderMetrics(resp);
    }

    public async Task<FrameMetricsDto?> OpenRenderPreviewAsync(bool splitCompare)
    {
        var req = JsonSerializer.Serialize(new { cmd = "render_preview_open", splitCompare });
        var resp = await SendRawAsync(req, timeoutMs: 2500);
        return ParseRenderMetrics(resp);
    }

    public async Task<FrameMetricsDto?> CloseRenderPreviewAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"render_preview_close\"}", timeoutMs: 2500);
        return ParseRenderMetrics(resp);
    }

    public async Task<FrameMetricsDto?> SetRenderSplitCompareAsync(bool enabled)
    {
        var req = JsonSerializer.Serialize(new { cmd = "render_split_compare", enabled });
        var resp = await SendRawAsync(req, timeoutMs: 2000);
        return ParseRenderMetrics(resp);
    }

    public async Task<RenderBenchmarkReportDto?> StartRenderBenchmarkAsync(string fsrPreset, float sharpness, uint width, uint height)
    {
        var req = JsonSerializer.Serialize(new
        {
            cmd = "render_start_benchmark",
            fsrPreset,
            sharpness,
            outputWidth = width,
            outputHeight = height,
            framesPerMode = 20u
        });
        var resp = await SendRawAsync(req, timeoutMs: 3000);
        return ParseRenderBenchmark(resp);
    }

    public async Task<DualGpuMeasureDto?> StartDualMeasureAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"dual_measure_start\",\"frames\":90}", timeoutMs: 3000);
        return ParseDualMeasure(resp);
    }

    public async Task<DualGpuMeasureDto?> GetDualMeasureAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"dual_measure_status\"}", timeoutMs: 2500);
        return ParseDualMeasure(resp);
    }

    private DualGpuMeasureDto? ParseDualMeasure(string? resp)
    {
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("result", out var el)) return null;
            return JsonSerializer.Deserialize<DualGpuMeasureDto>(el.GetRawText(), _jsonOpts);
        }
        catch { return null; }
    }

    public async Task<RenderBenchmarkReportDto?> GetRenderBenchmarkAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"render_get_benchmark\"}", timeoutMs: 2500);
        return ParseRenderBenchmark(resp);
    }

    public async Task<DiagnosticsReportDto?> StartFullDiagnosticsAsync()
    {
        var req = JsonSerializer.Serialize(new
        {
            cmd = "diagnostics_start",
            leakCycles = 15u,
            soakSeconds = 8u,
            benchFrames = 15u
        });
        var resp = await SendRawAsync(req, timeoutMs: 3000);
        return ParseDiagnosticsReport(resp);
    }

    public async Task<DiagnosticsReportDto?> GetDiagnosticsReportAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"diagnostics_get_report\"}", timeoutMs: 2500);
        return ParseDiagnosticsReport(resp);
    }

    private DiagnosticsReportDto? ParseDiagnosticsReport(string? resp)
    {
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("report", out var repEl)) return null;
            return JsonSerializer.Deserialize<DiagnosticsReportDto>(repEl.GetRawText(), _jsonOpts);
        }
        catch { return null; }
    }

    private FrameMetricsDto? ParseRenderMetrics(string? resp)
    {
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("render", out var rnEl)) return null;
            return JsonSerializer.Deserialize<FrameMetricsDto>(rnEl.GetRawText(), _jsonOpts);
        }
        catch { return null; }
    }

    private RenderBenchmarkReportDto? ParseRenderBenchmark(string? resp)
    {
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("report", out var repEl)) return null;
            return JsonSerializer.Deserialize<RenderBenchmarkReportDto>(repEl.GetRawText(), _jsonOpts);
        }
        catch { return null; }
    }

    public async Task<DualAssistStatusDto?> SetAssistModeAsync(string mode)
    {
        var req = JsonSerializer.Serialize(new { cmd = "set_assist_mode", mode });
        var resp = await SendRawAsync(req);
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("assist", out var asEl)) return null;
            return JsonSerializer.Deserialize<DualAssistStatusDto>(asEl.GetRawText(), _jsonOpts);
        }
        catch
        {
            return null;
        }
    }

    public async Task<(bool ok, bool onSecondary, string reason, DualAssistStatusDto? assist)> DispatchComputeAssistTaskAsync()
    {
        var req = JsonSerializer.Serialize(new
        {
            cmd = "assist_dispatch_compute",
            name = "BackgroundPostProcess_Pass",
            payloadBytes = 524288UL,
            estimatedPrimaryMs = 7.5,
            estimatedSecondaryMs = 2.0
        });
        var resp = await SendRawAsync(req, timeoutMs: 3000);
        if (resp is null) return (false, false, "Нет ответа от Core", null);
        try
        {
            using var doc = JsonDocument.Parse(resp);
            bool ok = doc.RootElement.TryGetProperty("ok", out var okEl) && okEl.GetBoolean();
            bool onSec = doc.RootElement.TryGetProperty("executedOnSecondary", out var sEl) && sEl.GetBoolean();
            string reason = doc.RootElement.TryGetProperty("reason", out var rEl) ? (rEl.GetString() ?? string.Empty) : string.Empty;
            DualAssistStatusDto? assist = doc.RootElement.TryGetProperty("assist", out var asEl)
                ? JsonSerializer.Deserialize<DualAssistStatusDto>(asEl.GetRawText(), _jsonOpts)
                : null;
            return (ok, onSec, reason, assist);
        }
        catch
        {
            return (false, false, "Ошибка разбора ответа Core", null);
        }
    }

    public async Task<TransferStatusDto?> GetTransferStatusAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"get_transfer_status\"}");
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return null;
            return JsonSerializer.Deserialize<TransferStatusDto>(
                doc.RootElement.GetProperty("transfer").GetRawText(), _jsonOpts);
        }
        catch
        {
            return null;
        }
    }

    public async Task<TransferBenchmarkReportDto?> StartTransferBenchmarkAsync()
    {
        var req = JsonSerializer.Serialize(new
        {
            cmd = "start_transfer_benchmark",
            sizesMb = new uint[] { 4, 16, 64, 128 },
            iterations = 3
        });
        var resp = await SendRawAsync(req, timeoutMs: 3000);
        return ParseBenchmarkResponse(resp);
    }

    public async Task<TransferBenchmarkReportDto?> GetTransferBenchmarkAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"get_transfer_benchmark\"}", timeoutMs: 2500);
        return ParseBenchmarkResponse(resp);
    }

    private TransferBenchmarkReportDto? ParseBenchmarkResponse(string? resp)
    {
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("report", out var repEl)) return null;
            return JsonSerializer.Deserialize<TransferBenchmarkReportDto>(repEl.GetRawText(), _jsonOpts);
        }
        catch
        {
            return null;
        }
    }

    public async Task<List<CoreLogEntryDto>> GetLogsAsync(ulong afterSeq)
    {
        var req = JsonSerializer.Serialize(new { cmd = "get_logs", afterSeq, maxCount = 200 });
        var resp = await SendRawAsync(req);
        if (resp is null) return new();
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return new();
            return JsonSerializer.Deserialize<List<CoreLogEntryDto>>(
                doc.RootElement.GetProperty("logs").GetRawText(), _jsonOpts) ?? new();
        }
        catch
        {
            return new();
        }
    }

    public async Task<bool> RescanHardwareAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"rescan_hardware\"}", timeoutMs: 4000);
        if (resp is null) return false;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            return doc.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }
        catch
        {
            return false;
        }
    }

    public async Task<bool> SetGpuRolesAsync(uint primaryId, uint? secondaryId)
    {
        var req = JsonSerializer.Serialize(new { cmd = "set_gpu_roles", primaryId, secondaryId });
        var resp = await SendRawAsync(req);
        if (resp is null) return false;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            return doc.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }
        catch
        {
            return false;
        }
    }

    public async Task<bool> ApplyConfigAsync(AppSettingsModel settings)
    {
        var req = JsonSerializer.Serialize(new
        {
            cmd = "set_config",
            pollingIntervalMs = (uint)settings.PollingIntervalMs,
            logLevel = settings.LogLevel,
            coldCacheMaxMb = (uint)settings.ColdCacheMaxMb,
            textureQuality = settings.TextureQuality,
            trimThresholdPct = (uint)settings.TextureTrimThresholdPercent
        });
        var resp = await SendRawAsync(req);
        if (resp is null) return false;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            return doc.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }
        catch
        {
            return false;
        }
    }

    public async Task<(VramSummaryDto vram, List<ResourceCatalogItemDto> resources)?> GetVramDetailsAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"get_vram_summary\"}");
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return null;

            var vram = JsonSerializer.Deserialize<VramSummaryDto>(
                doc.RootElement.GetProperty("vram").GetRawText(), _jsonOpts);
            var resources = doc.RootElement.TryGetProperty("resources", out var resEl)
                ? JsonSerializer.Deserialize<List<ResourceCatalogItemDto>>(resEl.GetRawText(), _jsonOpts) ?? new()
                : new();
            return vram is not null ? (vram, resources) : null;
        }
        catch
        {
            return null;
        }
    }

    public async Task<VramSummaryDto?> SetColdCacheMaxAsync(int maxMb)
    {
        var req = JsonSerializer.Serialize(new { cmd = "vram_set_cold_cache_max", maxMb = (uint)Math.Clamp(maxMb, 0, 1024) });
        var resp = await SendRawAsync(req);
        return ParseVramResponse(resp);
    }

    public async Task<(bool ok, int added, VramSummaryDto? vram)> SeedVramWorkloadAsync(bool highPressure)
    {
        var req = JsonSerializer.Serialize(new { cmd = "vram_seed_workload", highPressure });
        var resp = await SendRawAsync(req);
        if (resp is null) return (false, 0, null);
        try
        {
            using var doc = JsonDocument.Parse(resp);
            bool ok = doc.RootElement.TryGetProperty("ok", out var okEl) && okEl.GetBoolean();
            int added = doc.RootElement.TryGetProperty("added", out var addEl) ? addEl.GetInt32() : 0;
            VramSummaryDto? vram = doc.RootElement.TryGetProperty("vram", out var vEl)
                ? JsonSerializer.Deserialize<VramSummaryDto>(vEl.GetRawText(), _jsonOpts)
                : null;
            return (ok, added, vram);
        }
        catch
        {
            return (false, 0, null);
        }
    }

    public async Task<VramSummaryDto?> ClearVramCatalogAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"vram_clear_catalog\"}");
        return ParseVramResponse(resp);
    }

    public async Task<(bool ok, ulong migrations, ulong evictions, VramSummaryDto? vram)> RebalanceVramAsync()
    {
        var resp = await SendRawAsync("{\"cmd\":\"vram_rebalance\"}");
        if (resp is null) return (false, 0, 0, null);
        try
        {
            using var doc = JsonDocument.Parse(resp);
            bool ok = doc.RootElement.TryGetProperty("ok", out var okEl) && okEl.GetBoolean();
            ulong migrations = doc.RootElement.TryGetProperty("migrations", out var mEl) ? mEl.GetUInt64() : 0;
            ulong evictions = doc.RootElement.TryGetProperty("evictions", out var eEl) ? eEl.GetUInt64() : 0;
            VramSummaryDto? vram = doc.RootElement.TryGetProperty("vram", out var vEl)
                ? JsonSerializer.Deserialize<VramSummaryDto>(vEl.GetRawText(), _jsonOpts)
                : null;
            return (ok, migrations, evictions, vram);
        }
        catch
        {
            return (false, 0, 0, null);
        }
    }

    public async Task<bool> EvictVramResourceAsync(ulong resourceId)
    {
        var req = JsonSerializer.Serialize(new { cmd = "vram_evict_resource", resourceId });
        var resp = await SendRawAsync(req);
        if (resp is null) return false;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            return doc.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }
        catch
        {
            return false;
        }
    }

    public async Task<bool> MigrateVramResourceAsync(ulong resourceId, string target)
    {
        var req = JsonSerializer.Serialize(new { cmd = "vram_migrate_resource", resourceId, target });
        var resp = await SendRawAsync(req);
        if (resp is null) return false;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            return doc.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }
        catch
        {
            return false;
        }
    }

    private VramSummaryDto? ParseVramResponse(string? resp)
    {
        if (resp is null) return null;
        try
        {
            using var doc = JsonDocument.Parse(resp);
            if (!doc.RootElement.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return null;
            if (!doc.RootElement.TryGetProperty("vram", out var vEl)) return null;
            return JsonSerializer.Deserialize<VramSummaryDto>(vEl.GetRawText(), _jsonOpts);
        }
        catch
        {
            return null;
        }
    }

    private async Task<string?> SendRawAsync(string jsonLine, int timeoutMs = 2000)
    {
        await _ioLock.WaitAsync();
        try
        {
            using var pipe = new NamedPipeClientStream(".", PipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
            using var cts = new CancellationTokenSource(timeoutMs);
            await pipe.ConnectAsync(cts.Token);

            var payload = Encoding.UTF8.GetBytes(jsonLine + "\n");
            await pipe.WriteAsync(payload, cts.Token);
            await pipe.FlushAsync(cts.Token);

            using var reader = new StreamReader(pipe, Encoding.UTF8, detectEncodingFromByteOrderMarks: false, bufferSize: 8192, leaveOpen: true);
            return await reader.ReadLineAsync(cts.Token);
        }
        catch
        {
            return null;
        }
        finally
        {
            _ioLock.Release();
        }
    }

    public void Dispose()
    {
        _ioLock.Dispose();
        _coreProcess?.Dispose();
    }
}
