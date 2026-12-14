using System.Windows;
using System.Windows.Media;
using System.Windows.Threading;

namespace CrossFireControlCenter.Controls;

/// <summary>
/// Smoothly animated 250-degree horseshoe radial arc gauge matching the reference GPU 0 / GPU 1 load ring.
/// </summary>
public sealed class HorseshoeGaugeControl : FrameworkElement
{
    public static readonly DependencyProperty ValueProperty =
        DependencyProperty.Register(nameof(Value), typeof(double), typeof(HorseshoeGaugeControl),
            new FrameworkPropertyMetadata(72.0, FrameworkPropertyMetadataOptions.AffectsRender, OnTargetValueChanged));

    public static readonly DependencyProperty AccentStartColorProperty =
        DependencyProperty.Register(nameof(AccentStartColor), typeof(Color), typeof(HorseshoeGaugeControl),
            new FrameworkPropertyMetadata(Color.FromRgb(0x1E, 0x80, 0xF5), FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty AccentEndColorProperty =
        DependencyProperty.Register(nameof(AccentEndColor), typeof(Color), typeof(HorseshoeGaugeControl),
            new FrameworkPropertyMetadata(Color.FromRgb(0x38, 0xCE, 0xFF), FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty TrackColorProperty =
        DependencyProperty.Register(nameof(TrackColor), typeof(Color), typeof(HorseshoeGaugeControl),
            new FrameworkPropertyMetadata(Color.FromRgb(0x19, 0x26, 0x3A), FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty StrokeWidthProperty =
        DependencyProperty.Register(nameof(StrokeWidth), typeof(double), typeof(HorseshoeGaugeControl),
            new FrameworkPropertyMetadata(6.2, FrameworkPropertyMetadataOptions.AffectsRender));

    private double _displayedValue = 72.0;
    private bool _initialized;
    private readonly DispatcherTimer _animTimer;

    public HorseshoeGaugeControl()
    {
        SnapsToDevicePixels = false;
        _animTimer = new DispatcherTimer(DispatcherPriority.Render) { Interval = TimeSpan.FromMilliseconds(16) };
        _animTimer.Tick += OnAnimTick;
        Loaded += (_, _) =>
        {
            _displayedValue = Value;
            _initialized = true;
            InvalidateVisual();
        };
        Unloaded += (_, _) => _animTimer.Stop();
    }

    public double Value
    {
        get => (double)GetValue(ValueProperty);
        set => SetValue(ValueProperty, value);
    }

    public Color AccentStartColor
    {
        get => (Color)GetValue(AccentStartColorProperty);
        set => SetValue(AccentStartColorProperty, value);
    }

    public Color AccentEndColor
    {
        get => (Color)GetValue(AccentEndColorProperty);
        set => SetValue(AccentEndColorProperty, value);
    }

    public Color TrackColor
    {
        get => (Color)GetValue(TrackColorProperty);
        set => SetValue(TrackColorProperty, value);
    }

    public double StrokeWidth
    {
        get => (double)GetValue(StrokeWidthProperty);
        set => SetValue(StrokeWidthProperty, value);
    }

    private static void OnTargetValueChanged(DependencyObject d, DependencyPropertyChangedEventArgs e)
    {
        if (d is not HorseshoeGaugeControl g) return;
        if (!g._initialized)
        {
            g._displayedValue = (double)e.NewValue;
            g.InvalidateVisual();
            return;
        }
        if (!g._animTimer.IsEnabled)
        {
            g._animTimer.Start();
        }
    }

    private void OnAnimTick(object? sender, EventArgs e)
    {
        double target = Math.Clamp(Value, 0.0, 100.0);
        double diff = target - _displayedValue;
        if (Math.Abs(diff) < 0.15)
        {
            _displayedValue = target;
            _animTimer.Stop();
        }
        else
        {
            _displayedValue += diff * 0.22;
        }
        InvalidateVisual();
    }

    protected override void OnRender(DrawingContext dc)
    {
        double w = ActualWidth;
        double h = ActualHeight;
        if (w <= 8 || h <= 8) return;

        double thickness = StrokeWidth;
        double radius = (Math.Min(w, h) - thickness - 4.0) * 0.5;
        if (radius <= 4) return;

        var center = new Point(w * 0.5, h * 0.50);
        const double startDeg = 168.0; // Left, slightly below the horizon
        const double sweepMaxDeg = 204.0; // Open-bottom arc like the reference

        // 1. Background track
        var trackGeo = BuildArcGeometry(center, radius, startDeg, sweepMaxDeg);
        var trackBrush = new LinearGradientBrush(
            Color.FromArgb(0xE0, TrackColor.R, TrackColor.G, TrackColor.B),
            Color.FromArgb(0xFF, (byte)Math.Min(255, TrackColor.R + 28), (byte)Math.Min(255, TrackColor.G + 28), (byte)Math.Min(255, TrackColor.B + 28)),
            new Point(0, 1), new Point(1, 0));
        var trackPen = new Pen(trackBrush, thickness)
        {
            StartLineCap = PenLineCap.Round,
            EndLineCap = PenLineCap.Round
        };
        dc.DrawGeometry(null, trackPen, trackGeo);

        // 2. Soft outer glow + active value arc
        double pct = Math.Clamp(_displayedValue, 0.0, 100.0) / 100.0;
        if (pct <= 0.005)
        {
            // idle: bright cap at the start of the arc so the gauge never looks empty
            var capGeo = BuildArcGeometry(center, radius, startDeg, 6.0);
            dc.DrawGeometry(null, new Pen(new SolidColorBrush(AccentStartColor), thickness) { StartLineCap = PenLineCap.Round, EndLineCap = PenLineCap.Round }, capGeo);
        }
        if (pct > 0.005)
        {
            double activeSweep = sweepMaxDeg * pct;
            var activeGeo = BuildArcGeometry(center, radius, startDeg, activeSweep);

            var glowColor = Color.FromArgb(75, AccentEndColor.R, AccentEndColor.G, AccentEndColor.B);
            var glowPen = new Pen(new SolidColorBrush(glowColor), thickness + 4.5)
            {
                StartLineCap = PenLineCap.Round,
                EndLineCap = PenLineCap.Round
            };
            dc.DrawGeometry(null, glowPen, activeGeo);

            var grad = new LinearGradientBrush(AccentStartColor, AccentEndColor, new Point(0, 1), new Point(1, 0));
            var activePen = new Pen(grad, thickness)
            {
                StartLineCap = PenLineCap.Round,
                EndLineCap = PenLineCap.Round
            };
            dc.DrawGeometry(null, activePen, activeGeo);
        }
    }

    private static StreamGeometry BuildArcGeometry(Point center, double radius, double startAngleDeg, double sweepAngleDeg)
    {
        double startRad = startAngleDeg * Math.PI / 180.0;
        double endRad = (startAngleDeg + sweepAngleDeg) * Math.PI / 180.0;

        var p0 = new Point(center.X + radius * Math.Cos(startRad), center.Y + radius * Math.Sin(startRad));
        var p1 = new Point(center.X + radius * Math.Cos(endRad), center.Y + radius * Math.Sin(endRad));

        var geo = new StreamGeometry();
        using (var ctx = geo.Open())
        {
            ctx.BeginFigure(p0, isFilled: false, isClosed: false);
            ctx.ArcTo(p1, new Size(radius, radius), 0, isLargeArc: sweepAngleDeg > 180.0, SweepDirection.Clockwise, isStroked: true, isSmoothJoin: true);
        }
        geo.Freeze();
        return geo;
    }
}
