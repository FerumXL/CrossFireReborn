using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using CrossFireControlCenter.Models;

namespace CrossFireControlCenter.Services;

public sealed class DetectedGameInfo
{
    public uint Pid { get; init; }
    public string Name { get; init; } = string.Empty;
    public string ExeName { get; init; } = string.Empty;
    public string ExecutablePath { get; init; } = string.Empty;
    public string DetectedApi { get; init; } = "Unknown";
    public double ProcessGpu3dPercent { get; init; }
    public double ProcessGpuVideoDecodePercent { get; init; }
    public double ProcessCpuPercent { get; init; }
    public bool IsFromLibrary { get; init; }
    public GameProfileModel? MatchedLibraryProfile { get; init; }
}

/// <summary>
/// Per-process PDH GPU Engine (3D vs VideoDecode) + per-process CPU% game detector.
/// Accurately distinguishes real 3D games from video players/movies, synthetic benchmarks,
/// VPN/tray utilities, browsers, Electron/WPF/Qt apps, and IDEs.
/// </summary>
public static class UniversalGameDetector
{
    private static readonly HashSet<string> BlacklistedProcesses = new(StringComparer.OrdinalIgnoreCase)
    {
        // Windows system
        "explorer", "dwm", "svchost", "csrss", "wininit", "services", "lsass", "smss", "winlogon",
        "searchhost", "shellexperiencehost", "startmenuexperiencehost", "applicationframehost",
        "textinputhost", "lockapp", "runtimebroker", "sihost", "ctfmon", "widgetservice", "widgets",
        "msmpeng", "audiodg", "spoolsv", "taskmgr", "perfmon", "mmc",
        // Browsers & Video players
        "chrome", "msedge", "firefox", "opera", "browser", "brave", "vivaldi", "yandex",
        "vlc", "mpc-hc", "mpc-hc64", "mpc-be", "mpc-be64", "potplayer", "potplayermini", "potplayermini64",
        "mpv", "kmplayer", "wmplayer", "video.ui", "films", "plex", "kodi",
        // Messengers, Launchers, Capture, Overlays, IDEs
        "discord", "telegram", "slack", "teams", "skype", "zoom",
        "steam", "steamwebhelper", "epicgameslauncher", "epicwebhelper", "eadesktop", "origin",
        "upc", "ubisoftconnect", "galaxyclient", "battlenet", "riotclientservices",
        "obs64", "obs32", "streamlabs obs", "nvidia overlay", "nvcontainer", "nvsphelper64",
        "crossfirecontrolcenter", "crossfirecore",
        "devenv", "code", "rider64", "idea64", "clion64", "wt", "windowsterminal",
        "powershell", "pwsh", "cmd", "conhost", "wallpaper32", "wallpaper64", "antigravity"
    };

    private static readonly string[] UtilityNameSubstrings =
    {
        "vpn", "killswitch", "wireguard", "openvpn", "amnezia", "outline", "v2ray", "nekoray", "clash",
        "tray", "updater", "update", "helper", "launcher", "installer", "setup", "overlay", "monitor",
        "controlcenter", "afterburner", "rtss", "hwinfo", "gpuz", "cpuz", "discord", "browser"
    };

    private static readonly string[] BenchmarkSubstrings =
    {
        "furmark", "kombustor", "3dmark", "timespy", "firestrike", "occt",
        "heaven", "valley", "superposition", "vkmark", "glmark2", "cinebench", "aida64", "basemark"
    };

    private static readonly string[] GuiFrameworkDlls =
    {
        "wpfgfx_cor3.dll", "wpfgfx_v0400.dll", "presentationnative_cor3.dll",
        "libcef.dll", "qt5gui.dll", "qt6gui.dll", "qt5widgets.dll", "qt6widgets.dll",
        "electron.exe", "webview2loader.dll", "msedgewebview2.exe"
    };

    private static readonly string[] GameLibraryPathHints =
    {
        "\\steamapps\\", "\\epic games\\", "\\gog galaxy\\", "\\gog games\\",
        "\\xboxgames\\", "\\ubisoft\\", "\\origin games\\", "\\ea games\\",
        "\\battle.net\\", "\\riot games\\", "\\games\\", "\\игры\\"
    };

