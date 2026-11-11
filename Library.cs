using System.Collections.Concurrent;
using System.IO;
using System.Text.Json;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace CameraRoll;

/// <summary>
/// Owns one opened source: the persisted metadata index, the thumbnail cache, and the
/// background work that fills them in. Thumbnails are requested lazily by the grid, so
/// whatever is on screen is always served first; everything else is indexed newest-first
/// in the background and remembered, so the second visit is instant.
/// </summary>
public sealed class Library : IDisposable
{
    public static readonly string AppDir =
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "CameraRoll");

    /// <summary>Short edge of cached thumbnails, big enough for the largest grid size on a high-DPI screen.</summary>
    private const int ThumbCacheEdge = 420;

    private readonly Dispatcher _ui;
    private readonly string _dir, _thumbDir, _fileDir, _indexPath;
    private readonly ConcurrentDictionary<string, IndexEntry> _index = new();
    private readonly CancellationTokenSource _cts = new();
    private readonly ConcurrentStack<PhotoItem> _visible = new();     // thumbnails wanted on screen now (LIFO)
    private readonly ConcurrentStack<PhotoItem> _deviceQuick = new(); // device: on-screen items waiting for the USB link
    private readonly SemaphoreSlim _wake = new(0);
    private readonly SemaphoreSlim _deviceWake = new(0);
    private readonly LinkedList<PhotoItem> _loaded = new();           // LRU of thumbnails held in memory
    private List<PhotoItem> _background = [];
    private int _backgroundPos;
    private volatile bool _dirty;
    private int _displayEdge = 240;

    public IPhotoSource Source { get; }
    public int Indexed => _indexedCount;
    private int _indexedCount;
    public int ToIndex { get; private set; }
    public event Action? ProgressChanged;

    public Library(IPhotoSource source, Dispatcher ui)
    {
        Source = source;
        _ui = ui;
        _dir = Path.Combine(AppDir, source.Id);
        _thumbDir = Path.Combine(_dir, "thumbs");
        _fileDir = Path.Combine(AppDir, "files", source.Id);
        _indexPath = Path.Combine(_dir, "index.json");
        System.IO.Directory.CreateDirectory(_thumbDir);
        LoadIndex();

        PhotoItem.RequestThumb = RequestThumb;
        int diskWorkers = source.IsDevice ? 2 : Math.Clamp(Environment.ProcessorCount / 2, 2, 6);
        for (int i = 0; i < diskWorkers; i++) StartThread(ThumbWorker, $"thumbs-{i}");
        if (source.IsDevice) StartThread(DeviceWorker, "device");
        StartThread(BackgroundWorker, "indexer");
        StartThread(SaveLoop, "index-save");
    }

    private static void StartThread(Action a, string name) =>
        new Thread(() => a()) { IsBackground = true, Name = name, Priority = ThreadPriority.BelowNormal }.Start();

    // ---------------- index persistence ----------------

    public static string Key(SourceFile f) => $"{f.Path}|{f.Size}";

    private void LoadIndex()
    {
        try
        {
            if (!File.Exists(_indexPath)) return;
            var entries = JsonSerializer.Deserialize<List<IndexEntry>>(File.ReadAllText(_indexPath)) ?? [];
            foreach (var e in entries) _index[$"{e.Path}|{e.Size}"] = e;
        }
        catch { /* a damaged index just means re-reading files */ }
    }

    /// <summary>Items from the last visit, so the grid fills before the device has finished listing.</summary>
    public List<SourceFile> CachedFiles() =>
        _index.Values.Select(e => new SourceFile(e.Path, e.Name, e.Size, e.Modified)).ToList();

    public PhotoMeta? CachedMeta(SourceFile f) => _index.TryGetValue(Key(f), out var e) ? e.Meta : null;

    private void Remember(PhotoItem item)
    {
        _index[Key(item.File)] = new IndexEntry
        {
            Path = item.File.Path, Name = item.File.Name, Size = item.File.Size, Modified = item.File.Modified, Meta = item.Meta
        };
        _dirty = true;
    }

    /// <summary>Drop index rows for files no longer on the source.</summary>
    public void Prune(IEnumerable<SourceFile> present)
    {
        var keep = present.Select(Key).ToHashSet();
        foreach (var k in _index.Keys) if (!keep.Contains(k)) _index.TryRemove(k, out _);
        _dirty = true;
    }

    public void Track(IEnumerable<PhotoItem> items)
    {
        foreach (var i in items)
            if (!_index.ContainsKey(Key(i.File))) Remember(i);
    }

    private void SaveLoop()
    {
        while (!_cts.IsCancellationRequested)
        {
            _cts.Token.WaitHandle.WaitOne(4000);
            if (_dirty) SaveIndex();
        }
    }

    public void SaveIndex()
    {
        try
        {
            _dirty = false;
            var tmp = _indexPath + ".tmp";
            File.WriteAllText(tmp, JsonSerializer.Serialize(_index.Values.ToList()));
            File.Move(tmp, _indexPath, true);
        }
        catch { _dirty = true; }
    }

    // ---------------- thumbnails ----------------

    private string ThumbPath(SourceFile f) => Path.Combine(_thumbDir, SourceIds.Hash(Key(f)) + ".jpg");

    public void SetDisplayEdge(int px, IEnumerable<PhotoItem> all)
    {
        if (px == _displayEdge) return;
        _displayEdge = px;
        lock (_loaded)
        {
            foreach (var i in _loaded) _ui.BeginInvoke(() => i.SetThumb(null, false));
            _loaded.Clear();
        }
    }

    private void RequestThumb(PhotoItem item)
    {
        _visible.Push(item);
        _wake.Release();
    }

    private void ThumbWorker()
    {
        var ct = _cts.Token;
        while (!ct.IsCancellationRequested)
        {
            try { _wake.Wait(ct); } catch (OperationCanceledException) { return; }
            if (!_visible.TryPop(out var item)) continue;
            try
            {
                var tp = ThumbPath(item.File);
                if (File.Exists(tp))
                {
                    var img = Imaging.LoadJpeg(tp, _displayEdge);
                    if (img != null) { Show(item, img, true); continue; }
                }
                if (Source.IsDevice)
                {
                    _deviceQuick.Push(item);
                    _deviceWake.Release();
                }
                else
                {
                    IndexOne(item, show: true);
                }
            }
            catch { }
        }
    }

    private void DeviceWorker()
    {
        var ct = _cts.Token;
        while (!ct.IsCancellationRequested)
        {
            try { _deviceWake.Wait(ct); } catch (OperationCanceledException) { return; }
            try
            {
                if (_deviceQuick.TryPop(out var q))
                {
                    if (q.ThumbIsFinal) continue;
                    if (!q.IsVideo)
                    {
                        // The phone's own previews ignore rotation, so for stills go straight to the real file.
                        IndexOne(q, show: true);
                        continue;
                    }
                    // Videos: the phone's frame is the best we can do without pulling the whole video.
                    var bytes = Source.ReadDeviceThumbnail(q.File);
                    var img = bytes == null ? null : Imaging.FromBytes(bytes, _displayEdge);
                    if (img != null)
                    {
                        Imaging.SaveJpeg(img, ThumbPath(q.File));
                        if (q.Meta == null) { q.Meta = new PhotoMeta { Taken = q.File.Modified }; Remember(q); }
                        Show(q, img, true);
                    }
                }
            }
            catch { }
        }
    }

    private void Show(PhotoItem item, BitmapSource img, bool final)
    {
        lock (_loaded)
        {
            _loaded.Remove(item);
            _loaded.AddFirst(item);
            while (_loaded.Count > 1500)
            {
                var old = _loaded.Last!.Value;
                _loaded.RemoveLast();
                _ui.BeginInvoke(() => old.SetThumb(null, false));
            }
        }
        _ui.BeginInvoke(() => item.SetThumb(img, final));
    }

    // ---------------- reading files ----------------

    private readonly ConcurrentDictionary<string, byte> _inFlight = new();

    /// <summary>Read the file once: metadata into the index, a thumbnail into the cache.</summary>
    private void IndexOne(PhotoItem item, bool show)
    {
        var key = Key(item.File);
        if (!_inFlight.TryAdd(key, 0)) return;
        try
        {
            var tp = ThumbPath(item.File);
            bool haveMeta = item.Meta?.Complete == true;
            bool haveThumb = File.Exists(tp);
            if (haveMeta && haveThumb)
            {
                if (show) { var cached = Imaging.LoadJpeg(tp, _displayEdge); if (cached != null) Show(item, cached, true); }
                return;
            }

            BitmapSource? thumb = null;
            PhotoMeta? meta = item.Meta;

            if (item.IsVideo)
            {
                var local = Source.LocalPath(item.File);
                if (local != null)
                {
                    try { using var fs = Source.OpenRead(item.File); meta = MetaReader.Read(fs).Meta; } catch { }
                    thumb = Imaging.ShellThumbnail(local, ThumbCacheEdge);
                }
                else
                {
                    // Device video: don't pull gigabytes just to index. Use the phone's thumbnail;
                    // full metadata is read when the video is opened.
                    var bytes = Source.ReadDeviceThumbnail(item.File);
                    if (bytes != null) thumb = Imaging.FromBytes(bytes, ThumbCacheEdge);
                }
                meta ??= new PhotoMeta();
                meta.Taken ??= item.File.Modified;
            }
            else
            {
                using var s = Source.OpenRead(item.File);
                int orientation = 1;
                try { var r = MetaReader.Read(s); meta = r.Meta; orientation = r.Orientation; } catch { meta ??= new PhotoMeta { Complete = true }; }
                meta.Taken ??= item.File.Modified;
                try
                {
                    s.Position = 0;
                    thumb = Imaging.Decode(s, ThumbCacheEdge, orientation, item.Ext);
                }
                catch
                {
                    var local = Source.LocalPath(item.File);
                    if (local != null) thumb = Imaging.ShellThumbnail(local, ThumbCacheEdge);
                }
                if (thumb != null && (meta.Width == 0 || meta.Height == 0))
                {
                    // Only the aspect ratio is reliable from a scaled decode; keep the EXIF numbers when present.
                    meta.Width = thumb.PixelWidth; meta.Height = thumb.PixelHeight;
                }
                else if (thumb != null && meta.Width > 0 &&
                         (thumb.PixelWidth > thumb.PixelHeight) != (meta.Width > meta.Height) && thumb.PixelWidth != thumb.PixelHeight)
                {
                    (meta.Width, meta.Height) = (meta.Height, meta.Width);
                }
            }

            if (thumb != null) Imaging.SaveJpeg(thumb, tp);
            item.Meta = meta; // WPF marshals property-change notifications for plain properties
            Remember(item);
            Interlocked.Increment(ref _indexedCount);
            RaiseProgress();

            // Whoever got here first (background or on-screen request) shows it if the grid asked for it.
            if (thumb != null && (show || item.ThumbRequested))
            {
                var display = thumb;
                if (Math.Min(thumb.PixelWidth, thumb.PixelHeight) > _displayEdge * 1.3)
                    display = Imaging.LoadJpeg(tp, _displayEdge) ?? thumb;
                Show(item, display, true);
            }
        }
        catch { }
        finally { _inFlight.TryRemove(key, out _); }
    }

    // ---------------- background indexing ----------------

    /// <summary>Replace the background work list; newest first, since that's what people look at.</summary>
    public void SetBackgroundWork(IEnumerable<PhotoItem> items)
    {
        var tp = items.ToList();
        var work = tp.Where(i => i.Meta?.Complete != true || !File.Exists(ThumbPath(i.File)))
                     .Where(i => !(Source.IsDevice && i.IsVideo && File.Exists(ThumbPath(i.File))))
                     .OrderByDescending(i => i.Taken).ToList();
        _indexedCount = 0;
        ToIndex = work.Count;
        Interlocked.Exchange(ref _background, work);
        _backgroundPos = 0;
        RaiseProgress();
    }

    private void BackgroundWorker()
    {
        var ct = _cts.Token;
        while (!ct.IsCancellationRequested)
        {
            // On-screen work always wins.
            if (!_visible.IsEmpty || !_deviceQuick.IsEmpty) { Thread.Sleep(60); continue; }
            var list = _background;
            if (_backgroundPos >= list.Count) { Thread.Sleep(400); continue; }
            var item = list[_backgroundPos++];
            if (list != _background) continue;
            if (item.Meta?.Complete == true && File.Exists(ThumbPath(item.File))) { Interlocked.Increment(ref _indexedCount); RaiseProgress(); continue; }
            if (Source.IsDevice && item.IsVideo && File.Exists(ThumbPath(item.File))) { Interlocked.Increment(ref _indexedCount); RaiseProgress(); continue; }
            IndexOne(item, show: item.HasThumbLoaded && !item.ThumbIsFinal);
        }
    }

    private long _lastProgress;
    private void RaiseProgress()
    {
        var now = Environment.TickCount64;
        if (now - _lastProgress < 250 && _indexedCount < ToIndex) return;
        _lastProgress = now;
        _ui.BeginInvoke(() => ProgressChanged?.Invoke());
    }

    // ---------------- full files (viewer / export) ----------------

    /// <summary>A path on local disk for the full file; device files are downloaded into a cache first.</summary>
    public string LocalFile(PhotoItem item)
    {
        var local = Source.LocalPath(item.File);
        if (local != null) return local;
        var path = Path.Combine(_fileDir, SourceIds.Hash(Key(item.File)) + Path.GetExtension(item.Name).ToLowerInvariant());
        if (File.Exists(path) && new FileInfo(path).Length == item.File.Size) { File.SetLastAccessTime(path, DateTime.Now); return path; }
        System.IO.Directory.CreateDirectory(_fileDir);
        var tmp = path + ".part";
        using (var fs = File.Create(tmp)) Source.CopyTo(item.File, fs);
        File.Move(tmp, path, true);
        return path;
    }

    /// <summary>Re-read metadata from a full local copy (used when a device video is opened).</summary>
    public void Refresh(PhotoItem item, PhotoMeta meta)
    {
        meta.Taken ??= item.File.Modified;
        item.Meta = meta;
        Remember(item);
    }

    /// <summary>Keep the downloaded-file cache under a size budget, oldest-viewed first.</summary>
    public static void TrimFileCache(long budget = 4L << 30)
    {
        try
        {
            var root = Path.Combine(AppDir, "files");
            if (!System.IO.Directory.Exists(root)) return;
            var files = new DirectoryInfo(root).EnumerateFiles("*", SearchOption.AllDirectories)
                .OrderByDescending(f => f.LastAccessTime).ToList();
            long total = 0;
            foreach (var f in files)
            {
                total += f.Length;
                if (total > budget || f.Name.EndsWith(".part")) try { f.Delete(); } catch { }
            }
        }
        catch { }
    }

    public void Dispose()
    {
        _cts.Cancel();
        SaveIndex();
        Source.Dispose();
    }

    // ---------------- grouping companions ----------------

    /// <summary>
    /// Fold iPhone companion files into the photo they belong to: IMG_1234.HEIC + IMG_1234.MOV
    /// is one Live Photo; IMG_1234.AAE / IMG_O1234.AAE hold its edit recipe; IMG_E1234 is the
    /// edited render. Returns what the grid should show.
    /// </summary>
    public static List<PhotoItem> Arrange(IEnumerable<PhotoItem> all)
    {
        var list = all.ToList();
        foreach (var i in list) { i.LiveVideo = null; i.LiveParent = null; i.Aae = null; i.HasEditedVersion = false; }

        var byKey = list.Where(i => i.Number != null)
            .GroupBy(i => (i.File.Path.Length > i.Name.Length ? i.File.Path[..^i.Name.Length] : "").ToLowerInvariant() + "|" + i.Number);
        foreach (var g in byKey)
        {
            var originals = g.Where(i => !i.IsEditedRender).ToList();
            var edits = g.Where(i => i.IsEditedRender).ToList();
            foreach (var set in new[] { originals, edits })
            {
                var photo = set.FirstOrDefault(i => i.Kind == MediaKind.Photo);
                var video = set.FirstOrDefault(i => i.Kind == MediaKind.Video);
                if (photo != null && video != null) { photo.LiveVideo = video; video.LiveParent = photo; }
            }
            var mainPhoto = originals.FirstOrDefault(i => i.Kind == MediaKind.Photo) ?? originals.FirstOrDefault(i => i.Kind == MediaKind.Video);
            var aae = g.FirstOrDefault(i => i.Kind == MediaKind.Sidecar);
            if (mainPhoto != null)
            {
                if (aae != null) mainPhoto.Aae = aae;
                if (edits.Count > 0) mainPhoto.HasEditedVersion = true;
            }
        }
        return list.Where(i => i.Kind is MediaKind.Photo or MediaKind.Video && i.LiveParent == null).ToList();
    }
}
