using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace CrossFireControlCenter.Controls;

public partial class SectionTitle : UserControl
{
    public static readonly DependencyProperty TextProperty = DependencyProperty.Register(nameof(Text), typeof(string), typeof(SectionTitle));
    public static readonly DependencyProperty AccentProperty = DependencyProperty.Register(nameof(Accent), typeof(Brush), typeof(SectionTitle),
        new PropertyMetadata(new SolidColorBrush(Color.FromRgb(0x38, 0xBD, 0xF8))));
    public static readonly DependencyProperty HelpProperty = DependencyProperty.Register(nameof(Help), typeof(string), typeof(SectionTitle),
        new PropertyMetadata(null, (d, e) => ((SectionTitle)d).HelpBadge.Visibility = string.IsNullOrWhiteSpace(e.NewValue as string) ? Visibility.Collapsed : Visibility.Visible));

    public string? Text { get => (string?)GetValue(TextProperty); set => SetValue(TextProperty, value); }
    public Brush Accent { get => (Brush)GetValue(AccentProperty); set => SetValue(AccentProperty, value); }
    public string? Help { get => (string?)GetValue(HelpProperty); set => SetValue(HelpProperty, value); }

    public SectionTitle() => InitializeComponent();
}
