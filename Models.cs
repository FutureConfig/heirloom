using System.ComponentModel;
using System.IO;
using System.Runtime.CompilerServices;
using System.Text.RegularExpressions;
using System.Windows.Media;

namespace CameraRoll;

/// <summary>A media file as the source reports it, before we have looked inside it.</summary>
public sealed record SourceFile(string Path, string Name, long Size, DateTime? Modified);

/// <summary>What we learned by reading a file. Persisted in the index so it only happens once.</summary>
public sealed class PhotoMeta
{
    public DateTime? Taken { get; set; }
    public int Width { get; set; }
    public int Height { get; set; }
    public string? Make { get; set; }
    public string? Model { get; set; }
    public string? Lens { get; set; }
    public string? Software { get; set; }
    public double? FNumber { get; set; }
    public string? Exposure { get; set; }
    public int? Iso { get; set; }
    public double? FocalLength { get; set; }
    public double? Latitude { get; set; }
    public double? Longitude { get; set; }
    public double? Altitude { get; set; }
    public double? DurationSeconds { get; set; }
    public string? Caption { get; set; }
    public string? Keywords { get; set; }
    public string? UserComment { get; set; }
    public string? ContentIdentifier { get; set; }
    public string? BurstId { get; set; }
    public bool IsPanorama { get; set; }
    /// <summary>True when the file was fully read (as opposed to device-reported facts only).</summary>
    public bool Complete { get; set; }
}

/// <summary>One persisted index row.</summary>
public sealed class IndexEntry
{
    public string Path { get; set; } = "";
    public string Name { get; set; } = "";
    public long Size { get; set; }
    public DateTime? Modified { get; set; }
    public PhotoMeta? Meta { get; set; }
}

public enum MediaKind { Photo, Video, Sidecar, Other }

public sealed partial class PhotoItem : INotifyPropertyChanged
{
    public PhotoItem(SourceFile file)
    {
        File = file;
        Ext = System.IO.Path.GetExtension(file.Name).TrimStart('.').ToUpperInvariant();
        Kind = KindOf(Ext);
        Folder = System.IO.Path.GetFileName(System.IO.Path.GetDirectoryName(file.Path) ?? "") ?? "";
        var m = IphoneName().Match(System.IO.Path.GetFileNameWithoutExtension(file.Name));
        Number = m.Success ? m.Groups["num"].Value : null;
        IsEditedRender = m.Success && m.Groups["pre"].Value.Equals("E", StringComparison.OrdinalIgnoreCase);
    }

    [GeneratedRegex(@"^IMG_(?<pre>[EO]?)(?<num>\d{4,})$", RegexOptions.IgnoreCase)]
    private static partial Regex IphoneName();

    public SourceFile File { get; }
    public string Name => File.Name;
    public string Ext { get; }
    public MediaKind Kind { get; }
    public string Folder { get; }
    /// <summary>The 4-digit iPhone counter (IMG_1234 / IMG_E1234 / IMG_O1234 all share it).</summary>
    public string? Number { get; }
    public bool IsEditedRender { get; }

    /// <summary>The motion half of a Live Photo, hidden from the grid.</summary>
    public PhotoItem? LiveVideo { get; set; }
    public PhotoItem? LiveParent { get; set; }
    public PhotoItem? Aae { get; set; }
    public bool HasEditedVersion { get; set; }

    private PhotoMeta? _meta;
    public PhotoMeta? Meta
    {
        get => _meta;
        set { _meta = value; _search = null; Raise(); Raise(nameof(Taken)); Raise(nameof(DurationText)); Raise(nameof(DetailsLine)); }
    }

    public DateTime Taken => Meta?.Taken ?? File.Modified ?? DateTime.MinValue;

    public bool IsVideo => Kind == MediaKind.Video;
    public bool IsLive => LiveVideo != null;
    public bool IsSelfie => Meta?.Lens?.Contains("front", StringComparison.OrdinalIgnoreCase) == true;
    public bool IsScreenshot =>
        Meta?.UserComment?.Contains("Screenshot", StringComparison.OrdinalIgnoreCase) == true ||
        (Ext == "PNG" && string.IsNullOrEmpty(Meta?.Make));
    public bool IsPanorama => Meta?.IsPanorama == true ||
        (Meta is { Width: > 0, Height: > 0 } m && (double)Math.Max(m.Width, m.Height) / Math.Min(m.Width, m.Height) >= 2.4 && !IsScreenshot && !IsVideo);
    public bool IsEdited => IsEditedRender || HasEditedVersion || Aae != null;
    public bool IsRaw => Ext is "DNG";
    public bool HasLocation => Meta?.Latitude != null;

