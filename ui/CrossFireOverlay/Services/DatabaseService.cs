using System.IO;
using CrossFireControlCenter.Models;
using Microsoft.Data.Sqlite;

namespace CrossFireControlCenter.Services;

public sealed class DatabaseService
{
    private readonly string _connectionString;
    public string DatabasePath { get; }

    public DatabaseService()
    {
        var dir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "CrossFireReborn");
        Directory.CreateDirectory(dir);
        DatabasePath = Path.Combine(dir, "crossfire_reborn.db");
        _connectionString = new SqliteConnectionStringBuilder
        {
            DataSource = DatabasePath,
            Mode = SqliteOpenMode.ReadWriteCreate
        }.ToString();

        InitializeSchema();
    }

    private void InitializeSchema()
    {
        using var conn = new SqliteConnection(_connectionString);
        conn.Open();

        using var cmd = conn.CreateCommand();
        cmd.CommandText = @"
            CREATE TABLE IF NOT EXISTS settings (
                key TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );

            CREATE TABLE IF NOT EXISTS game_profiles (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                name TEXT NOT NULL,
                executable_path TEXT NOT NULL UNIQUE,
                assist_mode TEXT NOT NULL,
                fsr_enabled INTEGER NOT NULL DEFAULT 0,
                target_resolution TEXT NOT NULL DEFAULT 'Нативное',
                notes TEXT NOT NULL DEFAULT ''
            );
        ";
        cmd.ExecuteNonQuery();
    }

    public AppSettingsModel LoadSettings()
    {
        var s = new AppSettingsModel();
        using var conn = new SqliteConnection(_connectionString);
        conn.Open();

        using var cmd = conn.CreateCommand();
        cmd.CommandText = "SELECT key, value FROM settings;";
        using var reader = cmd.ExecuteReader();
        while (reader.Read())
        {
            var key = reader.GetString(0);
            var val = reader.GetString(1);
            switch (key)
            {
                case "polling_interval_ms" when int.TryParse(val, out var ms):
                    s.PollingIntervalMs = Math.Clamp(ms, 250, 10000);
                    break;
                case "log_level":
                    s.LogLevel = val;
                    break;
                case "auto_start_runtime" when bool.TryParse(val, out var auto):
                    s.AutoStartRuntime = auto;
                    break;
                case "active_profile":
                    s.ActiveProfile = val;
                    break;
                case "cold_cache_max_mb" when int.TryParse(val, out var mb):
                    s.ColdCacheMaxMb = Math.Clamp(mb, 0, 1024);
                    break;
                case "vram_pressure_threshold" when int.TryParse(val, out var thr):
                    s.VramPressureThresholdPercent = Math.Clamp(thr, 55, 92);
                    break;
                case "frame_protection_enabled" when bool.TryParse(val, out var fp):
                    s.FrameProtectionEnabled = fp;
                    break;
                case "hysteresis_enabled" when bool.TryParse(val, out var hyst):
                    s.HysteresisEnabled = hyst;
                    break;
                case "show_toast_notifications" when bool.TryParse(val, out var toast):
                    s.ShowToastNotifications = toast;
                    break;
                case "auto_detect_any_game" when bool.TryParse(val, out var autoAny):
                    s.AutoDetectAnyGame = autoAny;
                    break;
                case "auto_add_detected_games" when bool.TryParse(val, out var autoAdd):
                    s.AutoAddDetectedGamesToLibrary = autoAdd;
                    break;
                case "minimize_to_tray_on_close" when bool.TryParse(val, out var tray):
                    s.MinimizeToTrayOnClose = tray;
                    break;
                case "preferred_primary_gpu_id" when uint.TryParse(val, out var pid):
                    s.PreferredPrimaryGpuId = pid;
                    break;
                case "preferred_secondary_gpu_id" when uint.TryParse(val, out var sid):
                    s.PreferredSecondaryGpuId = sid;
                    break;
                case "texture_quality" when int.TryParse(val, out var tq):
                    s.TextureQuality = Math.Clamp(tq, 0, 2);
                    break;
                case "texture_trim_threshold" when int.TryParse(val, out var tt):
                    s.TextureTrimThresholdPercent = Math.Clamp(tt, 50, 98);
                    break;
            }
        }
        return s;
    }

    public void SaveSettings(AppSettingsModel s)
    {
        using var conn = new SqliteConnection(_connectionString);
        conn.Open();
        using var tx = conn.BeginTransaction();

        void Upsert(string key, string value)
        {
            using var cmd = conn.CreateCommand();
            cmd.Transaction = tx;
            cmd.CommandText = "INSERT INTO settings(key, value) VALUES($k, $v) ON CONFLICT(key) DO UPDATE SET value = excluded.value;";
            cmd.Parameters.AddWithValue("$k", key);
            cmd.Parameters.AddWithValue("$v", value);
            cmd.ExecuteNonQuery();
        }

        Upsert("polling_interval_ms", s.PollingIntervalMs.ToString());
        Upsert("log_level", s.LogLevel);
        Upsert("auto_start_runtime", s.AutoStartRuntime.ToString());
        Upsert("active_profile", s.ActiveProfile);
        Upsert("cold_cache_max_mb", s.ColdCacheMaxMb.ToString());
        Upsert("vram_pressure_threshold", s.VramPressureThresholdPercent.ToString());
        Upsert("frame_protection_enabled", s.FrameProtectionEnabled.ToString());
        Upsert("hysteresis_enabled", s.HysteresisEnabled.ToString());
        Upsert("show_toast_notifications", s.ShowToastNotifications.ToString());
        Upsert("auto_detect_any_game", s.AutoDetectAnyGame.ToString());
        Upsert("auto_add_detected_games", s.AutoAddDetectedGamesToLibrary.ToString());
        Upsert("minimize_to_tray_on_close", s.MinimizeToTrayOnClose.ToString());
        Upsert("preferred_primary_gpu_id", s.PreferredPrimaryGpuId?.ToString() ?? string.Empty);
        Upsert("preferred_secondary_gpu_id", s.PreferredSecondaryGpuId?.ToString() ?? string.Empty);
        Upsert("texture_quality", s.TextureQuality.ToString());
        Upsert("texture_trim_threshold", s.TextureTrimThresholdPercent.ToString());

        tx.Commit();
    }

    public List<GameProfileModel> LoadGameProfiles()
    {
        var list = new List<GameProfileModel>();
        using var conn = new SqliteConnection(_connectionString);
        conn.Open();

        using var cmd = conn.CreateCommand();
        cmd.CommandText = "SELECT id, name, executable_path, assist_mode, fsr_enabled, target_resolution, notes FROM game_profiles ORDER BY name;";
        using var reader = cmd.ExecuteReader();
        while (reader.Read())
        {
            list.Add(new GameProfileModel
            {
                Id = reader.GetInt64(0),
                Name = reader.GetString(1),
                ExecutablePath = reader.GetString(2),
                AssistMode = reader.GetString(3),
                FsrEnabled = reader.GetInt32(4) != 0,
                TargetResolution = reader.GetString(5),
                Notes = reader.GetString(6)
            });
        }
        return list;
    }

    public void UpsertGameProfile(GameProfileModel profile)
    {
        using var conn = new SqliteConnection(_connectionString);
        conn.Open();

        using var cmd = conn.CreateCommand();
        cmd.CommandText = @"
            INSERT INTO game_profiles(name, executable_path, assist_mode, fsr_enabled, target_resolution, notes)
            VALUES($n, $p, $m, $f, $r, $notes)
            ON CONFLICT(executable_path) DO UPDATE SET
                name = excluded.name,
                assist_mode = excluded.assist_mode,
                fsr_enabled = excluded.fsr_enabled,
                target_resolution = excluded.target_resolution,
                notes = excluded.notes;";
        cmd.Parameters.AddWithValue("$n", profile.Name);
        cmd.Parameters.AddWithValue("$p", profile.ExecutablePath);
        cmd.Parameters.AddWithValue("$m", profile.AssistMode);
        cmd.Parameters.AddWithValue("$f", profile.FsrEnabled ? 1 : 0);
        cmd.Parameters.AddWithValue("$r", profile.TargetResolution);
        cmd.Parameters.AddWithValue("$notes", profile.Notes);
        cmd.ExecuteNonQuery();
    }

    public void DeleteGameProfile(long id)
    {
        using var conn = new SqliteConnection(_connectionString);
        conn.Open();
        using var cmd = conn.CreateCommand();
        cmd.CommandText = "DELETE FROM game_profiles WHERE id = $id;";
        cmd.Parameters.AddWithValue("$id", id);
        cmd.ExecuteNonQuery();
    }
}
