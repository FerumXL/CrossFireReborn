using CommunityToolkit.Mvvm.ComponentModel;

namespace CrossFireControlCenter.Models;

public enum NotificationSeverity
{
    Info,
    Success,
    Warning,
    Error
}

public partial class NotificationItem : ObservableObject
{
    public Guid Id { get; } = Guid.NewGuid();
    public string Title { get; init; } = string.Empty;
    public string Message { get; init; } = string.Empty;
    public NotificationSeverity Severity { get; init; } = NotificationSeverity.Info;
    public DateTime Timestamp { get; init; } = DateTime.Now;

    [ObservableProperty] private bool _isRead;

    public string TimeDisplay => Timestamp.ToString("HH:mm:ss");

    public string SeverityKey => Severity.ToString(); // "Info", "Success", "Warning", "Error"

    public string IconGlyph => Severity switch
    {
        NotificationSeverity.Success => "✓",
        NotificationSeverity.Warning => "⚠",
        NotificationSeverity.Error => "!",
        _ => "i"
    };

    public string AccentBrushHex => Severity switch
    {
        NotificationSeverity.Success => "#35C982",
        NotificationSeverity.Warning => "#E9AD45",
        NotificationSeverity.Error => "#E83E58",
        _ => "#2583F5"
    };
}
