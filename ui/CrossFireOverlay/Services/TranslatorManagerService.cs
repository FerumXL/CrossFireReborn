using System.Diagnostics;
using System.Formats.Tar;
using System.IO;
using System.IO.Compression;
using System.Net.Http;
using System.Text.Json;
using ZstdSharp;

namespace CrossFireControlCenter.Services;

/// <summary>
/// 1-click DX -> Vulkan translator manager (DXVK for DX9/10/11 and VKD3D-Proton for DX12).
/// Supports automatic 1-click download & native .NET 8 .tar.gz extraction of DXVK from GitHub,
/// automatic dxvk.conf generation for expanded Multi-GPU VRAM, .cfr_backup preservation, and clean rollback.
/// </summary>
public static class TranslatorManagerService
{
    private const string DxvkLatestReleaseApiUrl = "https://api.github.com/repos/doitsujin/dxvk/releases/latest";
    private const string Vkd3dLatestReleaseApiUrl = "https://api.github.com/repos/HansKristian-Work/vkd3d-proton/releases/latest";
    private const string Vkd3dLatestReleasePageUrl = "https://github.com/HansKristian-Work/vkd3d-proton/releases/latest";

    private static readonly string[] DxvkFiles = { "dxgi.dll", "d3d11.dll", "d3d10core.dll", "d3d9.dll", "dxvk.conf" };
    private static readonly string[] DxvkExtractDlls = { "dxgi.dll", "d3d11.dll", "d3d10core.dll", "d3d9.dll" };
    private static readonly string[] Vkd3dFiles = { "d3d12.dll", "d3d12core.dll" };

    public static string GetToolsRootDir() => Path.Combine(VulkanLayerRegistrar.GetBaseDir(), "tools");
    public static string GetDxvkDir() => Path.Combine(GetToolsRootDir(), "dxvk");
    public static string GetVkd3dDir() => Path.Combine(GetToolsRootDir(), "vkd3d");

    public static bool HasDxvkFiles()
    {
        string dir = GetDxvkDir();
        return File.Exists(Path.Combine(dir, "dxgi.dll")) &&
               File.Exists(Path.Combine(dir, "d3d11.dll"));
    }

    public static bool HasVkd3dFiles()
    {
        string dir = GetVkd3dDir();
        return File.Exists(Path.Combine(dir, "d3d12.dll")) &&
               File.Exists(Path.Combine(dir, "d3d12core.dll"));
    }

    public static void EnsureToolFoldersExist()
    {
        try
        {
            Directory.CreateDirectory(GetDxvkDir());
            Directory.CreateDirectory(GetVkd3dDir());

            string dxvkReadme = Path.Combine(GetDxvkDir(), "README_DXVK.txt");
            if (!File.Exists(dxvkReadme))
            {
                File.WriteAllText(dxvkReadme,
                    "DXVK (x64) скачивается автоматически при нажатии 'DXVK' или 'Скачать DXVK' в Библиотеке игр.\r\n" +
                    "При отсутствии интернета поместите сюда вручную 64-битные файлы: dxgi.dll, d3d11.dll, d3d10core.dll, d3d9.dll.\r\n");
            }

            string vkd3dReadme = Path.Combine(GetVkd3dDir(), "README_VKD3D.txt");
            if (!File.Exists(vkd3dReadme))
            {
                File.WriteAllText(vkd3dReadme,
                    "Поместите сюда 64-битные файлы VKD3D-Proton (x64): d3d12.dll, d3d12core.dll (из архива на GitHub).\r\n" +
                    "После этого в CrossFire Control Center -> Библиотека игр нажмите 'VKD3D' напротив нужной DX12 игры.\r\n");
            }
        }
        catch { }
    }

