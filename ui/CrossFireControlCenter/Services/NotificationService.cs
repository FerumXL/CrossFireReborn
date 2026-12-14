using System.Collections.ObjectModel;
using System.Windows.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CrossFireControlCenter.Models;

namespace CrossFireControlCenter.Services;

public partial class NotificationService : ObservableObject
{
    public ObservableCollection<NotificationItem> History { get; } = new();

    // Permanent top-right status card on Overview
    [ObservableProperty] private NotificationItem? _activeBanner;
    [ObservableProperty] private bool _isBannerVisible = true;
    [ObservableProperty] private bool _canDismissBanner;

    // Global floating Toast overlay (visible on ALL 7 tabs without shifting layout!)
    [ObservableProperty] private NotificationItem? _activeToast;
    [ObservableProperty] private bool _isToastVisible;
    [ObservableProperty] private int _queuedToastCount;
    public bool ToastsEnabled { get; set; } = true;

    [ObservableProperty] private int _unreadCount;
    [ObservableProperty] private bool _hasUnread;
    [ObservableProperty] private bool _isPopupOpen;

    private NotificationItem? _persistentStatus;
    private readonly Queue<NotificationItem> _toastQueue = new();
    private readonly DispatcherTimer _autoRevertTimer;
    private readonly DispatcherTimer _toastTimer;

    public event Action? BannerAnimated;

    public NotificationService()
    {
        _autoRevertTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(5.5) };
        _autoRevertTimer.Tick += (_, _) =>
        {
            _autoRevertTimer.Stop();
            RevertToPersistentStatus();
        };

        _toastTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(4.5) };
        _toastTimer.Tick += (_, _) =>
        {
            _toastTimer.Stop();
            AdvanceToastQueue();
        };
    }

    // Updates the permanent top-right System Status card
    public void SetPersistentStatus(NotificationSeverity severity, string title, string message)
    {
        var item = new NotificationItem
        {
            Severity = severity,
            Title = title,
            Message = message,
            Timestamp = DateTime.Now,
            IsRead = IsPopupOpen
        };

        _persistentStatus = item;
        AddToHistory(item);

        _autoRevertTimer.Stop();
        ActiveBanner = item;
        CanDismissBanner = false;
        IsBannerVisible = true;
        BannerAnimated?.Invoke();
    }

    // Pushes a dynamic event toast shown globally across ALL 7 tabs (queued cleanly, never gets stuck!)
    public void Push(NotificationSeverity severity, string title, string message, bool autoDismiss = true)
    {
        var item = new NotificationItem
        {
            Severity = severity,
            Title = title,
            Message = message,
            Timestamp = DateTime.Now,
            IsRead = IsPopupOpen
        };

        AddToHistory(item);

        // Update Overview banner transiently too
        ActiveBanner = item;
        CanDismissBanner = _persistentStatus is not null;
        IsBannerVisible = true;
        BannerAnimated?.Invoke();

        _autoRevertTimer.Stop();
        if (autoDismiss && _persistentStatus is not null)
        {
            _autoRevertTimer.Start();
        }

        // Enqueue or immediately show global floating Toast (if enabled in Settings)
        if (!ToastsEnabled) return;
        if (IsToastVisible && ActiveToast is not null)
        {
            if (_toastQueue.Count < 8)
            {
                _toastQueue.Enqueue(item);
                QueuedToastCount = _toastQueue.Count;
            }
        }
        else
        {
            ShowToastItem(item, autoDismiss);
        }
    }

    private void ShowToastItem(NotificationItem item, bool autoDismiss)
    {
        ActiveToast = item;
        IsToastVisible = true;
        QueuedToastCount = _toastQueue.Count;

        _toastTimer.Stop();
        if (autoDismiss)
        {
            _toastTimer.Start();
        }
    }

    public void DismissToast()
    {
        _toastTimer.Stop();
        AdvanceToastQueue();
    }

    private void AdvanceToastQueue()
    {
        if (_toastQueue.Count > 0)
        {
            var next = _toastQueue.Dequeue();
            ShowToastItem(next, autoDismiss: true);
        }
        else
        {
            IsToastVisible = false;
            ActiveToast = null;
            QueuedToastCount = 0;
        }
    }

    public void DismissBanner()
    {
        _autoRevertTimer.Stop();
        RevertToPersistentStatus();
        DismissToast();
    }

    private void RevertToPersistentStatus()
    {
        if (_persistentStatus is not null)
        {
            ActiveBanner = _persistentStatus;
            CanDismissBanner = false;
            IsBannerVisible = true;
            BannerAnimated?.Invoke();
        }
    }

    public void TogglePopup()
    {
        IsPopupOpen = !IsPopupOpen;
        if (IsPopupOpen)
        {
            MarkAllRead();
        }
    }

    public void MarkAllRead()
    {
        foreach (var item in History)
        {
            item.IsRead = true;
        }
        RecalculateUnread();
    }

    public void ClearAll()
    {
        History.Clear();
        _toastQueue.Clear();
        QueuedToastCount = 0;
        IsToastVisible = false;
        ActiveToast = null;
        RecalculateUnread();
    }

    private void AddToHistory(NotificationItem item)
    {
        History.Insert(0, item);
        while (History.Count > 50)
        {
            History.RemoveAt(History.Count - 1);
        }
        RecalculateUnread();
    }

    private void RecalculateUnread()
    {
        int count = History.Count(x => !x.IsRead);
        UnreadCount = count;
        HasUnread = count > 0;
    }
}
