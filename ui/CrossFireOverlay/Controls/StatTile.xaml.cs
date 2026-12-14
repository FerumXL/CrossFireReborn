using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace CrossFireControlCenter.Controls;

public partial class StatTile : UserControl
{
    public static readonly DependencyProperty LabelProperty = DependencyProperty.Register(nameof(Label), typeof(string), typeof(StatTile));
    public static readonly DependencyProperty ValueProperty = DependencyProperty.Register(nameof(Value), typeof(object), typeof(StatTile));
    public static readonly DependencyProperty AccentProperty = DependencyProperty.Register(nameof(Accent), typeof(Brush), typeof(StatTile),
        new PropertyMetadata(new SolidColorBrush(Color.FromRgb(0xF4, 0xF7, 0xFC))));
    public static readonly DependencyProperty ValueSizeProperty = DependencyProperty.Register(nameof(ValueSize), typeof(double), typeof(StatTile), new PropertyMetadata(21.0));
    public static readonly DependencyProperty HintProperty = DependencyProperty.Register(nameof(Hint), typeof(string), typeof(StatTile),
        new PropertyMetadata(null, (d, e) => ((StatTile)d).SetValue(HintVisibilityProperty, string.IsNullOrWhiteSpace(e.NewValue as string) ? Visibility.Collapsed : Visibility.Visible)));
    public static readonly DependencyProperty HintVisibilityProperty = DependencyProperty.Register(nameof(HintVisibility), typeof(Visibility), typeof(StatTile), new PropertyMetadata(Visibility.Collapsed));

    public string? Label { get => (string?)GetValue(LabelProperty); set => SetValue(LabelProperty, value); }
    public object? Value { get => GetValue(ValueProperty); set => SetValue(ValueProperty, value); }
    public Brush Accent { get => (Brush)GetValue(AccentProperty); set => SetValue(AccentProperty, value); }
    public double ValueSize { get => (double)GetValue(ValueSizeProperty); set => SetValue(ValueSizeProperty, value); }
    public string? Hint { get => (string?)GetValue(HintProperty); set => SetValue(HintProperty, value); }
    public Visibility HintVisibility => (Visibility)GetValue(HintVisibilityProperty);

    public StatTile() => InitializeComponent();
}
