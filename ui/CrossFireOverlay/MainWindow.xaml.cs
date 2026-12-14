using System.ComponentModel;
using System.Drawing;
using System.IO;
using System.Windows;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Effects;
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
        _viewModel.Notifications.PropertyChanged += OnNotificationsChanged;
        _viewModel.Notifications.BannerAnimated += OnBannerAnimated;
        _toastTimer.Tick += (_, _) => { _toastTimer.Stop(); HideToast(); };
        Loaded += (_, _) => Dispatcher.BeginInvoke(DispatcherPriority.ApplicationIdle, new Action(() => WalkForGlows(this)));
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
            Left = 20; Top = 20;
            Width = 1672;
            Height = 941;
            UpdateLayout();

            // Wait for live telemetry ticks from CrossFireCore + toast animation
            await Task.Delay(3800);
            SaveWindowPng(Path.Combine(outDir, "01_overview.png"));

            string[] pages = { "GpuManager", "GameLibrary", "PerformanceLab", "VramManager", "RuntimeMonitor", "Settings" };
            int i = 2;
            foreach (var page in pages)
            {
                _viewModel.NavigateCommand.Execute(page);
                if (page == "VramManager") { _viewModel.SeedVramWorkloadCommand.Execute(null); await Task.Delay(600); }
                await Task.Delay(900);
                SelectSecondRowInGrids(this); // exercises the selected-row look in the capture
                await Task.Delay(250);
                SaveWindowPng(Path.Combine(outDir, $"{i++:00}_{page}.png"));
            }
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

    private static void SelectSecondRowInGrids(DependencyObject root)
    {
        int n = System.Windows.Media.VisualTreeHelper.GetChildrenCount(root);
        for (int k = 0; k < n; k++)
        {
            var child = System.Windows.Media.VisualTreeHelper.GetChild(root, k);
            if (child is System.Windows.Controls.DataGrid g && g.IsVisible && g.Items.Count > 1) g.SelectedIndex = 1;
            SelectSecondRowInGrids(child);
        }
    }

    private void SaveWindowPng(string filePath)
    {
        UpdateLayout();
        Dispatcher.Invoke(() => { }, DispatcherPriority.Render);

        int w = Math.Max(1, (int)Math.Round(ActualWidth));
        int h = Math.Max(1, (int)Math.Round(ActualHeight));
        var rtb = new RenderTargetBitmap(w, h, 96, 96, PixelFormats.Pbgra32);
        rtb.Render(OuterWindowBorder);

        var encoder = new PngBitmapEncoder();
        encoder.Frames.Add(BitmapFrame.Create(rtb));
        using var fs = File.Create(filePath);
        encoder.Save(fs);
    }

    private void UpdateMaximizedPadding()
    {
        // Standard DWM maximized frame compensation for WindowChrome + SingleBorderWindow
        OuterWindowBorder.CornerRadius = WindowState == WindowState.Maximized ? new CornerRadius(0) : new CornerRadius(8);
        OuterWindowBorder.BorderThickness = WindowState == WindowState.Maximized ? new Thickness(0) : new Thickness(1);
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
            Dispatcher.BeginInvoke(DispatcherPriority.ApplicationIdle, new Action(() => WalkForGlows(this)));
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

    // ---- Notification toast: shown for every banner/toast event, hides itself --------------------
    private readonly DispatcherTimer _toastTimer = new() { Interval = TimeSpan.FromSeconds(6.5) };

    private DateTime _popupClosedUtc = DateTime.MinValue;

    private void OnNotificationsChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName == nameof(Services.NotificationService.IsPopupOpen) && !_viewModel.Notifications.IsPopupOpen)
            _popupClosedUtc = DateTime.UtcNow;
    }

    // A click on the bell while the popup is open first closes it (StaysOpen=False), so it must not re-open it
    private void Bell_Click(object sender, RoutedEventArgs e)
    {
        if ((DateTime.UtcNow - _popupClosedUtc).TotalMilliseconds < 350) return;
        _viewModel.Notifications.TogglePopup();
    }

    private void OnBannerAnimated()
    {
        ToastBanner.Visibility = Visibility.Visible;
        var slide = new DoubleAnimation(30, 0, TimeSpan.FromMilliseconds(300)) { EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut } };
        ToastSlideTransform.BeginAnimation(TranslateTransform.XProperty, slide);
        ToastBanner.BeginAnimation(OpacityProperty, new DoubleAnimation(0, 1, TimeSpan.FromMilliseconds(260)));
        _toastTimer.Stop();
        _toastTimer.Start();
        Dispatcher.BeginInvoke(DispatcherPriority.ApplicationIdle, new Action(() => WalkForGlows(ToastBanner)));
    }

    private void HideToast()
    {
        if (ToastBanner.IsMouseOver) { _toastTimer.Start(); return; }
        var fade = new DoubleAnimation(1, 0, TimeSpan.FromMilliseconds(320));
        fade.Completed += (_, _) => ToastBanner.Visibility = Visibility.Collapsed;
        ToastSlideTransform.BeginAnimation(TranslateTransform.XProperty,
            new DoubleAnimation(0, 30, TimeSpan.FromMilliseconds(320)) { EasingFunction = new CubicEase { EasingMode = EasingMode.EaseIn } });
        ToastBanner.BeginAnimation(OpacityProperty, fade);
    }

    private void ToastClose_Click(object sender, RoutedEventArgs e)
    {
        _toastTimer.Stop();
        HideToast();
    }

    // ---- Breathing glows ----------------------------------------------------------------------------
    private readonly HashSet<DropShadowEffect> _pulsing = new();
    private readonly Random _rng = new(7);

    private void WalkForGlows(DependencyObject node)
    {
        if (node is UIElement ui && ui.Effect is DropShadowEffect fx && fx.ShadowDepth == 0 && fx.Color != Colors.Black)
        {
            if (fx.IsFrozen) { fx = fx.Clone(); ui.Effect = fx; }
            if (_pulsing.Add(fx))
            {
                var dur = new Duration(TimeSpan.FromSeconds(2.2 + _rng.NextDouble() * 1.8));
                var begin = TimeSpan.FromMilliseconds(_rng.Next(0, 1400));
                var ease = new SineEase { EasingMode = EasingMode.EaseInOut };
                fx.BeginAnimation(DropShadowEffect.OpacityProperty, new DoubleAnimation(fx.Opacity * 0.45, Math.Min(1, fx.Opacity * 1.1), dur)
                { AutoReverse = true, RepeatBehavior = RepeatBehavior.Forever, EasingFunction = ease, BeginTime = begin });
                fx.BeginAnimation(DropShadowEffect.BlurRadiusProperty, new DoubleAnimation(fx.BlurRadius * 0.8, fx.BlurRadius * 1.2, dur)
                { AutoReverse = true, RepeatBehavior = RepeatBehavior.Forever, EasingFunction = ease, BeginTime = begin });
            }
        }
        int n = VisualTreeHelper.GetChildrenCount(node);
        for (int i = 0; i < n; i++) WalkForGlows(VisualTreeHelper.GetChild(node, i));
    }
}
