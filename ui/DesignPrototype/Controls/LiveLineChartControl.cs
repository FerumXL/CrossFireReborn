using System.Globalization;
using System.Windows;
using System.Windows.Media;

namespace CrossFireDesignPreview.Controls;

/// <summary>
/// High-DPI real-time chart control supporting both single-series area mode (FPS purple chart)
/// and 3-series mode (Resource Usage: GPU 0 blue, GPU 1 red, CPU violet) matching the reference screenshot.
/// </summary>
public sealed class LiveLineChartControl : FrameworkElement
{
    public static readonly DependencyProperty IsMultiSeriesProperty =
        DependencyProperty.Register(nameof(IsMultiSeries), typeof(bool), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(false, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty MaxYProperty =
        DependencyProperty.Register(nameof(MaxY), typeof(double), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(120.0, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty SeriesAProperty =
        DependencyProperty.Register(nameof(SeriesA), typeof(IReadOnlyList<double>), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty SeriesBProperty =
        DependencyProperty.Register(nameof(SeriesB), typeof(IReadOnlyList<double>), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty SeriesCProperty =
        DependencyProperty.Register(nameof(SeriesC), typeof(IReadOnlyList<double>), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty AxisFontSizeProperty =
        DependencyProperty.Register(nameof(AxisFontSize), typeof(double), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(10.0, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty LeftAxisWidthProperty =
        DependencyProperty.Register(nameof(LeftAxisWidth), typeof(double), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(-1.0, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty LineScaleProperty =
        DependencyProperty.Register(nameof(LineScale), typeof(double), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(1.0, FrameworkPropertyMetadataOptions.AffectsRender));

    public static readonly DependencyProperty RevisionProperty =
        DependencyProperty.Register(nameof(Revision), typeof(int), typeof(LiveLineChartControl),
            new FrameworkPropertyMetadata(0, FrameworkPropertyMetadataOptions.AffectsRender));

    private static readonly Typeface AxisTypeface = new(new FontFamily("Segoe UI"), FontStyles.Normal, FontWeights.Normal, FontStretches.Normal);

    public bool IsMultiSeries
    {
        get => (bool)GetValue(IsMultiSeriesProperty);
        set => SetValue(IsMultiSeriesProperty, value);
    }

    public double MaxY
    {
        get => (double)GetValue(MaxYProperty);
        set => SetValue(MaxYProperty, value);
    }

    public IReadOnlyList<double>? SeriesA
    {
        get => (IReadOnlyList<double>?)GetValue(SeriesAProperty);
        set => SetValue(SeriesAProperty, value);
    }

    public IReadOnlyList<double>? SeriesB
    {
        get => (IReadOnlyList<double>?)GetValue(SeriesBProperty);
        set => SetValue(SeriesBProperty, value);
    }

    public IReadOnlyList<double>? SeriesC
    {
        get => (IReadOnlyList<double>?)GetValue(SeriesCProperty);
        set => SetValue(SeriesCProperty, value);
    }

    public double AxisFontSize
    {
        get => (double)GetValue(AxisFontSizeProperty);
        set => SetValue(AxisFontSizeProperty, value);
    }

    public double LeftAxisWidth
    {
        get => (double)GetValue(LeftAxisWidthProperty);
        set => SetValue(LeftAxisWidthProperty, value);
    }

    public double LineScale
    {
        get => (double)GetValue(LineScaleProperty);
        set => SetValue(LineScaleProperty, value);
    }

    public int Revision
    {
        get => (int)GetValue(RevisionProperty);
        set => SetValue(RevisionProperty, value);
    }

    protected override void OnRender(DrawingContext dc)
    {
        double w = ActualWidth;
        double h = ActualHeight;
        if (w < 40 || h < 30) return;

        double dpi = VisualTreeHelper.GetDpi(this).PixelsPerDip;
        double leftAxisW = LeftAxisWidth >= 0 ? LeftAxisWidth : (IsMultiSeries ? 32.0 : 24.0);
        double topPad = 0.0;
        double bottomPad = 0.0;
        double rightPad = 0.0;

        var plot = new Rect(leftAxisW, topPad, Math.Max(10, w - leftAxisW - rightPad), Math.Max(10, h - topPad - bottomPad));
        var gridPen = new Pen(new SolidColorBrush(Color.FromArgb(0x90, 0x1A, 0x26, 0x38)), 1.0);
        var labelBrush = new SolidColorBrush(Color.FromRgb(0x8E, 0x9C, 0xB0));

        // Draw Y-axis labels & crisp horizontal grid lines
        int steps = IsMultiSeries ? 4 : 6; // 100%,75%,50%,25%,0% OR 120,100,80,60,40,20,0
        for (int i = 0; i <= steps; i++)
        {
            double frac = (double)i / steps;
            double y = plot.Top + plot.Height * frac;
            double val = MaxY * (1.0 - frac);
            string text = IsMultiSeries ? $"{Math.Round(val):0}%" : $"{Math.Round(val):0}";

            var ft = new FormattedText(text, CultureInfo.InvariantCulture, FlowDirection.LeftToRight, AxisTypeface, AxisFontSize, labelBrush, dpi);
            dc.DrawText(ft, new Point(Math.Max(0, leftAxisW - ft.Width - 6.0), y - ft.Height * 0.5));
            dc.DrawLine(gridPen, new Point(plot.Left, Math.Round(y) + 0.5), new Point(plot.Right, Math.Round(y) + 0.5));
        }

        // Subtle vertical grid lines
        var vGridPen = new Pen(new SolidColorBrush(Color.FromArgb(0x35, 0x1A, 0x26, 0x38)), 1.0);
        for (int v = 1; v < 6; v++)
        {
            double vx = plot.Left + plot.Width * (v / 6.0);
            dc.DrawLine(vGridPen, new Point(Math.Round(vx) + 0.5, plot.Top), new Point(Math.Round(vx) + 0.5, plot.Bottom));
        }

        dc.PushClip(new RectangleGeometry(new Rect(plot.Left, plot.Top - 2, plot.Width, plot.Height + 4)));
        if (!IsMultiSeries)
        {
            // FPS Purple Area Chart (exact match to reference)
            DrawSeries(dc, plot, SeriesA, MaxY,
                Color.FromRgb(0xB2, 0x6B, 0xFF),
                Color.FromArgb(0xA6, 0x7A, 0x3B, 0xD6),
                Color.FromArgb(0x30, 0x4B, 0x23, 0x8E),
                strokeThickness: 2.1 * LineScale);
        }
        else
        {
            // CPU Purple (bottom), GPU 1 Red, GPU 0 Electric Blue (top)
            DrawSeries(dc, plot, SeriesC, MaxY,
                Color.FromRgb(0x93, 0x33, 0xEA),
                Color.FromArgb(0x58, 0x93, 0x33, 0xEA),
                Color.FromArgb(0x10, 0x93, 0x33, 0xEA),
                strokeThickness: 1.8 * LineScale);

            DrawSeries(dc, plot, SeriesB, MaxY,
                Color.FromRgb(0xEF, 0x3B, 0x4F),
                Color.FromArgb(0x50, 0xEF, 0x3B, 0x4F),
                Color.FromArgb(0x0A, 0xEF, 0x3B, 0x4F),
                strokeThickness: 1.9 * LineScale);

            DrawSeries(dc, plot, SeriesA, MaxY,
                Color.FromRgb(0x25, 0x88, 0xFF),
                Color.FromArgb(0x30, 0x25, 0x88, 0xFF),
                Color.FromArgb(0x06, 0x25, 0x88, 0xFF),
                strokeThickness: 2.0 * LineScale);
        }
        dc.Pop();
    }

    private static void DrawSeries(
        DrawingContext dc,
        Rect plot,
        IReadOnlyList<double>? values,
        double maxY,
        Color strokeColor,
        Color fillTop,
        Color fillBottom,
        double strokeThickness)
    {
        if (values is null || values.Count < 2 || maxY <= 0) return;

        int n = values.Count;
        var pts = new Point[n];
        for (int i = 0; i < n; i++)
        {
            double x = plot.Left + plot.Width * ((double)i / (n - 1));
            double norm = Math.Clamp(values[i] / maxY, 0.0, 1.0);
            double y = plot.Bottom - plot.Height * norm;
            pts[i] = new Point(x, y);
        }

        // Area fill
        var areaGeo = new StreamGeometry();
        using (var ctx = areaGeo.Open())
        {
            ctx.BeginFigure(new Point(pts[0].X, plot.Bottom), isFilled: true, isClosed: true);
            ctx.LineTo(pts[0], isStroked: false, isSmoothJoin: false);
            for (int i = 1; i < n; i++)
            {
                ctx.LineTo(pts[i], isStroked: false, isSmoothJoin: false);
            }
            ctx.LineTo(new Point(pts[n - 1].X, plot.Bottom), isStroked: false, isSmoothJoin: false);
        }
        areaGeo.Freeze();

        var fillBrush = new LinearGradientBrush(fillTop, fillBottom, new Point(0, 0), new Point(0, 1));
        fillBrush.Freeze();
        dc.DrawGeometry(fillBrush, null, areaGeo);

        // Crisp stroke + subtle glow
        var lineGeo = new StreamGeometry();
        using (var ctx = lineGeo.Open())
        {
            ctx.BeginFigure(pts[0], isFilled: false, isClosed: false);
            for (int i = 1; i < n; i++)
            {
                ctx.LineTo(pts[i], isStroked: true, isSmoothJoin: true);
            }
        }
        lineGeo.Freeze();

        var glowPen = new Pen(new SolidColorBrush(Color.FromArgb(55, strokeColor.R, strokeColor.G, strokeColor.B)), strokeThickness + 2.4);
        glowPen.Freeze();
        dc.DrawGeometry(null, glowPen, lineGeo);

        var linePen = new Pen(new SolidColorBrush(strokeColor), strokeThickness) { LineJoin = PenLineJoin.Round };
        linePen.Freeze();
        dc.DrawGeometry(null, linePen, lineGeo);
    }
}
