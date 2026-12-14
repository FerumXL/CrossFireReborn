using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Animation;
using CrossFireControlCenter.ViewModels;

namespace CrossFireControlCenter.Views;

public partial class OverviewView : UserControl
{
    private MainViewModel? _vm;

    public OverviewView()
    {
        InitializeComponent();
        DataContextChanged += OnDataContextChanged;
    }

    private void OnDataContextChanged(object sender, DependencyPropertyChangedEventArgs e)
    {
        if (_vm is not null)
        {
            _vm.TelemetryHistoryUpdated -= OnTelemetryUpdated;
            _vm.Notifications.BannerAnimated -= OnBannerAnimated;
        }
        _vm = DataContext as MainViewModel;
        if (_vm is not null)
        {
            _vm.TelemetryHistoryUpdated += OnTelemetryUpdated;
            _vm.Notifications.BannerAnimated += OnBannerAnimated;
            ResourceChart.UpdateSeries(_vm.ResourceHistory);
        }
    }

    private void OnTelemetryUpdated()
    {
        if (_vm is not null)
        {
            ResourceChart.UpdateSeries(_vm.ResourceHistory);
            UpdateFpsChart(_vm.FpsHistory);
        }
    }

    private void UpdateFpsChart(IList<double> history)
    {
        if (FpsChartCanvas is null || FpsLinePolyline is null || FpsAreaPolygon is null) return;
        double w = FpsChartCanvas.ActualWidth;
        double h = FpsChartCanvas.ActualHeight;
        if (w < 10 || h < 10 || history.Count < 2)
        {
            FpsLinePolyline.Points.Clear();
            FpsAreaPolygon.Points.Clear();
            return;
        }

        double maxFps = Math.Max(120.0, history.Max() * 1.15);
        var linePts = new PointCollection(history.Count);
        var areaPts = new PointCollection(history.Count + 2);
        areaPts.Add(new Point(0, h));

        double stepX = w / Math.Max(1, history.Count - 1);
        for (int i = 0; i < history.Count; i++)
        {
            double x = i * stepX;
            double norm = Math.Clamp(history[i] / maxFps, 0.0, 1.0);
            double y = h - (norm * (h - 6.0)) - 3.0;
            var pt = new Point(x, y);
            linePts.Add(pt);
            areaPts.Add(pt);
        }
        areaPts.Add(new Point(w, h));

        FpsLinePolyline.Points = linePts;
        FpsAreaPolygon.Points = areaPts;
    }

    private void OnBannerAnimated()
    {
        var slideIn = new DoubleAnimation(22.0, 0.0, TimeSpan.FromMilliseconds(280))
        {
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
        };
        var fadeIn = new DoubleAnimation(0.0, 1.0, TimeSpan.FromMilliseconds(260))
        {
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
        };

        ToastSlideTransform.BeginAnimation(TranslateTransform.XProperty, slideIn);
        NotificationToastHost.BeginAnimation(OpacityProperty, fadeIn);
    }
}
