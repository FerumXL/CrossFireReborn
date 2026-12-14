using System.IO;
using System.Windows;
using System.Windows.Threading;

namespace CrossFireControlCenter;

public partial class App : Application
{
    public static string CrashLogPath { get; } = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "CrossFireReborn",
        "crash.log");

    public static string? SelfTestCaptureDir { get; private set; }

    protected override void OnStartup(StartupEventArgs e)
    {
        for (int i = 0; i < e.Args.Length - 1; i++)
        {
            if (string.Equals(e.Args[i], "--self-test-capture", StringComparison.OrdinalIgnoreCase))
            {
                SelfTestCaptureDir = e.Args[i + 1];
            }
        }

        DispatcherUnhandledException += OnDispatcherUnhandledException;
        AppDomain.CurrentDomain.UnhandledException += OnDomainUnhandledException;
        TaskScheduler.UnobservedTaskException += OnUnobservedTaskException;

        base.OnStartup(e);
    }

    private void OnDispatcherUnhandledException(object sender, DispatcherUnhandledExceptionEventArgs e)
    {
        WriteCrashLog("DispatcherUnhandledException", e.Exception);
        // Prevent silent instant death on non-fatal binding/render hiccups where possible
        e.Handled = true;
    }

    private void OnDomainUnhandledException(object sender, UnhandledExceptionEventArgs e)
    {
        if (e.ExceptionObject is Exception ex)
        {
            WriteCrashLog("AppDomain.UnhandledException", ex);
        }
        else
        {
            WriteCrashText("AppDomain.UnhandledException", e.ExceptionObject?.ToString() ?? "Unknown error");
        }
    }

    private void OnUnobservedTaskException(object? sender, UnobservedTaskExceptionEventArgs e)
    {
        WriteCrashLog("TaskScheduler.UnobservedTaskException", e.Exception);
        e.SetObserved();
    }

    public static void WriteCrashLog(string source, Exception ex)
    {
        WriteCrashText(source, ex.ToString());
    }

    private static void WriteCrashText(string source, string details)
    {
        try
        {
            var dir = Path.GetDirectoryName(CrashLogPath);
            if (!string.IsNullOrEmpty(dir))
            {
                Directory.CreateDirectory(dir);
            }
            var entry = $"[{DateTime.Now:yyyy-MM-dd HH:mm:ss.fff}] [{source}]{Environment.NewLine}{details}{Environment.NewLine}{new string('-', 80)}{Environment.NewLine}";
            File.AppendAllText(CrashLogPath, entry);
        }
        catch
        {
            // Never throw from crash logger
        }
    }
}