    private static readonly Regex GpuEngineInstanceRegex = new(
        @"pid_(\d+)_.*_engtype_([A-Za-z0-9]+)",
        RegexOptions.Compiled | RegexOptions.IgnoreCase);

    // Per-PID CPU% sampling state
    private static readonly Dictionary<uint, (DateTime Utc, TimeSpan CpuTime)> CpuSamples = new();

    // Persistent PDH query for \GPU Engine(*)\Utilization Percentage (two-sample rate counter)
    private static IntPtr _pdhQuery = IntPtr.Zero;
    private static IntPtr _pdhGpuCounter = IntPtr.Zero;
    private static bool _pdhInitialized;
    private static bool _pdhPrimed;

    [StructLayout(LayoutKind.Sequential)]
    private struct RECT { public int Left, Top, Right, Bottom; }

    [StructLayout(LayoutKind.Sequential)]
    private struct MONITORINFO
    {
        public int cbSize;
        public RECT rcMonitor;
        public RECT rcWork;
        public uint dwFlags;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PDH_FMT_COUNTERVALUE
    {
        public uint CStatus;
        public double doubleValue;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PDH_FMT_COUNTERVALUE_ITEM_W
    {
        public IntPtr szName;
        public PDH_FMT_COUNTERVALUE FmtValue;
    }

    private const uint PDH_FMT_DOUBLE = 0x00000200;
    private const uint PDH_MORE_DATA = 0x800007D2;

    [DllImport("pdh.dll", CharSet = CharSet.Unicode)]
    private static extern uint PdhOpenQueryW(string? szDataSource, IntPtr dwUserData, out IntPtr phQuery);

    [DllImport("pdh.dll", CharSet = CharSet.Unicode)]
    private static extern uint PdhAddEnglishCounterW(IntPtr hQuery, string szFullCounterPath, IntPtr dwUserData, out IntPtr phCounter);

    [DllImport("pdh.dll")]
    private static extern uint PdhCollectQueryData(IntPtr hQuery);

    [DllImport("pdh.dll", CharSet = CharSet.Unicode)]
    private static extern uint PdhGetFormattedCounterArrayW(
        IntPtr hCounter, uint dwFormat, ref uint lpdwBufferSize, ref uint lpdwItemCount, IntPtr itemBuffer);

    [DllImport("user32.dll")]
    private static extern IntPtr GetForegroundWindow();

    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);

    [DllImport("user32.dll")]
    private static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);

    [DllImport("user32.dll")]
    private static extern IntPtr MonitorFromWindow(IntPtr hwnd, uint dwFlags);

    [DllImport("user32.dll")]
    private static extern bool GetMonitorInfo(IntPtr hMonitor, ref MONITORINFO lpmi);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetWindowText(IntPtr hWnd, StringBuilder lpString, int nMaxCount);

    private static void EnsurePdhGpuEngineQuery()
    {
        if (_pdhInitialized) return;
        _pdhInitialized = true;
        try
        {
            if (PdhOpenQueryW(null, IntPtr.Zero, out _pdhQuery) == 0 && _pdhQuery != IntPtr.Zero)
            {
                if (PdhAddEnglishCounterW(_pdhQuery, @"\GPU Engine(*)\Utilization Percentage", IntPtr.Zero, out _pdhGpuCounter) == 0)
                {
                    PdhCollectQueryData(_pdhQuery);
                    _pdhPrimed = true;
                }
            }
        }
        catch
        {
            _pdhQuery = IntPtr.Zero;
            _pdhGpuCounter = IntPtr.Zero;
        }
    }

