using System.ComponentModel;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Effects;
using System.Windows.Threading;
using CrossFireDesignPreview.ViewModels;

namespace CrossFireDesignPreview;

public partial class MainWindow : Window
{
    public PrototypeViewModel ViewModel { get; }

    public MainWindow()
    {
        InitializeComponent();
        ViewModel = new PrototypeViewModel();
        DataContext = ViewModel;
        ViewModel.PropertyChanged += OnViewModelPropertyChanged;
        StateChanged += OnWindowStateChanged;
        Loaded += (_, _) =>
        {
            InitToast();
            PlayIntro();
            var startup = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(700) };
            startup.Tick += (_, _) => { startup.Stop(); ViewModel.ShowStartupNotification(); };
            startup.Start();
            Dispatcher.BeginInvoke(DispatcherPriority.ApplicationIdle, new Action(ApplyGlowPulses));
        };
    }

    // ---- Animations -------------------------------------------------------
    private readonly HashSet<DropShadowEffect> _pulsing = new();
    private readonly Random _rng = new(7);

    /// <summary>Staggered fade + rise-in for every top-level block of the Overview page.</summary>
    private void PlayIntro()
    {
        int i = 0;
        foreach (UIElement child in OverviewPage.Children)
        {
            if (child is not FrameworkElement fe) continue;
            var tt = new TranslateTransform(0, 14);
            if (fe.RenderTransform is null || fe.RenderTransform == Transform.Identity) fe.RenderTransform = tt;
            else tt = null!;
            var begin = TimeSpan.FromMilliseconds(60 + i * 55);
            var fade = new DoubleAnimation(0, 1, TimeSpan.FromMilliseconds(420)) { BeginTime = begin };
            fe.Opacity = 0;
            fe.BeginAnimation(OpacityProperty, fade);
            if (tt != null)
            {
                tt.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation(14, 0, TimeSpan.FromMilliseconds(480))
                {
                    BeginTime = begin,
                    EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
                });
            }
            i++;
        }
    }

    /// <summary>Finds every coloured glow (DropShadowEffect with zero depth) and makes it breathe.</summary>
    private void ApplyGlowPulses() => WalkForGlows(this);

    private void WalkForGlows(DependencyObject node)
    {
        if (node is UIElement ui && ui.Effect is DropShadowEffect fx && fx.ShadowDepth == 0 && fx.Color != Colors.Black)
        {
            if (fx.IsFrozen) { fx = fx.Clone(); ui.Effect = fx; }
            if (_pulsing.Add(fx))
            {
                double period = 2.2 + _rng.NextDouble() * 1.8;
                var begin = TimeSpan.FromMilliseconds(_rng.Next(0, 1400));
                var dur = new Duration(TimeSpan.FromSeconds(period));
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

    private void OnViewModelPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName != null && e.PropertyName.StartsWith("Is") && e.PropertyName.EndsWith("Page"))
            Dispatcher.BeginInvoke(DispatcherPriority.ApplicationIdle, new Action(ApplyGlowPulses));
        if (e.PropertyName == nameof(PrototypeViewModel.BannerPulseKey))
        {
            // Smooth slide-in + fade animation for the top-right dynamic notification banner
            var slide = new DoubleAnimation(28, 0, TimeSpan.FromMilliseconds(260))
            {
                EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
            };
            var fade = new DoubleAnimation(0.25, 1.0, TimeSpan.FromMilliseconds(240));
            ToastSlideTransform.BeginAnimation(System.Windows.Media.TranslateTransform.XProperty, slide);
            ToastBanner.BeginAnimation(OpacityProperty, fade);
            RestartToastTimer();
        }
        else if (e.PropertyName == nameof(PrototypeViewModel.IsBannerVisible) && !ViewModel.IsBannerVisible)
        {
            _toastTimer.Stop();
        }
    }

    // ---- Toast notification: appears on events, auto-hides, pauses while hovered ----
    private readonly DispatcherTimer _toastTimer = new() { Interval = TimeSpan.FromSeconds(6.5) };

    private void InitToast()
    {
        _toastTimer.Tick += (_, _) => { _toastTimer.Stop(); HideToast(); };
        ToastBanner.MouseEnter += (_, _) => { _toastTimer.Stop(); ToastBanner.BeginAnimation(OpacityProperty, null); ToastBanner.Opacity = 1; };
        ToastBanner.MouseLeave += (_, _) => RestartToastTimer();
    }

    private void RestartToastTimer() { _toastTimer.Stop(); _toastTimer.Start(); }

    private void HideToast()
    {
        var fade = new DoubleAnimation(1, 0, TimeSpan.FromMilliseconds(320));
        var slide = new DoubleAnimation(0, 28, TimeSpan.FromMilliseconds(320)) { EasingFunction = new CubicEase { EasingMode = EasingMode.EaseIn } };
        fade.Completed += (_, _) => ViewModel.IsBannerVisible = false;
        ToastSlideTransform.BeginAnimation(TranslateTransform.XProperty, slide);
        ToastBanner.BeginAnimation(OpacityProperty, fade);
    }

    private void OnWindowStateChanged(object? sender, EventArgs e)
    {
        OuterWindowBorder.CornerRadius = WindowState == WindowState.Maximized ? new CornerRadius(0) : new CornerRadius(8);
        OuterWindowBorder.BorderThickness = WindowState == WindowState.Maximized ? new Thickness(0) : new Thickness(1);
    }

    private void TitleBar_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        if (e.ClickCount == 2)
        {
            Maximize_Click(sender, e);
            return;
        }
        if (e.LeftButton == MouseButtonState.Pressed)
        {
            DragMove();
        }
    }

    private void Minimize_Click(object sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;

    private void Maximize_Click(object sender, RoutedEventArgs e) =>
        WindowState = WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized;

    private void Close_Click(object sender, RoutedEventArgs e) => Close();
}
