using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Data;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace CameraRoll;

public partial class MainWindow : Window
{
    private Library? _lib;
    private CancellationTokenSource? _listing;
    private readonly Dictionary<string, PhotoItem> _all = new();   // every file on the source, by index key
    private List<PhotoItem> _shown = [];                            // grid items (companions folded in)
    private List<PhotoItem> _view = [];                             // after filter + sort, in display order
    private PhotoItem? _focus, _anchor;
    private string _kind = "all";
    private int _cellTarget = 160;
    private double _cell = 160;
    private readonly DispatcherTimer _searchDebounce, _resizeDebounce, _deviceDebounce;
    private Settings _settings = Settings.Load();
    private bool _ready;

    private readonly string? _startFolder;

    public MainWindow(string? startFolder = null)
    {
        _startFolder = startFolder;
        InitializeComponent();
        _searchDebounce = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(180) };
        _searchDebounce.Tick += (_, _) => { _searchDebounce.Stop(); Rebuild(scrollTop: true); };
        _resizeDebounce = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(90) };
        _resizeDebounce.Tick += (_, _) => { _resizeDebounce.Stop(); Rebuild(); };
        _deviceDebounce = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(1500) };
        _deviceDebounce.Tick += (_, _) => { _deviceDebounce.Stop(); _ = DiscoverAsync(autoOpen: _lib == null); };

        SortBox.SelectedIndex = Math.Max(0, IndexOfTag(SortBox, _settings.Sort));
        GroupBox.SelectedIndex = Math.Max(0, IndexOfTag(GroupBox, _settings.Group));
        _cellTarget = _settings.Size is 100 or 160 or 240 or 360 ? _settings.Size : 160;
        foreach (var rb in FindSizeButtons()) rb.IsChecked = (string)rb.Tag == _cellTarget.ToString();
        if (!_settings.ShowDetails) SetDetailsVisible(false);
        if (_settings.Width > 0) { Width = _settings.Width; Height = _settings.Height; }
        if (_settings.Maximized) WindowState = WindowState.Maximized;

        SourceInitialized += (_, _) =>
        {
            DarkTitleBar();
            HwndSource.FromHwnd(new WindowInteropHelper(this).Handle)?.AddHook(WndProc);
        };
        Loaded += async (_, _) =>
        {
            _ready = true;
            Library.TrimFileCache();
            await DiscoverAsync(autoOpen: _startFolder == null);
            if (_startFolder != null) await OpenFolderPath(_startFolder);
        };
        Closing += (_, _) => SaveSettings();
        Closed += (_, _) => _lib?.Dispose();
        PreviewKeyDown += Window_PreviewKeyDown;
        UpdateStatus();
    }

    // =====================================================================
    // sources
    // =====================================================================

    private sealed record SourceChoice(string Label, Func<IPhotoSource>? Open, string? Folder = null)
    {
        public override string ToString() => Label;
    }

    private bool _suppressSourceChange;

    private async Task DiscoverAsync(bool autoOpen)
    {
        List<(string Name, Func<DeviceSource> Open)> devices;
        try { devices = await Task.Run(DeviceSource.Discover); }
        catch { devices = []; }

        var current = SourceBox.SelectedItem as SourceChoice;
        _suppressSourceChange = true;
        SourceBox.Items.Clear();
        foreach (var d in devices)
            SourceBox.Items.Add(new SourceChoice(d.Name, d.Open));
        foreach (var f in _settings.RecentFolders.Where(Directory.Exists))
            SourceBox.Items.Add(new SourceChoice("Folder: " + ShortPath(f), () => new FolderSource(f), f));
        if (SourceBox.Items.Count == 0) SourceBox.Items.Add(new SourceChoice("No device connected", null));

        // keep the current selection if it is still there
        var keep = current == null ? null : SourceBox.Items.Cast<SourceChoice>().FirstOrDefault(c => c.Label == current.Label);
        SourceBox.SelectedItem = keep ?? (autoOpen ? SourceBox.Items[0] : null);
        _suppressSourceChange = false;

        if (keep == null && autoOpen && SourceBox.SelectedItem is SourceChoice { Open: not null } first && devices.Count > 0)
            await OpenSourceAsync(first);
        else if (keep == null && current != null && _lib?.Source.IsDevice == true)
        {
            // the device we were showing has gone
            CloseSource();
            ShowEmpty("iPhone disconnected", "Plug it back in and unlock it to keep browsing.");
        }
        else if (_lib == null && devices.Count == 0)
            ShowEmpty("Connect your iPhone", "Plug it in with a cable, unlock it and tap Trust when it asks. It will appear here automatically. You can also open any folder of photos.");
    }

    private async void SourceBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_suppressSourceChange || !_ready) return;
        if (SourceBox.SelectedItem is SourceChoice { Open: not null } c) await OpenSourceAsync(c);
    }

    private async void Refresh_Click(object sender, RoutedEventArgs e)
    {
        if (SourceBox.SelectedItem is SourceChoice { Open: not null } c && _lib != null)
        {
            await DiscoverAsync(autoOpen: false);
            if (SourceBox.SelectedItem is SourceChoice { Open: not null } again) await OpenSourceAsync(again);
        }
        else await DiscoverAsync(autoOpen: true);
    }

    private async void OpenFolder_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new Microsoft.Win32.OpenFolderDialog { Title = "Choose a folder of photos" };
        if (dlg.ShowDialog(this) != true) return;
        await OpenFolderPath(dlg.FolderName);
    }

    private async Task OpenFolderPath(string path)
    {
        _settings.RecentFolders.Remove(path);
        _settings.RecentFolders.Insert(0, path);
        if (_settings.RecentFolders.Count > 6) _settings.RecentFolders.RemoveAt(6);
        SaveSettings();
        var choice = new SourceChoice("Folder: " + ShortPath(path), () => new FolderSource(path), path);
        _suppressSourceChange = true;
        var existing = SourceBox.Items.Cast<SourceChoice>().FirstOrDefault(c => c.Folder == path);
        if (existing != null) SourceBox.Items.Remove(existing);
        if (SourceBox.Items.Count == 1 && ((SourceChoice)SourceBox.Items[0]).Open == null) SourceBox.Items.Clear();
        SourceBox.Items.Add(choice);
        SourceBox.SelectedItem = choice;
        _suppressSourceChange = false;
        await OpenSourceAsync(choice);
    }

    private void CloseSource()
    {
        _listing?.Cancel();
        CloseViewer();
        _lib?.Dispose();
        _lib = null;
        _all.Clear();
        _shown = [];
        _focus = _anchor = null;
        Rebuild(scrollTop: true);
        ShowDetails(null);
    }

    private async Task OpenSourceAsync(SourceChoice choice)
    {
        CloseSource();
        ShowEmpty("Opening…", "");
        SetProgress("Connecting…", 0, 0);

        IPhotoSource source;
        try { source = await Task.Run(choice.Open!); }
        catch (Exception ex)
        {
            ShowEmpty("Couldn't open " + choice.Label,
                "Make sure the iPhone is unlocked and you tapped Trust. (" + ex.Message + ")");
            SetProgress(null, 0, 0);
            return;
        }

        var lib = new Library(source, Dispatcher);
        _lib = lib;
        lib.ProgressChanged += () => { if (_lib == lib) UpdateProgress(); };

        // 1) instant: what we saw last time
        foreach (var f in lib.CachedFiles()) Add(f, lib);
        _hadCache = _all.Count > 0;
        Arrange();
        Rebuild(scrollTop: true);
        SetProgress(source.IsDevice ? (_hadCache ? "Checking for changes…" : "Listing… (the iPhone is slow to list the first time)") : "Listing…", 0, 0);

        // 2) live listing, streamed in batches
        var cts = new CancellationTokenSource();
        _listing = cts;
        _isListing = true;
        var seen = new List<SourceFile>();
        var batch = new List<SourceFile>();
        var sw = Stopwatch.StartNew();
        try
        {
            await Task.Run(() =>
            {
                foreach (var f in source.Enumerate(cts.Token))
                {
                    lock (batch) { batch.Add(f); }
                    seen.Add(f);
                    if (sw.ElapsedMilliseconds > 600)
                    {
                        sw.Restart();
                        Dispatcher.Invoke(() => FlushBatch(batch, lib, seen.Count));
                    }
                }
            }, cts.Token);
        }
        catch (OperationCanceledException) { return; }
        catch (Exception ex)
        {
            if (_lib != lib) return;
            _isListing = false;
            SetProgress(null, 0, 0);
            if (_all.Count == 0) ShowEmpty("Couldn't read the photos", ex.Message);
            return;
        }
        if (_lib != lib || cts.IsCancellationRequested) return;
        FlushBatch(batch, lib, seen.Count);
        _isListing = false;

        // 3) drop anything that has since been deleted from the phone
        var present = seen.Select(Library.Key).ToHashSet();
        foreach (var k in _all.Keys.Where(k => !present.Contains(k)).ToList()) _all.Remove(k);
        lib.Prune(seen);
        lib.Track(_all.Values);
        Arrange();
        Rebuild();

        if (_all.Count == 0)
            ShowEmpty("No photos found", source.IsDevice
                ? "The iPhone is connected but isn't sharing its photos. Unlock it, tap Trust if asked, then press Refresh."
                : "This folder has no photos or videos in it.");

        // 4) read everything else in the background, newest first
        lib.SetBackgroundWork(_shown);
        UpdateProgress();
    }

    private bool _hadCache, _isListing;

    private void FlushBatch(List<SourceFile> batch, Library lib, int found)
    {
        if (_lib != lib) return;
        List<SourceFile> take;
        lock (batch) { take = [.. batch]; batch.Clear(); }
        foreach (var f in take) Add(f, lib);
        Arrange();
        Rebuild();
        SetProgress(_hadCache ? $"Checking for changes… {found:N0} files" : $"Listing… {found:N0} files", 0, 0);
    }

    private void Add(SourceFile f, Library lib)
    {
        var key = Library.Key(f);
        if (_all.ContainsKey(key)) return;
        var item = new PhotoItem(f);
        var meta = lib.CachedMeta(f);
        if (meta != null) item.Meta = meta;
        item.PropertyChanged += Item_PropertyChanged;
        _all[key] = item;
    }

    private void Arrange() => _shown = Library.Arrange(_all.Values);

    private void Item_PropertyChanged(object? sender, System.ComponentModel.PropertyChangedEventArgs e)
    {
        if (e.PropertyName != nameof(PhotoItem.Meta) || sender is not PhotoItem item) return;
        if (!Dispatcher.CheckAccess()) { Dispatcher.BeginInvoke(() => Item_PropertyChanged(sender, e)); return; }
        if (item == _focus) ShowDetails(item);
    }

    private void UpdateProgress()
    {
        if (_lib == null) { SetProgress(null, 0, 0); return; }
        if (_isListing) return; // the listing message wins until the file list is complete
        if (_lib.ToIndex == 0 || _lib.Indexed >= _lib.ToIndex)
        {
            SetProgress(null, 0, 0);
            // dates may have shifted as EXIF arrived: settle the order once at the end
            if (_lib.ToIndex > 0 && !_settledAfterIndex) { _settledAfterIndex = true; Rebuild(); }
            return;
        }
        _settledAfterIndex = false;
        SetProgress($"Reading {_lib.Indexed:N0} / {_lib.ToIndex:N0}", _lib.Indexed, _lib.ToIndex);
        // re-sort occasionally while reading, so EXIF dates take effect without the grid jumping constantly
        if (Environment.TickCount64 - _lastResort > 15000) { _lastResort = Environment.TickCount64; Rebuild(); }
    }
    private bool _settledAfterIndex;
    private long _lastResort = Environment.TickCount64;

    private void SetProgress(string? text, int done, int total)
    {
        ProgressPanel.Visibility = text == null ? Visibility.Collapsed : Visibility.Visible;
        ProgressText.Text = text ?? "";
        ProgressFill.Width = total > 0 ? 120.0 * done / total : 0;
    }

    private void ShowEmpty(string title, string body)
    {
        EmptyTitle.Text = title;
        EmptyBody.Text = body;
        EmptyState.Visibility = Visibility.Visible;
    }

    // device plug / unplug
    private IntPtr WndProc(IntPtr hwnd, int msg, IntPtr wParam, IntPtr lParam, ref bool handled)
    {
        const int WM_DEVICECHANGE = 0x0219;
        if (msg == WM_DEVICECHANGE) { _deviceDebounce.Stop(); _deviceDebounce.Start(); }
        return IntPtr.Zero;
    }

    // =====================================================================
    // filter / sort / group -> rows
    // =====================================================================

    private void Filter_Checked(object sender, RoutedEventArgs e)
    {
        _kind = (string)((FrameworkElement)sender).Tag;
        if (_ready) Rebuild(scrollTop: true);
    }

    private void SearchBox_TextChanged(object sender, TextChangedEventArgs e) { _searchDebounce.Stop(); _searchDebounce.Start(); }

    private void View_Changed(object sender, SelectionChangedEventArgs e) { if (_ready) Rebuild(scrollTop: true); }

    private void Size_Checked(object sender, RoutedEventArgs e)
    {
        _cellTarget = int.Parse((string)((FrameworkElement)sender).Tag);
        if (_ready) Rebuild();
    }

    private void Rows_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        if (e.WidthChanged) { _resizeDebounce.Stop(); _resizeDebounce.Start(); }
    }

    private bool Matches(PhotoItem i) => _kind switch
    {
        "photo" => !i.IsVideo,
        "video" => i.IsVideo,
        "live" => i.IsLive,
        "selfie" => i.IsSelfie,
        "screenshot" => i.IsScreenshot,
        "panorama" => i.IsPanorama,
        "edited" => i.IsEdited,
        "location" => i.HasLocation,
        _ => true
    };

    private void Rebuild(bool scrollTop = false)
    {
        var tokens = (SearchBox.Text ?? "").ToLowerInvariant().Split(' ', StringSplitOptions.RemoveEmptyEntries);
        var sort = TagOf(SortBox) ?? "new";
        var group = TagOf(GroupBox) ?? "month";

        IEnumerable<PhotoItem> q = _shown.Where(i => Matches(i) && tokens.All(t => i.SearchText.Contains(t)));
        q = sort switch
        {
            "old" => q.OrderBy(i => i.Taken).ThenBy(i => i.Name),
            "name" => q.OrderBy(i => i.Name, StringComparer.OrdinalIgnoreCase),
            "size" => q.OrderByDescending(i => i.File.Size),
            "type" => q.OrderBy(i => i.Ext).ThenByDescending(i => i.Taken),
            _ => q.OrderByDescending(i => i.Taken).ThenByDescending(i => i.Name)
        };
        if (group == "folder" && sort is "new" or "old")
            q = q.OrderBy(i => Path.GetDirectoryName(i.File.Path), StringComparer.OrdinalIgnoreCase)
                 .ThenBy(i => sort == "old" ? i.Taken.Ticks : -i.Taken.Ticks);
        _view = q.ToList();

        // columns that exactly fill the width
        double avail = Math.Max(200, Rows.ActualWidth - 18 - 8 - 12);
        const double gap = 4;
        int cols = Math.Max(1, (int)((avail + gap) / (_cellTarget + gap)));
        _cell = Math.Floor((avail - gap * (cols - 1)) / cols) - 0.5;
        var dpi = VisualTreeHelper.GetDpi(this).DpiScaleX;
        _lib?.SetDisplayEdge((int)(Math.Ceiling(_cell * dpi / 40) * 40), _view);

        bool grouped = group != "none" && (sort is "new" or "old");
        var rows = new List<GridRow>();
        if (!grouped)
        {
            AddRows(rows, _view, cols);
        }
        else
        {
            foreach (var g in Chunk(_view, i => GroupKey(i, group)))
            {
                var first = g[0];
                long bytes = g.Sum(x => x.File.Size);
                int videos = g.Count(x => x.IsVideo);
                int photos = g.Count - videos;
                var sub = string.Join(" · ", new[] { Plural(photos, "photo"), Plural(videos, "video") }.Where(x => x != null));
                rows.Add(new HeaderRow(GroupTitle(first, group), sub));
                AddRows(rows, g, cols);
            }
        }

        double offset = scrollTop ? 0 : Scroller?.VerticalOffset ?? 0;
        Rows.ItemsSource = rows;
        if (Scroller != null)
        {
            if (scrollTop) Scroller.ScrollToTop();
            else Dispatcher.BeginInvoke(DispatcherPriority.Loaded, () => Scroller.ScrollToVerticalOffset(offset));
        }

        if (_all.Count > 0) EmptyState.Visibility = Visibility.Collapsed;
        else if (_lib == null) EmptyState.Visibility = Visibility.Visible;
        UpdateStatus();
    }

    private void AddRows(List<GridRow> rows, List<PhotoItem> items, int cols)
    {
        for (int i = 0; i < items.Count; i += cols)
            rows.Add(new PhotoRow(items.GetRange(i, Math.Min(cols, items.Count - i)), _cell));
    }

    private static IEnumerable<List<PhotoItem>> Chunk(List<PhotoItem> items, Func<PhotoItem, string> key)
    {
        List<PhotoItem>? cur = null;
        string? curKey = null;
        foreach (var i in items)
        {
            var k = key(i);
            if (cur == null || k != curKey) { if (cur != null) yield return cur; cur = []; curKey = k; }
            cur.Add(i);
        }
        if (cur != null) yield return cur;
    }

    private static string GroupKey(PhotoItem i, string group) => group switch
    {
        "day" => i.Taken.ToString("yyyyMMdd"),
        "year" => i.Taken.ToString("yyyy"),
        "folder" => Path.GetDirectoryName(i.File.Path) ?? "",
        _ => i.Taken.ToString("yyyyMM")
    };

    private static string GroupTitle(PhotoItem i, string group)
    {
        if (group == "folder") return i.Folder.Length > 0 ? i.Folder : "(root)";
        if (i.Taken == DateTime.MinValue) return "Unknown date";
        return group switch
        {
            "day" => i.Taken.ToString("dddd d MMMM yyyy"),
            "year" => i.Taken.ToString("yyyy"),
            _ => i.Taken.ToString("MMMM yyyy")
        };
    }

    private ScrollViewer? Scroller =>
        Rows.Template?.FindName("Scroller", Rows) as ScrollViewer;

    private void UpdateStatus()
    {
        var sel = _shown.Where(i => i.IsSelected).ToList();
        var parts = new List<string>();
        if (_lib != null)
        {
            parts.Add($"{_shown.Count:N0} items");
            if (_view.Count != _shown.Count) parts.Add($"{_view.Count:N0} shown");
            parts.Add(Format.Bytes(_shown.Sum(i => i.File.Size + (i.LiveVideo?.File.Size ?? 0))));
        }
        if (sel.Count > 0) parts.Add($"{sel.Count:N0} selected ({Format.Bytes(sel.Sum(i => i.File.Size + (i.LiveVideo?.File.Size ?? 0)))})");
        StatusText.Text = string.Join("   ·   ", parts);
        ExportButton.IsEnabled = _lib != null && _view.Count > 0;
        ExportButton.Content = sel.Count > 0 ? $"Export {sel.Count:N0}…" : "Export…";
    }

    // =====================================================================
    // selection
    // =====================================================================

    private void Cell_MouseDown(object sender, MouseButtonEventArgs e)
    {
        if (((FrameworkElement)sender).DataContext is not PhotoItem item) return;
        e.Handled = true;
        if (e.ClickCount == 2) { OpenViewer(item); return; }

        var mods = Keyboard.Modifiers;
        if (mods.HasFlag(ModifierKeys.Shift) && _anchor != null)
        {
            int a = _view.IndexOf(_anchor), b = _view.IndexOf(item);
            if (a >= 0 && b >= 0)
            {
                if (!mods.HasFlag(ModifierKeys.Control)) foreach (var i in _shown) i.IsSelected = false;
                for (int k = Math.Min(a, b); k <= Math.Max(a, b); k++) _view[k].IsSelected = true;
            }
        }
        else if (mods.HasFlag(ModifierKeys.Control))
        {
            item.IsSelected = !item.IsSelected;
            _anchor = item;
        }
        else
        {
            foreach (var i in _shown) if (i != item) i.IsSelected = false;
            item.IsSelected = true;
            _anchor = item;
        }
        _focus = item;
        ShowDetails(item);
        UpdateStatus();
    }

    private void Rows_BackgroundClick(object sender, MouseButtonEventArgs e)
    {
        // a click on empty space (not a cell) clears the selection
        if (e.OriginalSource is FrameworkElement fe && fe.DataContext is PhotoItem) return;
        if (e.OriginalSource is System.Windows.Controls.Primitives.Thumb or System.Windows.Controls.Primitives.RepeatButton) return;
        if (Keyboard.Modifiers != ModifierKeys.None) return;
        if (e.OriginalSource is DependencyObject d && FindParent<System.Windows.Controls.Primitives.ScrollBar>(d) != null) return;
        ClearSelection();
    }

    private void ClearSelection()
    {
        foreach (var i in _shown) i.IsSelected = false;
        _focus = _anchor = null;
        ShowDetails(null);
        UpdateStatus();
    }

    private void SelectAll_Click(object sender, RoutedEventArgs e) => SelectAllVisible();

    private void SelectAllVisible()
    {
        foreach (var i in _view) i.IsSelected = true;
        UpdateStatus();
    }

    // =====================================================================
    // details panel
    // =====================================================================

    private sealed record Row(string Label, string Value);

    private void ShowDetails(PhotoItem? item)
    {
        DetailsEmpty.Visibility = item == null ? Visibility.Visible : Visibility.Collapsed;
        DetailsPanel.Visibility = item == null ? Visibility.Collapsed : Visibility.Visible;
        if (item == null) return;

        DetailsImage.SetBinding(Image.SourceProperty, new Binding(nameof(PhotoItem.Thumb)) { Source = item });
        DetailsName.Text = item.Name;
        DetailsSub.Text = item.DetailsLine;
        DetailsTags.ItemsSource = item.Tags.ToList();

        var m = item.Meta;
        var rows = new List<Row>();
        if (item.Taken != DateTime.MinValue) rows.Add(new("TAKEN", item.Taken.ToString("dddd d MMMM yyyy, HH:mm:ss")));
        var camera = string.Join(" ", new[] { m?.Make, m?.Model }.Where(s => !string.IsNullOrEmpty(s)).Distinct());
        if (m?.Model?.StartsWith(m.Make ?? "\0", StringComparison.OrdinalIgnoreCase) == true) camera = m.Model;
        if (camera.Length > 0) rows.Add(new("CAMERA", camera));
        if (!string.IsNullOrEmpty(m?.Lens)) rows.Add(new("LENS", m!.Lens!));
        var exp = new List<string>();
        if (m?.FNumber != null) exp.Add($"ƒ/{m.FNumber:0.0#}");
        if (m?.Exposure != null) exp.Add(m.Exposure);
        if (m?.Iso != null) exp.Add($"ISO {m.Iso}");
        if (m?.FocalLength != null) exp.Add($"{m.FocalLength:0.##} mm");
        if (exp.Count > 0) rows.Add(new("EXPOSURE", string.Join("  ·  ", exp)));
        if (m is { Width: > 0, Height: > 0 })
            rows.Add(new("DIMENSIONS", $"{m.Width} × {m.Height}" + (item.IsVideo ? "" : $"  ({m.Width * (double)m.Height / 1e6:0.#} MP)")));
        if (item.DurationText != null) rows.Add(new("DURATION", item.DurationText));
        rows.Add(new("SIZE", Format.Bytes(item.File.Size) + (item.LiveVideo != null ? $"  + {Format.Bytes(item.LiveVideo.File.Size)} Live video" : "")));
        if (m?.Latitude != null)
            rows.Add(new("LOCATION", $"{m.Latitude:0.00000}, {m.Longitude:0.00000}" + (m.Altitude != null ? $"  ·  {m.Altitude:0} m" : "")));
        if (!string.IsNullOrEmpty(m?.Caption)) rows.Add(new("CAPTION", m!.Caption!));
        if (!string.IsNullOrEmpty(m?.Keywords)) rows.Add(new("KEYWORDS", m!.Keywords!));
        if (!string.IsNullOrEmpty(m?.Software)) rows.Add(new("SOFTWARE", m!.Software!));
        if (item.LiveVideo != null) rows.Add(new("LIVE PHOTO VIDEO", item.LiveVideo.Name));
        if (item.Aae != null) rows.Add(new("EDIT SIDECAR", item.Aae.Name + " (the iPhone's record of your edits)"));
        if (item.HasEditedVersion) rows.Add(new("EDITED VERSION", "IMG_E" + item.Number + " is the edited copy"));
        if (m?.BurstId != null) rows.Add(new("BURST", m.BurstId));
        rows.Add(new("ON DEVICE", item.File.Path));
        if (m?.Complete != true) rows.Add(new("", "Reading full metadata…"));
        DetailsRows.ItemsSource = rows;
        MapButton.Visibility = m?.Latitude != null ? Visibility.Visible : Visibility.Collapsed;
    }

    private void DetailsPreview_Click(object sender, MouseButtonEventArgs e) { if (_focus != null) OpenViewer(_focus); }

    private void Map_Click(object sender, RoutedEventArgs e)
    {
        var m = (_viewerItem ?? _focus)?.Meta;
        if (m?.Latitude == null) return;
        var lat = m.Latitude.Value.ToString(CultureInfo.InvariantCulture);
        var lon = m.Longitude!.Value.ToString(CultureInfo.InvariantCulture);
        Process.Start(new ProcessStartInfo($"https://www.openstreetmap.org/?mlat={lat}&mlon={lon}#map=16/{lat}/{lon}") { UseShellExecute = true });
    }

    private async void OpenExternal_Click(object sender, RoutedEventArgs e)
    {
        var item = _viewerItem ?? _focus;
        if (item == null || _lib == null) return;
        var lib = _lib;
        try
        {
            var path = await Task.Run(() => lib.LocalFile(item));
            Process.Start(new ProcessStartInfo(path) { UseShellExecute = true });
        }
        catch (Exception ex) { MessageBox.Show(this, ex.Message, "Couldn't open", MessageBoxButton.OK, MessageBoxImage.Warning); }
    }

    private void ToggleDetails_Click(object sender, RoutedEventArgs e) => SetDetailsVisible(DetailsColumn.Width.Value == 0);

    private void SetDetailsVisible(bool show)
    {
        DetailsColumn.Width = new GridLength(show ? 320 : 0);
        ToggleDetails.Content = show ? "Hide details" : "Show details";
        _settings.ShowDetails = show;
    }

    // =====================================================================
    // viewer
    // =====================================================================

    private PhotoItem? _viewerItem;
    private int _viewerToken;
    private bool _viewerLoaded;

    private void OpenViewer(PhotoItem item)
    {
        Viewer.Visibility = Visibility.Visible;
        Viewer.Focus();
        _ = ShowInViewer(item);
    }

    private async Task ShowInViewer(PhotoItem item)
    {
        if (_lib == null) return;
        var lib = _lib;
        int token = ++_viewerToken;
        _viewerItem = item;
        _focus = item;
        ShowDetails(item);

        StopVideo();
        ViewerTitle.Text = item.Name;
        ViewerSub.Text = item.DetailsLine;
        LiveButton.Visibility = item.IsLive ? Visibility.Visible : Visibility.Collapsed;
        ViewerImage.Source = item.Thumb; // instant low-res while the full file loads
        ViewerStatus.Text = "";
        ViewerTags.ItemsSource = null;
        _viewerLoaded = false;
        var slow = Task.Delay(350).ContinueWith(_ => Dispatcher.BeginInvoke(() =>
        {
            if (token == _viewerToken && !_viewerLoaded && ViewerStatus.Text == "") ViewerStatus.Text = lib.Source.IsDevice ? "Fetching from iPhone…" : "Loading…";
        }));

        try
        {
            var path = await Task.Run(() => lib.LocalFile(item));
            if (token != _viewerToken) return;
            _viewerLoaded = true;
            ViewerStatus.Text = "";

            if (item.IsVideo)
            {
                var tags = await Task.Run(() => ReadTags(path, out var meta, out _));
                if (token != _viewerToken) return;
                ShowTags(tags);
                if (MetaFrom(path) is { } vm && item.Meta?.DurationSeconds == null) lib.Refresh(item, vm);
                ViewerStatus.Text = "";
                ViewerImage.Source = null;
                PlayVideo(path, loop: false);
            }
            else
            {
                var screen = Math.Max(SystemParameters.PrimaryScreenWidth, SystemParameters.PrimaryScreenHeight) * VisualTreeHelper.GetDpi(this).DpiScaleX;
                var (img, tags) = await Task.Run(() =>
                {
                    var t = ReadTags(path, out _, out var orientation);
                    using var fs = File.OpenRead(path);
                    return (Imaging.Decode(fs, 0, orientation, item.Ext, (int)(screen * 1.25)), t);
                });
                if (token != _viewerToken) return;
                ViewerImage.Source = img;
                ViewerStatus.Text = "";
                ShowTags(tags);
            }
            Prefetch(lib, item);
        }
        catch (Exception ex)
        {
            if (token != _viewerToken) return;
            ViewerStatus.Text = "Couldn't open this file.\n" + ex.Message;
        }
    }

    /// <summary>On a phone, quietly fetch the neighbours so arrowing through is instant.</summary>
    private void Prefetch(Library lib, PhotoItem item)
    {
        if (!lib.Source.IsDevice) return;
        int i = _view.IndexOf(item);
        var next = new[] { i + 1, i - 1 }.Where(k => k >= 0 && k < _view.Count).Select(k => _view[k]).Where(x => !x.IsVideo).ToList();
        _ = Task.Run(() => { foreach (var n in next) try { lib.LocalFile(n); } catch { } });
    }

    private static PhotoMeta? MetaFrom(string path)
    {
        try { using var fs = File.OpenRead(path); return MetaReader.Read(fs).Meta; } catch { return null; }
    }

    private static List<TagRow> ReadTags(string path, out PhotoMeta? meta, out int orientation)
    {
        meta = null; orientation = 1;
        try
        {
            using var fs = File.OpenRead(path);
            var r = MetaReader.Read(fs);
            meta = r.Meta; orientation = r.Orientation;
            return MetaReader.AllTags(r.Directories).Select(t => new TagRow(t.Group, t.Name, t.Value)).ToList();
        }
        catch { return []; }
    }

    public sealed record TagRow(string Group, string Name, string Value);

    private void ShowTags(List<TagRow> tags) => ViewerTags.ItemsSource = tags;

    private void PlayVideo(string path, bool loop)
    {
        _loopVideo = loop;
        ViewerVideo.Source = new Uri(path);
        ViewerVideo.Visibility = Visibility.Visible;
        ViewerVideo.Play();
    }

    private bool _loopVideo, _paused;

    private void StopVideo()
    {
        ViewerVideo.Stop();
        ViewerVideo.Source = null;
        ViewerVideo.Visibility = Visibility.Collapsed;
        _paused = false;
    }

    private void ViewerVideo_Ended(object sender, RoutedEventArgs e)
    {
        if (_viewerItem?.IsVideo == true) { ViewerVideo.Position = TimeSpan.Zero; ViewerVideo.Pause(); _paused = true; }
        else StopVideo(); // end of a Live Photo: back to the still
    }

    private void ViewerVideo_Failed(object? sender, ExceptionRoutedEventArgs e)
    {
        StopVideo();
        ViewerStatus.Text = "Windows couldn't play this video. HEVC videos need the \"HEVC Video Extensions\" from the Microsoft Store.\n\nUse “Open in Photos” to try another player.";
    }

    private void ViewerVideo_Click(object sender, MouseButtonEventArgs e) => TogglePause();

    private void TogglePause()
    {
        if (ViewerVideo.Visibility != Visibility.Visible) return;
        if (_paused) ViewerVideo.Play(); else ViewerVideo.Pause();
        _paused = !_paused;
    }

    private async void PlayLive_Click(object sender, RoutedEventArgs e) => await PlayLive();

    private async Task PlayLive()
    {
        var item = _viewerItem;
        if (item?.LiveVideo == null || _lib == null) return;
        var lib = _lib;
        try
        {
            var path = await Task.Run(() => lib.LocalFile(item.LiveVideo));
            if (_viewerItem != item) return;
            PlayVideo(path, loop: false);
        }
        catch (Exception ex) { ViewerStatus.Text = ex.Message; }
    }

    private void Step(int delta)
    {
        if (_viewerItem == null || _view.Count == 0) return;
        int i = _view.IndexOf(_viewerItem);
        int n = Math.Clamp(i + delta, 0, _view.Count - 1);
        if (n == i) return;
        foreach (var x in _shown) x.IsSelected = false;
        _view[n].IsSelected = true;
        _anchor = _view[n];
        _ = ShowInViewer(_view[n]);
        UpdateStatus();
    }

    private void ViewerPrev_Click(object sender, RoutedEventArgs e) => Step(-1);
    private void ViewerNext_Click(object sender, RoutedEventArgs e) => Step(+1);
    private void ViewerClose_Click(object sender, RoutedEventArgs e) => CloseViewer();

    private void ViewerInfo_Click(object sender, RoutedEventArgs e) =>
        ViewerInfoColumn.Width = new GridLength(ViewerInfoColumn.Width.Value == 0 ? 380 : 0);

    private void CloseViewer()
    {
        _viewerToken++;
        StopVideo();
        Viewer.Visibility = Visibility.Collapsed;
        ViewerImage.Source = null;
        _viewerItem = null;
        if (_focus != null) ScrollIntoView(_focus);
    }

    private void ScrollIntoView(PhotoItem item)
    {
        if (Rows.ItemsSource is not List<GridRow> rows) return;
        int r = rows.FindIndex(x => x is PhotoRow pr && pr.Items.Contains(item));
        if (r < 0 || Scroller == null) return;
        // rows are uniform except headers; walk to estimate the offset
        double y = 0;
        for (int k = 0; k < r; k++) y += rows[k] is PhotoRow ? _cell + 4 : 52;
        if (y < Scroller.VerticalOffset || y + _cell > Scroller.VerticalOffset + Scroller.ViewportHeight)
            Scroller.ScrollToVerticalOffset(Math.Max(0, y - Scroller.ViewportHeight / 3));
    }

    // =====================================================================
    // keyboard
    // =====================================================================

    private void Window_PreviewKeyDown(object sender, KeyEventArgs e)
    {
        bool viewer = Viewer.Visibility == Visibility.Visible;
        if (viewer)
        {
            switch (e.Key)
            {
                case Key.Escape: CloseViewer(); e.Handled = true; break;
                case Key.Left: Step(-1); e.Handled = true; break;
                case Key.Right: Step(+1); e.Handled = true; break;
                case Key.I: ViewerInfo_Click(this, e); e.Handled = true; break;
                case Key.Space:
                    if (_viewerItem?.IsLive == true && ViewerVideo.Visibility != Visibility.Visible) _ = PlayLive();
                    else TogglePause();
                    e.Handled = true; break;
            }
            return;
        }
        if (SearchBox.IsKeyboardFocused)
        {
            if (e.Key == Key.Escape) { SearchBox.Text = ""; Keyboard.ClearFocus(); e.Handled = true; }
            return;
        }
        if (e.Key == Key.A && Keyboard.Modifiers == ModifierKeys.Control) { SelectAllVisible(); e.Handled = true; }
        else if (e.Key == Key.F && Keyboard.Modifiers == ModifierKeys.Control) { SearchBox.Focus(); SearchBox.SelectAll(); e.Handled = true; }
        else if (e.Key == Key.Escape) { ClearSelection(); e.Handled = true; }
        else if (e.Key is Key.Enter or Key.Space && _focus != null) { OpenViewer(_focus); e.Handled = true; }
        else if (e.Key is Key.Left or Key.Right or Key.Up or Key.Down && _view.Count > 0) { MoveFocus(e.Key); e.Handled = true; }
    }

    private void MoveFocus(Key key)
    {
        int cols = Rows.ItemsSource is List<GridRow> rows ? rows.OfType<PhotoRow>().Select(r => r.Items.Count).DefaultIfEmpty(1).Max() : 1;
        int i = _focus == null ? -1 : _view.IndexOf(_focus);
        int n = key switch
        {
            Key.Left => i - 1,
            Key.Right => i + 1,
            Key.Up => i - cols,
            _ => i < 0 ? 0 : i + cols
        };
        n = Math.Clamp(n, 0, _view.Count - 1);
        var item = _view[n];
        if (!Keyboard.Modifiers.HasFlag(ModifierKeys.Shift)) foreach (var x in _shown) x.IsSelected = false;
        item.IsSelected = true;
        _focus = _anchor = item;
        ShowDetails(item);
        ScrollIntoView(item);
        UpdateStatus();
    }

    // =====================================================================
    // export
    // =====================================================================

    private void Export_Click(object sender, RoutedEventArgs e)
    {
        if (_lib == null) return;
        var sel = _view.Where(i => i.IsSelected).ToList();
        var items = sel.Count > 0 ? sel : _view;
        var w = new ExportWindow(_lib, items, _settings) { Owner = this };
        w.ShowDialog();
        SaveSettings();
    }

    // =====================================================================
    // plumbing
    // =====================================================================

    private static string? TagOf(ComboBox box) => (box.SelectedItem as ComboBoxItem)?.Tag as string;

    private static int IndexOfTag(ComboBox box, string? tag)
    {
        for (int i = 0; i < box.Items.Count; i++)
            if ((box.Items[i] as ComboBoxItem)?.Tag as string == tag) return i;
        return -1;
    }

    private IEnumerable<RadioButton> FindSizeButtons() =>
        FindChildren<RadioButton>(this).Where(r => r.GroupName == "size");

    private static IEnumerable<T> FindChildren<T>(DependencyObject root) where T : DependencyObject
    {
        foreach (var child in LogicalTreeHelper.GetChildren(root).OfType<DependencyObject>())
        {
            if (child is T t) yield return t;
            foreach (var c in FindChildren<T>(child)) yield return c;
        }
    }

    private static T? FindParent<T>(DependencyObject d) where T : DependencyObject
    {
        while (d != null)
        {
            if (d is T t) return t;
            d = d is Visual or System.Windows.Media.Media3D.Visual3D ? VisualTreeHelper.GetParent(d) : LogicalTreeHelper.GetParent(d);
        }
        return null;
    }

    private static string? Plural(int n, string word) => n == 0 ? null : $"{n:N0} {word}{(n == 1 ? "" : "s")}";

    private static string ShortPath(string p)
    {
        var parts = p.TrimEnd('\\').Split('\\');
        return parts.Length <= 3 ? p : $"{parts[0]}\\…\\{parts[^2]}\\{parts[^1]}";
    }

    private void SaveSettings()
    {
        _settings.Sort = TagOf(SortBox) ?? "new";
        _settings.Group = TagOf(GroupBox) ?? "month";
        _settings.Size = _cellTarget;
        _settings.Maximized = WindowState == WindowState.Maximized;
        if (WindowState == WindowState.Normal) { _settings.Width = Width; _settings.Height = Height; }
        _settings.Save();
    }

    private void DarkTitleBar()
    {
        var hwnd = new WindowInteropHelper(this).Handle;
        int on = 1;
        DwmSetWindowAttribute(hwnd, 20, ref on, sizeof(int));          // immersive dark mode
        int caption = 0x00241A16;                                       // COLORREF of #161A24 (BGR)
        DwmSetWindowAttribute(hwnd, 35, ref caption, sizeof(int));
    }

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attr, ref int value, int size);
}

