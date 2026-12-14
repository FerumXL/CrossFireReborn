using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Effects;
using System.Windows.Shapes;
using CrossFireControlCenter.ViewModels;

namespace CrossFireControlCenter.Controls;

public partial class LiveLineChart : UserControl
{
    private IReadOnlyList<TelemetryPoint> _points = Array.Empty<TelemetryPoint>();

    public LiveLineChart()
    {
        InitializeComponent();
        SizeChanged += (_, _) => Redraw();
    }

    public void UpdateSeries(IReadOnlyList<TelemetryPoint> points)
    {
        _points = points;
        Redraw();
    }

    private void Redraw()
    {
        PlotCanvas.Children.Clear();
        double w = PlotCanvas.ActualWidth;
        double h = PlotCanvas.ActualHeight;
        if (w < 40 || h < 40) return;

        const double padLeft = 34;
        const double padTop = 8;
        const double padRight = 6;
        const double padBottom = 10;
        double plotW = w - padLeft - padRight;
        double plotH = h - padTop - padBottom;

        // Clean horizontal axis grid lines (0%, 25%, 50%, 75%, 100%)
        var gridBrush = new SolidColorBrush(Color.FromArgb(40, 148, 163, 184));
        var labelBrush = new SolidColorBrush(Color.FromRgb(120, 136, 160));
        for (int i = 0; i <= 4; i++)
        {
            int pct = i * 25;
            double y = padTop + plotH * (1.0 - pct / 100.0);

            PlotCanvas.Children.Add(new Line
            {
                X1 = padLeft,
                X2 = padLeft + plotW,
                Y1 = y,
                Y2 = y,
                Stroke = gridBrush,
                StrokeThickness = 1
            });

            var lbl = new TextBlock
            {
                Text = $"{pct}%",
                Foreground = labelBrush,
                FontSize = 10
            };
            Canvas.SetLeft(lbl, 0);
            Canvas.SetTop(lbl, y - 7);
            PlotCanvas.Children.Add(lbl);
        }

        if (_points.Count < 2) return;

        // NEON INDUSTRIAL chart palette: CPU Violet #9657F5, GPU 1 Crimson #E83E58, GPU 0 Electric Blue/Cyan #35CFFF
        DrawSmoothSeries(p => p.Cpu, Color.FromRgb(150, 87, 245), fillAlpha: 42, padLeft, padTop, plotW, plotH);
        DrawSmoothSeries(p => p.Gpu1, Color.FromRgb(232, 62, 88), fillAlpha: 46, padLeft, padTop, plotW, plotH);
        DrawSmoothSeries(p => p.Gpu0, Color.FromRgb(53, 207, 255), fillAlpha: 50, padLeft, padTop, plotW, plotH);
    }

    private void DrawSmoothSeries(Func<TelemetryPoint, double> selector, Color color, byte fillAlpha,
        double padLeft, double padTop, double plotW, double plotH)
    {
        int count = _points.Count;
        // Dynamically span full plot width once we have >= 2 samples, growing cleanly up to 60 slots
        int slots = Math.Max(count, 2);
        double stepX = plotW / (slots - 1);

        var pts = new List<Point>(count);
        for (int i = 0; i < count; i++)
        {
            double val = Math.Clamp(selector(_points[i]), 0.0, 100.0);
            double x = padLeft + i * stepX;
            double y = padTop + plotH * (1.0 - val / 100.0);
            pts.Add(new Point(x, y));
        }

        // Build smooth Catmull-Rom -> Cubic Bezier PathGeometry
        var strokeFig = new PathFigure { StartPoint = pts[0], IsClosed = false };
        var fillFig = new PathFigure { StartPoint = new Point(pts[0].X, padTop + plotH), IsClosed = true };
        fillFig.Segments.Add(new LineSegment(pts[0], false));

        for (int i = 0; i < pts.Count - 1; i++)
        {
            Point p0 = i > 0 ? pts[i - 1] : pts[i];
            Point p1 = pts[i];
            Point p2 = pts[i + 1];
            Point p3 = i + 2 < pts.Count ? pts[i + 2] : p2;

            Point cp1 = new(
                p1.X + (p2.X - p0.X) / 6.0,
                Math.Clamp(p1.Y + (p2.Y - p0.Y) / 6.0, padTop, padTop + plotH));
            Point cp2 = new(
                p2.X - (p3.X - p1.X) / 6.0,
                Math.Clamp(p2.Y - (p3.Y - p1.Y) / 6.0, padTop, padTop + plotH));

            strokeFig.Segments.Add(new BezierSegment(cp1, cp2, p2, true));
            fillFig.Segments.Add(new BezierSegment(cp1, cp2, p2, false));
        }

        fillFig.Segments.Add(new LineSegment(new Point(pts[^1].X, padTop + plotH), false));

        var fillGeo = new PathGeometry();
        fillGeo.Figures.Add(fillFig);
        PlotCanvas.Children.Add(new Path
        {
            Data = fillGeo,
            Fill = new LinearGradientBrush(
                Color.FromArgb(fillAlpha, color.R, color.G, color.B),
                Color.FromArgb(0, color.R, color.G, color.B),
                90)
        });

        var strokeGeo = new PathGeometry();
        strokeGeo.Figures.Add(strokeFig);
        PlotCanvas.Children.Add(new Path
        {
            Data = strokeGeo,
            Stroke = new SolidColorBrush(color),
            StrokeThickness = 2.0,
            StrokeLineJoin = PenLineJoin.Round,
            Effect = new DropShadowEffect
            {
                Color = color,
                ShadowDepth = 0,
                BlurRadius = 6,
                Opacity = 0.55
            }
        });
    }
}