    /// <summary>
    /// Automatically downloads the latest DXVK release from GitHub and extracts x64 DLLs natively using .NET 8 GZipStream + TarReader.
    /// </summary>
    public static async Task<(bool ok, string message)> EnsureDxvkDownloadedAsync(
        IProgress<string>? status = null,
        bool forceUpdate = false,
        CancellationToken ct = default)
    {
        EnsureToolFoldersExist();
        if (!forceUpdate && HasDxvkFiles())
        {
            return (true, "Файлы DXVK уже готовы в tools\\dxvk.");
        }

        string tempArchive = Path.Combine(Path.GetTempPath(), $"cfr_dxvk_{Guid.NewGuid():N}.tar.gz");
        try
        {
            using var http = new HttpClient { Timeout = TimeSpan.FromSeconds(60) };
            http.DefaultRequestHeaders.UserAgent.ParseAdd("CrossFireReborn/1.0");
            http.DefaultRequestHeaders.Accept.ParseAdd("application/vnd.github+json");

            status?.Report("Поиск последнего релиза DXVK на GitHub...");
            using var releaseResp = await http.GetAsync(DxvkLatestReleaseApiUrl, ct).ConfigureAwait(false);
            if (!releaseResp.IsSuccessStatusCode)
            {
                return (false, $"GitHub API вернул HTTP {(int)releaseResp.StatusCode}. Проверьте подключение или положите DLL в tools\\dxvk вручную.");
            }

            string releaseJson = await releaseResp.Content.ReadAsStringAsync(ct).ConfigureAwait(false);
            using var doc = JsonDocument.Parse(releaseJson);
            string tagName = doc.RootElement.TryGetProperty("tag_name", out var tagEl)
                ? (tagEl.GetString() ?? "latest")
                : "latest";

            string? assetUrl = null;
            string? assetName = null;
            if (doc.RootElement.TryGetProperty("assets", out var assetsEl) && assetsEl.ValueKind == JsonValueKind.Array)
            {
                foreach (var asset in assetsEl.EnumerateArray())
                {
                    string name = asset.TryGetProperty("name", out var nEl) ? (nEl.GetString() ?? "") : "";
                    if (name.StartsWith("dxvk-", StringComparison.OrdinalIgnoreCase) &&
                        name.EndsWith(".tar.gz", StringComparison.OrdinalIgnoreCase) &&
                        !name.Contains("native", StringComparison.OrdinalIgnoreCase))
                    {
                        assetName = name;
                        assetUrl = asset.TryGetProperty("browser_download_url", out var uEl) ? uEl.GetString() : null;
                        break;
                    }
                }
            }

            if (string.IsNullOrWhiteSpace(assetUrl))
            {
                return (false, $"В релизе DXVK {tagName} не найден архив dxvk-*.tar.gz.");
            }

            status?.Report($"Скачивание DXVK {tagName} ({assetName})...");
            using (var dlResp = await http.GetAsync(assetUrl, HttpCompletionOption.ResponseHeadersRead, ct).ConfigureAwait(false))
            {
                dlResp.EnsureSuccessStatusCode();
                await using var netStream = await dlResp.Content.ReadAsStreamAsync(ct).ConfigureAwait(false);
                await using var fileStream = new FileStream(tempArchive, FileMode.Create, FileAccess.Write, FileShare.None, 81920, useAsync: true);
                await netStream.CopyToAsync(fileStream, ct).ConfigureAwait(false);
            }

            status?.Report($"Распаковка x64 DLL из {assetName}...");
            string dxvkDir = GetDxvkDir();
            int extracted = 0;

            await using (var fs = new FileStream(tempArchive, FileMode.Open, FileAccess.Read, FileShare.Read, 81920, useAsync: true))
            await using (var gz = new GZipStream(fs, CompressionMode.Decompress, leaveOpen: false))
            await using (var tar = new TarReader(gz, leaveOpen: false))
            {
                while (await tar.GetNextEntryAsync(copyData: false, ct).ConfigureAwait(false) is { } entry)
                {
                    if (entry.EntryType != TarEntryType.RegularFile || entry.DataStream is null)
                        continue;

                    string normPath = entry.Name.Replace('\\', '/');
                    if (!normPath.Contains("/x64/", StringComparison.OrdinalIgnoreCase))
                        continue;

                    string fileName = Path.GetFileName(normPath);
                    if (!DxvkExtractDlls.Any(d => string.Equals(d, fileName, StringComparison.OrdinalIgnoreCase)))
                        continue;

                    string dstPath = Path.Combine(dxvkDir, fileName);
                    await using var outFile = new FileStream(dstPath, FileMode.Create, FileAccess.Write, FileShare.None, 81920, useAsync: true);
                    await entry.DataStream.CopyToAsync(outFile, ct).ConfigureAwait(false);
                    extracted++;
                }
            }

            if (extracted == 0 || !HasDxvkFiles())
            {
                return (false, $"Архив {assetName} распакован, но x64 DLL не найдены.");
            }

            return (true, $"DXVK {tagName} успешно скачан и распакован ({extracted} DLL в tools\\dxvk).");
        }
        catch (Exception ex)
        {
            return (false, $"Не удалось скачать DXVK с GitHub: {ex.Message}");
        }
        finally
        {
            try
            {
                if (File.Exists(tempArchive)) File.Delete(tempArchive);
            }
            catch { }
        }
    }

