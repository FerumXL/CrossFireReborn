using System.Windows;
using System.ComponentModel;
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
            _vm.PrimaryGpuCard.PropertyChanged -= OnCardChanged;
            _vm.SecondaryGpuCard.PropertyChanged -= OnCardChanged;
        }
        _vm = DataContext as MainViewModel;
        if (_vm is not null)
        {
            _vm.TelemetryHistoryUpdated += OnTelemetryUpdated;
            _vm.PrimaryGpuCard.PropertyChanged += OnCardChanged;
            _vm.SecondaryGpuCard.PropertyChanged += OnCardChanged;
            UpdateFan(FanRot0, _vm.PrimaryGpuCard.FanSpeedValue);
            UpdateFan(FanRot1, _vm.SecondaryGpuCard.FanSpeedValue);
            OnTelemetryUpdated();
        }
    }

    // Live telemetry -> series for the two overview charts
    private void OnTelemetryUpdated()
    {
        if (_vm is null) return;
        var g0 = new List<double>(_vm.ResourceHistory.Count);
        var g1 = new List<double>(_vm.ResourceHistory.Count);
        var cpu = new List<double>(_vm.ResourceHistory.Count);
        foreach (var p in _vm.ResourceHistory)
        {
            g0.Add(p.Gpu0);
            g1.Add(p.Gpu1);
            cpu.Add(p.Cpu);
        }
        ResChart.SeriesA = g0;
        ResChart.SeriesB = g1;
        ResChart.SeriesC = cpu;
        ResChart.Revision++;

        FpsChart.SeriesA = _vm.FpsHistory.ToList();
        FpsChart.Revision++;
    }

    private void OnCardChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName != nameof(GpuCardViewModel.FanSpeedValue) || sender is not GpuCardViewModel card) return;
        UpdateFan(ReferenceEquals(card, _vm?.PrimaryGpuCard) ? FanRot0 : FanRot1, card.FanSpeedValue);
    }

    private readonly Dictionary<RotateTransform, double> _fanPercent = new();

    // Rotation speed is proportional to the real fan speed: 100% = 4 rev/s, 25% = 1 rev/s; N/A or 0% = still
    private void UpdateFan(RotateTransform rot, double percent)
    {
        if (_fanPercent.TryGetValue(rot, out var last) && Math.Abs(last - percent) < 2) return;
        _fanPercent[rot] = percent;
        double from = rot.Angle % 360;
        if (percent <= 0.5)
        {
            rot.BeginAnimation(RotateTransform.AngleProperty, null);
            rot.Angle = from;
            return;
        }
        double period = Math.Clamp(25.0 / percent, 0.25, 8.0);
        rot.BeginAnimation(RotateTransform.AngleProperty,
            new DoubleAnimation(from, from + 360, TimeSpan.FromSeconds(period)) { RepeatBehavior = RepeatBehavior.Forever });
    }
}