    public string? DurationText => Meta?.DurationSeconds is double d && d > 0
        ? TimeSpan.FromSeconds(d).ToString(d >= 3600 ? @"h\:mm\:ss" : @"m\:ss")
        : null;

    public string DetailsLine
    {
        get
        {
            var parts = new List<string>();
            if (Taken != DateTime.MinValue) parts.Add(Taken.ToString("d MMM yyyy, HH:mm"));
            if (Meta is { Width: > 0 } m) parts.Add($"{m.Width}×{m.Height}");
            parts.Add(Format.Bytes(File.Size));
            return string.Join("  ·  ", parts);
        }
    }

    public IEnumerable<string> Tags
    {
        get
        {
            if (IsVideo) yield return "Video";
            else yield return "Photo";
            if (IsLive) yield return "Live";
            if (IsSelfie) yield return "Selfie";
            if (IsScreenshot) yield return "Screenshot";
            if (IsPanorama) yield return "Panorama";
            if (IsEdited) yield return "Edited";
            if (IsRaw) yield return "RAW";
            if (Meta?.BurstId != null) yield return "Burst";
            if (HasLocation) yield return "Location";
        }
    }

    private string? _search;
    /// <summary>Lower-case text that free-text search matches against.</summary>
    public string SearchText => _search ??= BuildSearch();

    private string BuildSearch()
    {
        var m = Meta;
        var t = Taken;
        var bits = new List<string?>
        {
            Name, Folder, Ext,
            m?.Make, m?.Model, m?.Lens, m?.Software, m?.Caption, m?.Keywords, m?.UserComment,
            string.Join(' ', Tags),
            LiveVideo?.Name, Aae?.Name
        };
        if (t != DateTime.MinValue)
            bits.Add(t.ToString("yyyy MMMM MMM dddd yyyy-MM-dd d", System.Globalization.CultureInfo.InvariantCulture));
        return string.Join(' ', bits.Where(b => !string.IsNullOrEmpty(b))).ToLowerInvariant();
    }

    // ---------- view state ----------

    private ImageSource? _thumb;
    internal bool ThumbRequested;
    internal static Action<PhotoItem>? RequestThumb;

    /// <summary>Bound by the grid. Reading it is what triggers a lazy load, so only visible cells cost anything.</summary>
    public ImageSource? Thumb
    {
        get
        {
            if (_thumb == null && !ThumbRequested) { ThumbRequested = true; RequestThumb?.Invoke(this); }
            return _thumb;
        }
    }

    internal void SetThumb(ImageSource? img, bool final)
    {
        _thumb = img;
        if (final) ThumbIsFinal = true;
        if (img == null) { ThumbRequested = false; ThumbIsFinal = false; }
        Raise(nameof(Thumb));
    }

    internal bool ThumbIsFinal;
    internal bool HasThumbLoaded => _thumb != null;

    private bool _selected;
    public bool IsSelected { get => _selected; set { if (_selected != value) { _selected = value; Raise(); } } }

    public static MediaKind KindOf(string ext) => ext switch
    {
        "JPG" or "JPEG" or "HEIC" or "HEIF" or "PNG" or "GIF" or "DNG" or "TIF" or "TIFF" or "WEBP" or "BMP" => MediaKind.Photo,
        "MOV" or "MP4" or "M4V" or "3GP" or "AVI" => MediaKind.Video,
        "AAE" => MediaKind.Sidecar,
        _ => MediaKind.Other
    };

    public event PropertyChangedEventHandler? PropertyChanged;
    internal void Raise([CallerMemberName] string? name = null) =>
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}

// ---------- grid rows (the grid virtualises rows, not cells) ----------

public abstract class GridRow;

public sealed class HeaderRow(string title, string subtitle) : GridRow
{
    public string Title { get; } = title;
    public string Subtitle { get; } = subtitle;
}

public sealed class PhotoRow(IReadOnlyList<PhotoItem> items, double cell) : GridRow
{
    public IReadOnlyList<PhotoItem> Items { get; } = items;
    public double Cell { get; } = cell;
}

public static class Format
{
    public static string Bytes(long b) => b switch
    {
        >= 1L << 30 => $"{b / (double)(1L << 30):0.0} GB",
        >= 1L << 20 => $"{b / (double)(1L << 20):0.0} MB",
        >= 1L << 10 => $"{b / 1024.0:0} KB",
        _ => $"{b} B"
    };
}