    /// <summary>
    /// Samples per-PID GPU 3D/Compute % and VideoDecode % from Windows PDH \GPU Engine(*)\Utilization Percentage.
    /// </summary>
    private static Dictionary<uint, (double Gpu3d, double VideoDecode)> SamplePerProcessGpuEngines()
    {
        var result = new Dictionary<uint, (double Gpu3d, double VideoDecode)>();
        EnsurePdhGpuEngineQuery();
        if (!_pdhPrimed || _pdhQuery == IntPtr.Zero || _pdhGpuCounter == IntPtr.Zero)
            return result;

        try
        {
            if (PdhCollectQueryData(_pdhQuery) != 0) return result;

            uint bufSize = 0;
            uint itemCount = 0;
            uint st = PdhGetFormattedCounterArrayW(_pdhGpuCounter, PDH_FMT_DOUBLE, ref bufSize, ref itemCount, IntPtr.Zero);
            if (st != PDH_MORE_DATA || bufSize == 0 || itemCount == 0) return result;

            IntPtr mem = Marshal.AllocHGlobal((int)bufSize);
            try
            {
                if (PdhGetFormattedCounterArrayW(_pdhGpuCounter, PDH_FMT_DOUBLE, ref bufSize, ref itemCount, mem) == 0)
                {
                    int stride = Marshal.SizeOf<PDH_FMT_COUNTERVALUE_ITEM_W>();
                    for (uint i = 0; i < itemCount; ++i)
                    {
                        var item = Marshal.PtrToStructure<PDH_FMT_COUNTERVALUE_ITEM_W>(IntPtr.Add(mem, (int)(i * stride)));
                        if (item.FmtValue.CStatus != 0) continue;
                        double val = item.FmtValue.doubleValue;
                        if (val <= 0.01) continue;

                        string? instName = Marshal.PtrToStringUni(item.szName);
                        if (string.IsNullOrEmpty(instName)) continue;

                        var m = GpuEngineInstanceRegex.Match(instName);
                        if (!m.Success || !uint.TryParse(m.Groups[1].Value, out uint pid)) continue;

                        string engType = m.Groups[2].Value;
                        result.TryGetValue(pid, out var cur);

                        if (engType.Equals("3D", StringComparison.OrdinalIgnoreCase) ||
                            engType.Contains("Compute", StringComparison.OrdinalIgnoreCase) ||
                            engType.Equals("Graphics", StringComparison.OrdinalIgnoreCase))
                        {
                            cur.Gpu3d = Math.Min(100.0, cur.Gpu3d + val);
                        }
                        else if (engType.Contains("VideoDecode", StringComparison.OrdinalIgnoreCase) ||
                                 engType.Contains("VideoProcessing", StringComparison.OrdinalIgnoreCase))
                        {
                            cur.VideoDecode = Math.Min(100.0, cur.VideoDecode + val);
                        }

                        result[pid] = cur;
                    }
                }
            }
            finally
            {
                Marshal.FreeHGlobal(mem);
            }
        }
        catch
        {
            // Non-fatal fallback
        }
        return result;
    }

    private static double SampleProcessCpuPercent(Process proc, uint pid)
    {
        try
        {
            DateTime now = DateTime.UtcNow;
            TimeSpan cpu = proc.TotalProcessorTime;
            if (CpuSamples.TryGetValue(pid, out var prev))
            {
                double wallMs = (now - prev.Utc).TotalMilliseconds;
                CpuSamples[pid] = (now, cpu);
                if (wallMs >= 150.0)
                {
                    double cpuMs = (cpu - prev.CpuTime).TotalMilliseconds;
                    double pct = (cpuMs / (wallMs * Math.Max(1, Environment.ProcessorCount))) * 100.0;
                    return Math.Clamp(pct, 0.0, 100.0);
                }
                return 0.0;
            }
            CpuSamples[pid] = (now, cpu);
        }
        catch { }
        return 0.0;
    }

