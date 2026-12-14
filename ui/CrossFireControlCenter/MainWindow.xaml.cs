using System.ComponentModel;
using System.Drawing;
using System.IO;
using System.Windows;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using CrossFireControlCenter.ViewModels;
using WinForms = System.Windows.Forms;

namespace CrossFireControlCenter;

public partial class MainWindow : Window
{
    private readonly MainViewModel _viewModel;
    private WinForms.NotifyIcon? _trayIcon;
    private bool _isExplicitExit;
    private bool _trayHintShown;

    public MainWindow()
    {
        InitializeComponent();
        _viewModel = new MainViewModel();
        DataContext = _viewModel;

        _viewModel.PropertyChanged += OnViewModelPropertyChanged;
        InitializeTrayIcon();

        Loaded += async (_, _) =>
        {
            await _viewModel.InitializeAsync();
            if (!string.IsNullOrWhiteSpace(App.SelfTestCaptureDir))
            {
                await RunSelfTestCaptureAsync(App.SelfTestCaptureDir);
            }
        };
        Closing += MainWindow_Closing;
        Closed += (_, _) =>
        {
            DisposeTrayIcon();
            _viewModel.Dispose();
        };
        StateChanged += (_, _) => UpdateMaximizedPadding();
    }

    private void InitializeTrayIcon()
    {
        try
        {
            Icon? icon = null;
            var res = System.Windows.Application.GetResourceStream(new Uri("pack://application:,,,/Assets/app.ico"));
            if (res is not null)
            {
                using var stream = res.Stream;
                icon = new Icon(stream);
            }

            var menu = new WinForms.ContextMenuStrip();
            var openItem = new WinForms.ToolStripMenuItem("Открыть CrossFire Reborn");
            openItem.Click += (_, _) => Dispatcher.Invoke(RestoreFromTray);

            var toggleRuntimeItem = new WinForms.ToolStripMenuItem("Запустить / Остановить Runtime");
            toggleRuntimeItem.Click += (_, _) => Dispatcher.Invoke(() =>
            {
                if (_viewModel.IsRuntimeActive) _viewModel.StopRuntimeCommand.Execute(null);
                else _viewModel.StartRuntimeCommand.Execute(null);
            });

            var exitItem = new WinForms.ToolStripMenuItem("Выход (завершить полностью)");
            exitItem.Click += (_, _) => Dispatcher.Invoke(ExitCompletely);

            menu.Items.Add(openItem);
            menu.Items.Add(toggleRuntimeItem);
            menu.Items.Add(new WinForms.ToolStripSeparator());
            menu.Items.Add(exitItem);

            _trayIcon = new WinForms.NotifyIcon
            {
                Icon = icon ?? SystemIcons.Application,
                Text = "CrossFire Reborn Control Center",
                ContextMenuStrip = menu,
                Visible = true
            };
            _trayIcon.DoubleClick += (_, _) => Dispatcher.Invoke(RestoreFromTray);
        }
        catch
        {
            // Non-fatal if shell tray is unavailable
        }
    }

    private void DisposeTrayIcon()
    {
        if (_trayIcon is not null)
        {
            _trayIcon.Visible = false;
            _trayIcon.Dispose();
            _trayIcon = null;
        }
    }

    private void RestoreFromTray()
    {
        Show();
        if (WindowState == WindowState.Minimized)
        {
            WindowState = WindowState.Normal;
        }
        Activate();
        Topmost = true;
        Topmost = false;
        Focus();
    }

    public void ExitCompletely()
    {
        _isExplicitExit = true;
        DisposeTrayIcon();
        Close();
        System.Windows.Application.Current.Shutdown();
    }

    private void MainWindow_Closing(object? sender, CancelEventArgs e)
    {
        // Minimize to tray when enabled and user clicked X (not explicit Exit from tray or self-test)
        if (!_isExplicitExit &&
            string.IsNullOrWhiteSpace(App.SelfTestCaptureDir) &&
            _viewModel.MinimizeToTrayOnClose &&
            _trayIcon is not null)
        {
            e.Cancel = true;
            Hide();
            if (!_trayHintShown)
            {
                _trayHintShown = true;
                _trayIcon.ShowBalloonTip(
                    2200,
                    "CrossFire Reborn",
                    "Свёрнуто в системный трей. Для полного выхода нажмите ПКМ по иконке → Выход.",
                    WinForms.ToolTipIcon.Info);
            }
        }
        else
        {
            DisposeTrayIcon();
        }
    }

