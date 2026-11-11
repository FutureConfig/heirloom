using System.IO;
using System.Security.Cryptography;
using System.Text;
using MediaDevices;

namespace CameraRoll;

/// <summary>Somewhere photos live: an iPhone over WPD/MTP, or a plain folder.</summary>
public interface IPhotoSource : IDisposable
{
    /// <summary>Stable id, used to key the index and thumbnail cache.</summary>
    string Id { get; }
    string DisplayName { get; }
    bool IsDevice { get; }
    IEnumerable<SourceFile> Enumerate(CancellationToken ct);
    /// <summary>Whole-file read. Device files arrive over USB, so callers should cache the result.</summary>
    Stream OpenRead(SourceFile f);
    /// <summary>Stream the whole file to <paramref name="dest"/> without buffering it in memory.</summary>
    void CopyTo(SourceFile f, Stream dest);
    /// <summary>The small thumbnail the device keeps for the file, if it has one (fast).</summary>
    byte[]? ReadDeviceThumbnail(SourceFile f);
    /// <summary>A local path for the file, if it is already on disk.</summary>
    string? LocalPath(SourceFile f);
}

public static class SourceIds
{
    public static string Hash(string s) =>
        Convert.ToHexString(SHA1.HashData(Encoding.UTF8.GetBytes(s)))[..16].ToLowerInvariant();
}

public sealed class FolderSource(string root) : IPhotoSource
{
    public string Root { get; } = root;
    public string Id { get; } = "dir-" + SourceIds.Hash(root.ToLowerInvariant());
    public string DisplayName => Root;
    public bool IsDevice => false;

    public IEnumerable<SourceFile> Enumerate(CancellationToken ct)
    {
        var opts = new EnumerationOptions { RecurseSubdirectories = true, IgnoreInaccessible = true };
        foreach (var path in Directory.EnumerateFiles(Root, "*", opts))
        {
            ct.ThrowIfCancellationRequested();
            if (PhotoItem.KindOf(Path.GetExtension(path).TrimStart('.').ToUpperInvariant()) == MediaKind.Other) continue;
            var fi = new FileInfo(path);
            yield return new SourceFile(path, fi.Name, fi.Length, fi.LastWriteTime);
        }
    }

    public Stream OpenRead(SourceFile f) => new FileStream(f.Path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1 << 16);
    public void CopyTo(SourceFile f, Stream dest) { using var s = OpenRead(f); s.CopyTo(dest); }
    public byte[]? ReadDeviceThumbnail(SourceFile f) => null;
    public string? LocalPath(SourceFile f) => f.Path;
    public void Dispose() { }
}

public sealed class DeviceSource : IPhotoSource
{
    private readonly MediaDevice _device;
    private readonly object _gate = new();

    private DeviceSource(MediaDevice device, string name)
    {
        _device = device;
        DisplayName = name;
        var serial = Try(() => device.SerialNumber) ?? device.DeviceId;
        Id = "dev-" + SourceIds.Hash(serial ?? name);
    }

    public string Id { get; }
    public string DisplayName { get; }
    public bool IsDevice => true;

    /// <summary>Portable devices currently plugged in. Apple devices are listed first.</summary>
    public static List<(string Name, Func<DeviceSource> Open)> Discover()
    {
        var list = new List<(string, Func<DeviceSource>, bool)>();
        foreach (var d in MediaDeviceManager.Instance?.GetDevices() ?? [])
        {
            var name = Try(() => d.FriendlyName);
            if (string.IsNullOrWhiteSpace(name)) name = Try(() => d.Description);
            if (string.IsNullOrWhiteSpace(name)) name = "Portable device";
            var isApple = (Try(() => d.Manufacturer) ?? "").Contains("Apple", StringComparison.OrdinalIgnoreCase)
                          || name.Contains("iPhone", StringComparison.OrdinalIgnoreCase)
                          || name.Contains("iPad", StringComparison.OrdinalIgnoreCase);
            var captured = d;
            var display = name;
            list.Add((display, () =>
            {
                if (!captured.IsConnected) captured.Connect(MediaDeviceAccess.GenericRead, MediaDeviceShare.Read, true);
                return new DeviceSource(captured, display);
            }, isApple));
        }
        return list.OrderByDescending(x => x.Item3).Select(x => (x.Item1, x.Item2)).ToList();
    }

    public IEnumerable<SourceFile> Enumerate(CancellationToken ct)
    {
        // Walk directory by directory so results stream in and cancellation is prompt.
        // iPhones expose \Internal Storage\DCIM\1xxAPPLE\ (or YYYYMM__ folders) — but we
        // don't assume that layout, we just walk everything below the root.
        var pending = new Stack<string>();
        pending.Push(@"\");
        while (pending.Count > 0)
        {
            ct.ThrowIfCancellationRequested();
            var dir = pending.Pop();
            MediaDirectoryInfo info;
            List<MediaDirectoryInfo> subdirs;
            List<MediaFileInfo> files;
            lock (_gate)
            {
                info = _device.GetDirectoryInfo(dir);
                subdirs = Safe(() => info.EnumerateDirectories().ToList()) ?? [];
                files = Safe(() => info.EnumerateFiles().ToList()) ?? [];
            }
            // Stack pops last-pushed first: push oldest first so the newest month (e.g. 202611_a) is listed first.
            foreach (var sd in subdirs.OrderBy(s => s.Name, StringComparer.OrdinalIgnoreCase))
                pending.Push(sd.FullName);
            foreach (var f in files)
            {
                if (PhotoItem.KindOf(Path.GetExtension(f.Name).TrimStart('.').ToUpperInvariant()) == MediaKind.Other) continue;
                DateTime? when = f.DateAuthored ?? f.CreationTime ?? f.LastWriteTime;
                yield return new SourceFile(f.FullName, f.Name, (long)f.Length, when);
            }
        }
    }

    public Stream OpenRead(SourceFile f)
    {
        var ms = new MemoryStream(f.Size > 0 && f.Size < int.MaxValue ? (int)f.Size : 0);
        lock (_gate) _device.DownloadFile(f.Path, ms);
        ms.Position = 0;
        return ms;
    }

    public void CopyTo(SourceFile f, Stream dest)
    {
        lock (_gate) _device.DownloadFile(f.Path, dest);
    }

    public byte[]? ReadDeviceThumbnail(SourceFile f)
    {
        try
        {
            using var ms = new MemoryStream();
            lock (_gate) _device.DownloadThumbnail(f.Path, ms);
            return ms.Length > 0 ? ms.ToArray() : null;
        }
        catch { return null; }
    }

    public string? LocalPath(SourceFile f) => null;

    public void Dispose()
    {
        try { lock (_gate) { if (_device.IsConnected) _device.Disconnect(); } } catch { }
        try { _device.Dispose(); } catch { }
    }

    private static T? Try<T>(Func<T> f) { try { return f(); } catch { return default; } }
    private static T? Safe<T>(Func<T> f) where T : class { try { return f(); } catch { return null; } }
}