    public static DetectedGameInfo? DetectActiveGame(
        IReadOnlyCollection<GameProfileModel> libraryProfiles,
        bool autoDetectAnyGame)
    {
        var gpuByPid = SamplePerProcessGpuEngines();

        // Periodically prune stale CPU samples
        if (CpuSamples.Count > 64) CpuSamples.Clear();

        // Priority 1: Match explicitly saved Game Library profiles first (always trusted)
        if (libraryProfiles.Count > 0)
        {
            Process[] procs;
            try { procs = Process.GetProcesses(); }
            catch { return null; }

            try
            {
                foreach (var p in procs)
                {
                    string procName;
                    try { procName = p.ProcessName; } catch { continue; }

                    foreach (var gp in libraryProfiles)
                    {
                        if (string.IsNullOrWhiteSpace(gp.ExecutablePath)) continue;
                        string target = Path.GetFileNameWithoutExtension(gp.ExecutablePath);
                        if (string.Equals(procName, target, StringComparison.OrdinalIgnoreCase))
                        {
                            uint pid = (uint)p.Id;
                            gpuByPid.TryGetValue(pid, out var g);
                            double cpuPct = SampleProcessCpuPercent(p, pid);
                            var (api, _) = InspectProcessModules(p);
                            return new DetectedGameInfo
                            {
                                Pid = pid,
                                Name = gp.Name,
                                ExeName = Path.GetFileName(gp.ExecutablePath),
                                ExecutablePath = gp.ExecutablePath,
                                DetectedApi = api,
                                ProcessGpu3dPercent = g.Gpu3d,
                                ProcessGpuVideoDecodePercent = g.VideoDecode,
                                ProcessCpuPercent = cpuPct,
                                IsFromLibrary = true,
                                MatchedLibraryProfile = gp
                            };
                        }
                    }
                }
            }
            finally
            {
                foreach (var p in procs) { try { p.Dispose(); } catch { } }
            }
        }

        if (!autoDetectAnyGame) return null;

        // Priority 2: Foreground window ONLY (no random background window scanning -> zero utility spam!)
        IntPtr fgHwnd = GetForegroundWindow();
        if (fgHwnd == IntPtr.Zero) return null;

        GetWindowThreadProcessId(fgHwnd, out uint fgPid);
        if (fgPid <= 4) return null;

        Process? fgProc = null;
        try
        {
            fgProc = Process.GetProcessById((int)fgPid);
            bool fgFullscreen = IsWindowFullscreenOrBorderless(fgHwnd);
            var sb = new StringBuilder(256);
            string fgTitle = GetWindowText(fgHwnd, sb, sb.Capacity) > 0 ? sb.ToString().Trim() : string.Empty;

            gpuByPid.TryGetValue(fgPid, out var g);
            double cpuPct = SampleProcessCpuPercent(fgProc, fgPid);

            return TryClassifyForegroundAsGame(fgProc, fgPid, fgFullscreen, fgTitle, g.Gpu3d, g.VideoDecode, cpuPct);
        }
        catch
        {
            return null;
        }
        finally
        {
            fgProc?.Dispose();
        }
    }

    private static DetectedGameInfo? TryClassifyForegroundAsGame(
        Process proc,
        uint pid,
        bool isFullscreenOrBorderless,
        string windowTitle,
        double gpu3dPercent,
        double gpuVideoDecodePercent,
        double cpuPercent)
    {
        string procName;
        try { procName = proc.ProcessName; } catch { return null; }
        if (string.IsNullOrWhiteSpace(procName) || BlacklistedProcesses.Contains(procName))
            return null;

        string exePath = string.Empty;
        try { exePath = proc.MainModule?.FileName ?? string.Empty; } catch { }

        bool inGameStorePath = !string.IsNullOrWhiteSpace(exePath) &&
                               GameLibraryPathHints.Any(h => exePath.Contains(h, StringComparison.OrdinalIgnoreCase));

        string displayName = ResolveGameDisplayName(proc, exePath, windowTitle);
        string combinedText = $"{procName} {windowTitle} {displayName}".ToLowerInvariant();

        // 1) Reject VPN, tray, updater & utility apps by substring unless explicitly in a game store folder
        if (!inGameStorePath && UtilityNameSubstrings.Any(s => combinedText.Contains(s)))
            return null;

        // 2) Separate & reject synthetic GPU benchmarks / stress tests (FurMark, 3DMark, OCCT, etc.)
        if (BenchmarkSubstrings.Any(b => combinedText.Contains(b)))
            return null;
        if (!inGameStorePath && gpu3dPercent >= 95.0 && cpuPercent < 2.0)
            return null;

        // 3) Reject video players / movies (VideoDecode dominates over 3D)
        if (gpuVideoDecodePercent > gpu3dPercent && gpuVideoDecodePercent >= 3.0)
            return null;
        if (gpuVideoDecodePercent >= 5.0 && gpu3dPercent < 15.0 && cpuPercent < 6.0)
            return null;

        // 4) Inspect loaded DLLs: require 3D API and reject desktop GUI frameworks (WPF/Qt/CEF/Electron) outside game folders
        var (api, hasGuiFramework) = InspectProcessModules(proc);
        if (!inGameStorePath && hasGuiFramework)
            return null;

        if (api == "Unknown")
        {
            // Anti-cheat protected games may block module enumeration: allow ONLY if fullscreen in known game store + real 3D GPU load
            if (!(isFullscreenOrBorderless && inGameStorePath && gpu3dPercent >= 8.0))
                return null;
        }

        // 5) Real game requirement: meaningful per-PID 3D GPU load + CPU activity!
        if (inGameStorePath)
        {
            if (gpu3dPercent < 8.0 && !isFullscreenOrBorderless)
                return null;
        }
        else
        {
            // Outside known game store folders: strict per-PID 3D >= 10% AND CPU >= 3%
            if (gpu3dPercent < 10.0 || cpuPercent < 3.0)
                return null;
        }

        string exeName = !string.IsNullOrWhiteSpace(exePath) ? Path.GetFileName(exePath) : $"{procName}.exe";
        return new DetectedGameInfo
        {
            Pid = pid,
            Name = displayName,
            ExeName = exeName,
            ExecutablePath = exePath,
            DetectedApi = api,
            ProcessGpu3dPercent = gpu3dPercent,
            ProcessGpuVideoDecodePercent = gpuVideoDecodePercent,
            ProcessCpuPercent = cpuPercent,
            IsFromLibrary = false,
            MatchedLibraryProfile = null
        };
    }