    public static (bool ok, bool folderEmpty, string message) InstallDxvk(
        string gameExePath, int expandedDeviceMemoryMb = 3584, int sharedMemoryMb = 2048)
    {
        var result = InstallTranslator(gameExePath, GetDxvkDir(), DxvkFiles, "DXVK (DX9/10/11 → Vulkan)");
        if (!result.ok) return result;

        // Auto-generate/update dxvk.conf to expose CrossFire Reborn's expanded Multi-GPU VRAM budget to DX9/10/11 games
        try
        {
            string? gameDir = Path.GetDirectoryName(gameExePath);
            if (!string.IsNullOrWhiteSpace(gameDir) && Directory.Exists(gameDir))
            {
                string confPath = Path.Combine(gameDir, "dxvk.conf");
                string confBak = confPath + ".cfr_backup";
                if (File.Exists(confPath) && !File.Exists(confBak))
                {
                    File.Copy(confPath, confBak, overwrite: false);
                }
                int clampedVram = Math.Clamp(expandedDeviceMemoryMb, 2048, 24576);
                int clampedShared = Math.Clamp(sharedMemoryMb, 1024, 16384);
                string confBody =
                    "# Auto-generated by CrossFire Reborn (Multi-GPU Expanded VRAM Budget)\r\n" +
                    $"dxgi.maxDeviceMemory = {clampedVram}\r\n" +
                    $"dxgi.maxSharedMemory = {clampedShared}\r\n" +
                    "d3d11.relaxedBarriers = True\r\n";
                File.WriteAllText(confPath, confBody);
                return (true, false, result.message + $" dxvk.conf настроен (maxDeviceMemory = {clampedVram} МБ).");
            }
        }
        catch { }

        return result;
    }

