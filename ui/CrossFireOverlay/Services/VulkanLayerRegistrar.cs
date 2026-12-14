using System.IO;
using Microsoft.Win32;

namespace CrossFireControlCenter.Services;

/// <summary>
/// Registers / unregisters CrossFireVulkanLayer.dll (VK_LAYER_CROSSFIRE_REBORN.json)
/// in HKCU\SOFTWARE\Khronos\Vulkan\ImplicitLayers (DWORD = 0 to enable, delete to disable).
/// Works on Windows 10/11 without Administrator privileges!
/// </summary>
public static class VulkanLayerRegistrar
{
    private const string ImplicitLayersSubKey = @"SOFTWARE\Khronos\Vulkan\ImplicitLayers";
    public const string ManifestFileName = "VK_LAYER_CROSSFIRE_REBORN.json";
    public const string LayerDllFileName = "CrossFireVulkanLayer.dll";

    public static string GetBaseDir()
    {
        string? exePath = Environment.ProcessPath;
        if (!string.IsNullOrWhiteSpace(exePath))
        {
            string? dir = Path.GetDirectoryName(exePath);
            if (!string.IsNullOrWhiteSpace(dir)) return dir;
        }
        return AppContext.BaseDirectory;
    }

    public static string GetManifestPath() => Path.Combine(GetBaseDir(), ManifestFileName);
    public static string GetDllPath() => Path.Combine(GetBaseDir(), LayerDllFileName);

    public static bool AreLayerFilesPresent() =>
        File.Exists(GetManifestPath()) && File.Exists(GetDllPath());

    public static bool IsRegistered()
    {
        try
        {
            using var key = Registry.CurrentUser.OpenSubKey(ImplicitLayersSubKey, writable: false);
            if (key is null) return false;
            string manifest = GetManifestPath();
            object? val = key.GetValue(manifest);
            return val is int i && i == 0;
        }
        catch
        {
            return false;
        }
    }

    public static (bool ok, string message) SetRegistered(bool enable)
    {
        string manifest = GetManifestPath();
        try
        {
            if (enable)
            {
                if (!AreLayerFilesPresent())
                {
                    return (false, $"Не найдены файлы {ManifestFileName} и {LayerDllFileName} рядом с приложением.");
                }
                using var key = Registry.CurrentUser.CreateSubKey(ImplicitLayersSubKey, writable: true);
                if (key is null) return (false, "Не удалось открыть ветку реестра HKCU\\SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers");

                // Clean up any stale entries pointing to an older path of VK_LAYER_CROSSFIRE_REBORN.json
                foreach (string name in key.GetValueNames())
                {
                    if (name.EndsWith(ManifestFileName, StringComparison.OrdinalIgnoreCase) &&
                        !string.Equals(name, manifest, StringComparison.OrdinalIgnoreCase))
                    {
                        key.DeleteValue(name, throwOnMissingValue: false);
                    }
                }

                key.SetValue(manifest, 0, RegistryValueKind.DWord);
                return (true, "Игровой слой Vulkan зарегистрирован (HKCU — без прав администратора)");
            }
            else
            {
                using var key = Registry.CurrentUser.OpenSubKey(ImplicitLayersSubKey, writable: true);
                if (key is not null)
                {
                    foreach (string name in key.GetValueNames())
                    {
                        if (name.EndsWith(ManifestFileName, StringComparison.OrdinalIgnoreCase))
                        {
                            key.DeleteValue(name, throwOnMissingValue: false);
                        }
                    }
                }
                return (true, "Игровой слой Vulkan отключён");
            }
        }
        catch (Exception ex)
        {
            return (false, $"Ошибка реестра: {ex.Message}");
        }
    }
}