    private static (string Api, bool HasGuiFramework) InspectProcessModules(Process proc)
    {
        bool hasDx12 = false, hasVulkan = false, hasDx11 = false, hasDx9 = false, hasGl = false, hasDxgi = false;
        bool hasGuiFramework = false;
        try
        {
            foreach (ProcessModule mod in proc.Modules)
            {
                string m = mod.ModuleName;
                if (m.Equals("d3d12.dll", StringComparison.OrdinalIgnoreCase)) hasDx12 = true;
                else if (m.Equals("vulkan-1.dll", StringComparison.OrdinalIgnoreCase)) hasVulkan = true;
                else if (m.Equals("d3d11.dll", StringComparison.OrdinalIgnoreCase)) hasDx11 = true;
                else if (m.Equals("d3d9.dll", StringComparison.OrdinalIgnoreCase)) hasDx9 = true;
                else if (m.Equals("opengl32.dll", StringComparison.OrdinalIgnoreCase)) hasGl = true;
                else if (m.Equals("dxgi.dll", StringComparison.OrdinalIgnoreCase)) hasDxgi = true;
                else if (GuiFrameworkDlls.Any(g => m.Equals(g, StringComparison.OrdinalIgnoreCase))) hasGuiFramework = true;
            }
        }
        catch
        {
            // Expected for anti-cheat protected processes
        }

        string api = hasDx12 ? "DX12"
                   : hasVulkan ? "Vulkan"
                   : hasDx11 ? "DX11"
                   : hasDx9 ? "DX9"
                   : hasGl ? "OpenGL"
                   : hasDxgi ? "DX11/12"
                   : "Unknown";
        return (api, hasGuiFramework);
    }

    private static bool IsWindowFullscreenOrBorderless(IntPtr hWnd)
    {
        if (hWnd == IntPtr.Zero) return false;
        if (!GetWindowRect(hWnd, out RECT wRect)) return false;
        IntPtr mon = MonitorFromWindow(hWnd, 2 /* MONITOR_DEFAULTTONEAREST */);
        if (mon == IntPtr.Zero) return false;

        MONITORINFO mi = new() { cbSize = Marshal.SizeOf<MONITORINFO>() };
        if (!GetMonitorInfo(mon, ref mi)) return false;

        int winW = wRect.Right - wRect.Left;
        int winH = wRect.Bottom - wRect.Top;
        int monW = mi.rcMonitor.Right - mi.rcMonitor.Left;
        int monH = mi.rcMonitor.Bottom - mi.rcMonitor.Top;

        return winW >= monW - 16 && winH >= monH - 16 && monW >= 800 && monH >= 600;
    }

    private static string ResolveGameDisplayName(Process proc, string exePath, string windowTitle)
    {
        if (!string.IsNullOrWhiteSpace(windowTitle) && windowTitle.Length <= 64)
            return windowTitle;
        try
        {
            if (!string.IsNullOrWhiteSpace(exePath) && File.Exists(exePath))
            {
                var vi = FileVersionInfo.GetVersionInfo(exePath);
                if (!string.IsNullOrWhiteSpace(vi.FileDescription) && vi.FileDescription.Length <= 64)
                    return vi.FileDescription.Trim();
            }
        }
        catch { }

        return proc.ProcessName;
    }
}
