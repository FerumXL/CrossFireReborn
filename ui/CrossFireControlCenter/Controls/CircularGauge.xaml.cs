using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Animation;

namespace CrossFireControlCenter.Controls;

public partial class CircularGauge : UserControl
{
    public static readonly DependencyProperty PercentageProperty =
        DependencyProperty.Register(nameof(Percentage), typeof(double), typeof(CircularGauge),
            new PropertyMetadata(0.0, OnTargetPercentageChanged));

    private static readonly DependencyProperty AnimatedPercentageProperty =
        DependencyProperty.Register(nameof(AnimatedPercentage), typeof(double), typeof(CircularGauge),
            new PropertyMetadata(0.0, OnVisualChanged));

    public static readonly DependencyProperty DisplayTextProperty =
        DependencyProperty.Register(nameof(DisplayText), typeof(string), typeof(CircularGauge),
            new PropertyMetadata("0%", OnVisualChanged));

    public static readonly DependencyProperty AccentBrushProperty =
        DependencyProperty.Register(nameof(AccentBrush), typeof(Brush), typeof(CircularGauge),
            new PropertyMetadata(new SolidColorBrush(Color.FromRgb(45, 165, 255)), OnVisualChanged));

    public double Percentage
    {
        get => (double)GetValue(PercentageProperty);
        set => SetValue(PercentageProperty, value);
    }

    private double AnimatedPercentage
    {
        get => (double)GetValue(AnimatedPercentageProperty);
        set => SetValue(AnimatedPercentageProperty, value);
    }

    public string DisplayText
    {
        get => (string)GetValue(DisplayTextProperty);
        set => SetValue(DisplayTextProperty, value);
    }

    public Brush AccentBrush
    {
        get => (Brush)GetValue(AccentBrushProperty);
        set => SetValue(AccentBrushProperty, value);
    }

    public CircularGauge()
    {
        InitializeComponent();
        Loaded += (_, _) => Redraw();
    }

    private static void OnTargetPercentageChanged(DependencyObject d, DependencyPropertyChangedEventArgs e)
    {
        if (d is not CircularGauge gauge) return;
        double target = Math.Clamp((double)e.NewValue, 0.0, 100.0);

        var anim = new DoubleAnimation
        {
            To = target,
            Duration = TimeSpan.FromMilliseconds(520),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
        };
        gauge.BeginAnimation(AnimatedPercentageProperty, anim, HandoffBehavior.SnapshotAndReplace);
    }

    private static void OnVisualChanged(DependencyObject d, DependencyPropertyChangedEventArgs e)
    {
        if (d is CircularGauge gauge)
        {
            gauge.Redraw();
        }
    }

    private void Redraw()
    {
        // Exact 220° upper-horseshoe speedometer arc matching reference (160° -> 380°, open at bottom!)
        const double cx = 49.0;
        const double cy = 48.0;
        const double r = 37.0;
        const double startAngle = 160.0;
        const double totalSweep = 220.0;

        TrackPath.Data = BuildArc(cx, cy, r, startAngle, totalSweep);
        ArcPath.Stroke = AccentBrush;
        GlowArcPath.Stroke = AccentBrush;

        double clamped = Math.Clamp(AnimatedPercentage, 0.0, 100.0);
        if (clamped > 0.5)
        {
            var arcGeo = BuildArc(cx, cy, r, startAngle, totalSweep * (clamped / 100.0));
            ArcPath.Data = arcGeo;
            GlowArcPath.Data = arcGeo;
            ArcPath.Visibility = Visibility.Visible;
            GlowArcPath.Visibility = Visibility.Visible;
        }
        else
        {
            ArcPath.Visibility = Visibility.Collapsed;
            GlowArcPath.Visibility = Visibility.Collapsed;
        }

        ValueText.Text = string.IsNullOrWhiteSpace(DisplayText) ? "Н/Д" : DisplayText;
    }

    private static Geometry BuildArc(double cx, double cy, double r, double startDeg, double sweepDeg)
    {
        double startRad = startDeg * Math.PI / 180.0;
        double endRad = (startDeg + sweepDeg) * Math.PI / 180.0;

        Point startPt = new(cx + r * Math.Cos(startRad), cy + r * Math.Sin(startRad));
        Point endPt = new(cx + r * Math.Cos(endRad), cy + r * Math.Sin(endRad));

        var fig = new PathFigure { StartPoint = startPt, IsClosed = false };
        fig.Segments.Add(new ArcSegment
        {
            Point = endPt,
            Size = new Size(r, r),
            IsLargeArc = sweepDeg > 180.0,
            SweepDirection = SweepDirection.Clockwise
        });

        var geo = new PathGeometry();
        geo.Figures.Add(fig);
        return geo;
    }
}