    private async Task RunSelfTestCaptureAsync(string outDir)
    {
        try
        {
            Directory.CreateDirectory(outDir);
            Width = 1366;
            Height = 768;
            UpdateLayout();

            // Wait for live telemetry ticks from CrossFireCore
            await Task.Delay(3200);
            SaveWindowPng(Path.Combine(outDir, "01_overview.png"));

            // Start live Phase 6 TestRenderer to capture live FPS graph on Overview
            await _viewModel.ToggleTestRenderCommand.ExecuteAsync(null);
            await Task.Delay(4200);
            SaveWindowPng(Path.Combine(outDir, "02_overview_live_fps.png"));
            await _viewModel.ToggleTestRenderCommand.ExecuteAsync(null);
            await Task.Delay(600);

            // VRAM Manager + seed real workload
            _viewModel.NavigateCommand.Execute("VramManager");
            await Task.Delay(700);
            await _viewModel.SeedVramWorkloadCommand.ExecuteAsync(null);
            await Task.Delay(1200);
            SaveWindowPng(Path.Combine(outDir, "03_vram_manager.png"));

            // Performance Lab + Compute Assist + Phase 6 Comparative Render Benchmark
            _viewModel.NavigateCommand.Execute("PerformanceLab");
            await Task.Delay(700);
            await _viewModel.RunComputeAssistTestCommand.ExecuteAsync(null);
            await _viewModel.RunRenderBenchmarkCommand.ExecuteAsync(null);
            await Task.Delay(900);
            SaveWindowPng(Path.Combine(outDir, "04_performance_lab.png"));

            // Settings
            _viewModel.NavigateCommand.Execute("Settings");
            await Task.Delay(700);
            SaveWindowPng(Path.Combine(outDir, "05_settings.png"));

            // GPU Manager
            _viewModel.NavigateCommand.Execute("GpuManager");
            await Task.Delay(700);
            SaveWindowPng(Path.Combine(outDir, "06_gpu_manager.png"));

            // Game Library
            _viewModel.NavigateCommand.Execute("GameLibrary");
            await Task.Delay(700);
            SaveWindowPng(Path.Combine(outDir, "07_game_library.png"));
        }
        catch (Exception ex)
        {
            App.WriteCrashLog("SelfTestCapture", ex);
        }
        finally
        {
            Close();
        }
    }

    private void SaveWindowPng(string filePath)
    {
        UpdateLayout();
        Dispatcher.Invoke(() => { }, DispatcherPriority.Render);

        int w = Math.Max(1, (int)Math.Round(ActualWidth));
        int h = Math.Max(1, (int)Math.Round(ActualHeight));
        var rtb = new RenderTargetBitmap(w, h, 96, 96, PixelFormats.Pbgra32);
        rtb.Render(RootBorder);

        var encoder = new PngBitmapEncoder();
        encoder.Frames.Add(BitmapFrame.Create(rtb));
        using var fs = File.Create(filePath);
        encoder.Save(fs);
    }

    private void UpdateMaximizedPadding()
    {
        // Standard DWM maximized frame compensation for WindowChrome + SingleBorderWindow
        RootBorder.Padding = WindowState == WindowState.Maximized
            ? new Thickness(7)
            : new Thickness(0);
    }

    private void OnViewModelPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName == nameof(MainViewModel.CurrentPage))
        {
            var fade = new DoubleAnimation(0.55, 1.0, TimeSpan.FromMilliseconds(220))
            {
                EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
            };
            var slide = new DoubleAnimation(8.0, 0.0, TimeSpan.FromMilliseconds(220))
            {
                EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
            };
            ContentHost.BeginAnimation(OpacityProperty, fade);
            PageSlideTransform.BeginAnimation(TranslateTransform.YProperty, slide);
        }
    }

    private void TitleBar_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        if (e.ClickCount == 2)
        {
            Maximize_Click(sender, e);
            return;
        }
        DragMove();
    }

    private void Minimize_Click(object sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;

    private void Maximize_Click(object sender, RoutedEventArgs e) =>
        WindowState = WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized;

    private void Close_Click(object sender, RoutedEventArgs e) => Close();
}