public sealed class NullToCollapsed : IValueConverter
{
    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        value == null ? Visibility.Collapsed : Visibility.Visible;
    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture) => throw new NotSupportedException();
}

public sealed class Settings
{
    private static string PathOf => System.IO.Path.Combine(Library.AppDir, "settings.json");
    public string Sort { get; set; } = "new";
    public string Group { get; set; } = "month";
    public int Size { get; set; } = 160;
    public bool ShowDetails { get; set; } = true;
    public double Width { get; set; }
    public double Height { get; set; }
    public bool Maximized { get; set; }
    public List<string> RecentFolders { get; set; } = [];
    public string? ExportFolder { get; set; }
    public ExportNaming ExportNaming { get; set; } = ExportNaming.DatePrefix;
    public ExportLayout ExportLayout { get; set; } = ExportLayout.ByMonth;
    public bool ExportCompanions { get; set; } = true;

    public static Settings Load()
    {
        try { return JsonSerializer.Deserialize<Settings>(File.ReadAllText(PathOf)) ?? new(); }
        catch { return new(); }
    }

    public void Save()
    {
        try
        {
            Directory.CreateDirectory(Library.AppDir);
            File.WriteAllText(PathOf, JsonSerializer.Serialize(this, new JsonSerializerOptions { WriteIndented = true }));
        }
        catch { }
    }
}