    /// <summary>
    /// Automatically downloads the latest VKD3D-Proton release from GitHub and extracts x64 DLLs (.tar.zst) via ZstdSharp + TarReader.
    /// </summary>
    public static async Task<(bool ok, string message)> EnsureVkd3dDownloadedAsync(
        IProgress<string>? status = null,
        bool forceUpdate = false,
        CancellationToken ct = default)
    {
        EnsureToolFoldersExist();
        if (!forceUpdate && HasVkd3dFiles())
        {
            return (true, "Файлы VKD3D-Proton уже готовы в tools\\vkd3d.");
        }

        string tempArchive = Path.Combine(Path.GetTempPath(), $"cfr_vkd3d_{Guid.NewGuid():N}.tar.zst");
        try
        {
            using var http = new HttpClient { Timeout = TimeSpan.FromSeconds(60) };
            http.DefaultRequestHeaders.UserAgent.ParseAdd("CrossFireReborn/1.0");
            http.DefaultRequestHeaders.Accept.ParseAdd("application/vnd.github+json");

            status?.Report("Поиск последнего релиза VKD3D-Proton на GitHub...");
            using var releaseResp = await http.GetAsync(Vkd3dLatestReleaseApiUrl, ct).ConfigureAwait(false);
            if (!releaseResp.IsSuccessStatusCode)
            {
                return (false, $"GitHub API вернул HTTP {(int)releaseResp.StatusCode}. Проверьте подключение или положите DLL в tools\\vkd3d вручную.");
            }

            string releaseJson = await releaseResp.Content.ReadAsStringAsync(ct).ConfigureAwait(false);
            using var doc = JsonDocument.Parse(releaseJson);
            string tagName = doc.RootElement.TryGetProperty("tag_name", out var tagEl)
                ? (tagEl.GetString() ?? "latest")
                : "latest";

            string? assetUrl = null;
            string? assetName = null;
            if (doc.RootElement.TryGetProperty("assets", out var assetsEl) && assetsEl.ValueKind == JsonValueKind.Array)
            {
                foreach (var asset in assetsEl.EnumerateArray())
                {
                    string name = asset.TryGetProperty("name", out var nEl) ? (nEl.GetString() ?? "") : "";
                    if (name.StartsWith("vkd3d-proton-", StringComparison.OrdinalIgnoreCase) &&
                        name.EndsWith(".tar.zst", StringComparison.OrdinalIgnoreCase))
                    {
                        assetName = name;
                        assetUrl = asset.TryGetProperty("browser_download_url", out var uEl) ? uEl.GetString() : null;
                        break;
                    }
                }
            }

            if (string.IsNullOrWhiteSpace(assetUrl))
            {
                return (false, $"В релизе VKD3D-Proton {tagName} не найден архив vkd3d-proton-*.tar.zst.");
            }

            status?.Report($"Скачивание VKD3D-Proton {tagName} ({assetName})...");
            using (var dlResp = await http.GetAsync(assetUrl, HttpCompletionOption.ResponseHeadersRead, ct).ConfigureAwait(false))
            {
                dlResp.EnsureSuccessStatusCode();
                await using var netStream = await dlResp.Content.ReadAsStreamAsync(ct).ConfigureAwait(false);
                await using var fileStream = new FileStream(tempArchive, FileMode.Create, FileAccess.Write, FileShare.None, 81920, useAsync: true);
                await netStream.CopyToAsync(fileStream, ct).ConfigureAwait(false);
            }

            status?.Report($"Распаковка x64 DLL из {assetName}...");
            string vkd3dDir = GetVkd3dDir();
            int extracted = 0;

            await using (var fs = new FileStream(tempArchive, FileMode.Open, FileAccess.Read, FileShare.Read, 81920, useAsync: true))
            await using (var zstd = new DecompressionStream(fs))
            await using (var tar = new TarReader(zstd, leaveOpen: false))
            {
                while (await tar.GetNextEntryAsync(copyData: false, ct).ConfigureAwait(false) is { } entry)
                {
                    if (entry.EntryType != TarEntryType.RegularFile || entry.DataStream is null)
                        continue;

                    string normPath = entry.Name.Replace('\\', '/');
                    if (!normPath.Contains("/x64/", StringComparison.OrdinalIgnoreCase))
                        continue;

                    string fileName = Path.GetFileName(normPath);
                    if (!Vkd3dFiles.Any(d => string.Equals(d, fileName, StringComparison.OrdinalIgnoreCase)))
                        continue;

                    string dstPath = Path.Combine(vkd3dDir, fileName);
                    await using var outFile = new FileStream(dstPath, FileMode.Create, FileAccess.Write, FileShare.None, 81920, useAsync: true);
                    await entry.DataStream.CopyToAsync(outFile, ct).ConfigureAwait(false);
                    extracted++;
                }
            }

            if (extracted == 0 || !HasVkd3dFiles())
            {
                return (false, $"Архив {assetName} распакован, но x64 DLL (d3d12.dll / d3d12core.dll) не найдены.");
            }

            return (true, $"VKD3D-Proton {tagName} успешно скачан и распакован ({extracted} DLL в tools\\vkd3d).");
        }
        catch (Exception ex)
        {
            return (false, $"Не удалось скачать VKD3D-Proton с GitHub: {ex.Message}");
        }
        finally
        {
            try
            {
                if (File.Exists(tempArchive)) File.Delete(tempArchive);
            }
            catch { }
        }
    }

