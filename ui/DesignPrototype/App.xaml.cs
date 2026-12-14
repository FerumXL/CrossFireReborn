using System.IO;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace CrossFireDesignPreview;

public partial class App : Application
{
    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        try
        {
            RunStartup(e);
        }
        catch (Exception ex)
        {
            File.WriteAllText(Path.Combine(AppContext.BaseDirectory, "startup_error.txt"), ex.ToString());
            Shutdown(2);
        }
    }

    private void RunStartup(StartupEventArgs e)
    {

        var win = new MainWindow();
        MainWindow = win;

        // Headless/automated visual verification helper: --capture <dir>
        int capIdx = Array.FindIndex(e.Args, a => string.Equals(a, "--capture", StringComparison.OrdinalIgnoreCase));
        if (capIdx >= 0 && capIdx + 1 < e.Args.Length)
        {
            string outDir = e.Args[capIdx + 1];
            Directory.CreateDirectory(outDir);
            win.WindowStartupLocation = WindowStartupLocation.Manual;
            win.Left = 40;
            win.Top = 40;
            win.Width = 1672;
            win.Height = 941;
            win.Show();

            var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(2400) };
            int step = 0;
            timer.Tick += (_, _) =>
            {
                step++;
                if (step == 1)
                {
                    SaveWindowPng(win, Path.Combine(outDir, "00_overview_1672x941.png"));
                    win.Width = 1440;
                    win.Height = 810;
                }
                else if (step == 2)
                {
                    SaveWindowPng(win, Path.Combine(outDir, "01_overview_reference_1440x810.png"));
                    win.Width = 1366;
                    win.Height = 768;
                }
                else if (step == 3)
                {
                    SaveWindowPng(win, Path.Combine(outDir, "02_overview_1366x768.png"));
                    win.ViewModel.ApplyLongNamesPresetCommand.Execute(null);
                    win.Width = 1440;
                    win.Height = 810;
                }
                else if (step == 4)
                {
                    SaveWindowPng(win, Path.Combine(outDir, "03_overview_long_names.png"));
                    win.ViewModel.ApplyReferencePresetCommand.Execute(null);
                    win.ViewModel.NavigateCommand.Execute("GpuManager");
                }
                else if (step == 5)
                {
                    SaveWindowPng(win, Path.Combine(outDir, "04_gpu_manager.png"));
                    timer.Stop();
                    Shutdown(0);
                }
            };
            timer.Start();
            return;
        }

        win.Show();
    }

    private static void SaveWindowPng(Window win, string path)
    {
        win.UpdateLayout();
        if (win.Content is not FrameworkElement root) return;
        int w = Math.Max(1, (int)Math.Round(root.ActualWidth));
        int h = Math.Max(1, (int)Math.Round(root.ActualHeight));
        var rtb = new RenderTargetBitmap(w, h, 96, 96, PixelFormats.Pbgra32);
        rtb.Render(root);
        var enc = new PngBitmapEncoder();
        enc.Frames.Add(BitmapFrame.Create(rtb));
        using var fs = File.Create(path);
        enc.Save(fs);
    }
}