    public static (bool ok, bool folderEmpty, string message) InstallVkd3d(string gameExePath) =>
        InstallTranslator(gameExePath, GetVkd3dDir(), Vkd3dFiles, "VKD3D-Proton (DX12 → Vulkan)");

    public static (bool ok, string message) UninstallAll(string gameExePath)
    {
        string? gameDir = Path.GetDirectoryName(gameExePath);
        if (string.IsNullOrWhiteSpace(gameDir) || !Directory.Exists(gameDir))
            return (false, "Папка игры не найдена.");

        int removed = 0;
        int restored = 0;
        foreach (string file in DxvkFiles.Concat(Vkd3dFiles))
        {
            string dst = Path.Combine(gameDir, file);
            string bak = dst + ".cfr_backup";
            try
            {
                if (File.Exists(dst))
                {
                    File.Delete(dst);
                    removed++;
                }
                if (File.Exists(bak))
                {
                    File.Move(bak, dst, overwrite: true);
                    restored++;
                }
            }
            catch (Exception ex)
            {
                return (false, $"Ошибка отката {file}: {ex.Message}");
            }
        }
        return removed > 0 || restored > 0
            ? (true, $"Откат выполнен: удалено {removed} DLL, восстановлено из бэкапа: {restored}.")
            : (true, "Файлы DXVK/VKD3D в папке игры не обнаружены.");
    }

    public static void OpenToolsFolder(bool vkd3d = false)
    {
        EnsureToolFoldersExist();
        string dir = vkd3d ? GetVkd3dDir() : GetDxvkDir();
        try
        {
            Process.Start(new ProcessStartInfo { FileName = dir, UseShellExecute = true });
        }
        catch { }
    }

    public static void OpenVkd3dReleasePage()
    {
        try
        {
            Process.Start(new ProcessStartInfo { FileName = Vkd3dLatestReleasePageUrl, UseShellExecute = true });
        }
        catch { }
    }

    private static (bool ok, bool folderEmpty, string message) InstallTranslator(
        string gameExePath, string sourceDir, string[] fileList, string label)
    {
        EnsureToolFoldersExist();
        string? gameDir = Path.GetDirectoryName(gameExePath);
        if (string.IsNullOrWhiteSpace(gameDir) || !Directory.Exists(gameDir))
            return (false, false, "Папка с .exe игры не найдена.");

        var available = fileList.Where(f => File.Exists(Path.Combine(sourceDir, f))).ToList();
        if (available.Count == 0)
        {
            return (false, true, $"Папка {sourceDir} пуста. Поместите туда DLL-файлы {label} (см. README внутри папки).");
        }

        int copied = 0;
        try
        {
            foreach (string file in available)
            {
                string src = Path.Combine(sourceDir, file);
                string dst = Path.Combine(gameDir, file);
                string bak = dst + ".cfr_backup";

                if (File.Exists(dst) && !File.Exists(bak))
                {
                    File.Copy(dst, bak, overwrite: false);
                }
                File.Copy(src, dst, overwrite: true);
                copied++;
            }
        }
        catch (Exception ex)
        {
            return (false, false, $"Ошибка копирования {label}: {ex.Message}");
        }

        return (true, false, $"{label} подключён ({copied} файлов скопировано, оригиналы сохранены в .cfr_backup).");
    }
}
