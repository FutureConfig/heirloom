using System.Globalization;
using System.IO;
using System.Text.RegularExpressions;
using MetadataExtractor;
using MetadataExtractor.Formats.Exif;
using MetadataExtractor.Formats.Iptc;
using MetadataExtractor.Formats.Xmp;
using MdDirectory = MetadataExtractor.Directory;

namespace CameraRoll;

/// <summary>
/// Reads the metadata iPhones write: EXIF (camera, lens, exposure, GPS), Apple's maker note
/// (Live Photo content id, burst id), XMP/IPTC (captions, keywords, panorama flags) and
/// QuickTime atoms for videos. Nothing is written back; files are never modified.
/// </summary>
public static partial class MetaReader
{
    public sealed record Result(PhotoMeta Meta, int Orientation, IReadOnlyList<MdDirectory> Directories);

    public static Result Read(Stream s)
    {
        var dirs = ImageMetadataReader.ReadMetadata(s);
        var m = new PhotoMeta { Complete = true };
        int orientation = 1;

        foreach (var d in dirs.OfType<ExifIfd0Directory>())
        {
            m.Make ??= Str(d, ExifDirectoryBase.TagMake);
            m.Model ??= Str(d, ExifDirectoryBase.TagModel);
            m.Software ??= Str(d, ExifDirectoryBase.TagSoftware);
            if (d.TryGetInt32(ExifDirectoryBase.TagOrientation, out var o)) orientation = o;
        }

        foreach (var d in dirs.OfType<ExifSubIfdDirectory>())
        {
            if (m.Taken == null && d.TryGetDateTime(ExifDirectoryBase.TagDateTimeOriginal, out var dt)) m.Taken = dt;
            if (m.Taken == null && d.TryGetDateTime(ExifDirectoryBase.TagDateTimeDigitized, out var dd)) m.Taken = dd;
            m.Lens ??= Str(d, ExifDirectoryBase.TagLensModel);
            if (m.FNumber == null && d.TryGetDouble(ExifDirectoryBase.TagFNumber, out var f)) m.FNumber = Math.Round(f, 1);
            if (m.Exposure == null && d.TryGetRational(ExifDirectoryBase.TagExposureTime, out var e)) m.Exposure = ExposureText(e.ToDouble());
            if (m.Iso == null && d.TryGetInt32(ExifDirectoryBase.TagIsoEquivalent, out var iso)) m.Iso = iso;
            if (m.FocalLength == null && d.TryGetDouble(ExifDirectoryBase.TagFocalLength, out var fl)) m.FocalLength = Math.Round(fl, 1);
            m.UserComment ??= Str(d, ExifDirectoryBase.TagUserComment);
            if (m.Width == 0 && d.TryGetInt32(ExifDirectoryBase.TagExifImageWidth, out var w)) m.Width = w;
            if (m.Height == 0 && d.TryGetInt32(ExifDirectoryBase.TagExifImageHeight, out var h)) m.Height = h;
        }

        foreach (var g in dirs.OfType<GpsDirectory>())
        {
            if (g.TryGetGeoLocation(out var loc) && !(loc.Latitude == 0 && loc.Longitude == 0))
            {
                m.Latitude = Math.Round(loc.Latitude, 6);
                m.Longitude = Math.Round(loc.Longitude, 6);
            }
            if (g.TryGetRational(GpsDirectory.TagAltitude, out var alt))
            {
                var a = alt.ToDouble();
                if (g.TryGetInt32(GpsDirectory.TagAltitudeRef, out var aref) && aref == 1) a = -a;
                m.Altitude = Math.Round(a, 1);
            }
        }

        var keywords = new List<string>();
        foreach (var d in dirs.OfType<IptcDirectory>())
        {
            m.Caption ??= Str(d, IptcDirectory.TagCaption);
            var kw = d.GetStringArray(IptcDirectory.TagKeywords);
            if (kw != null) keywords.AddRange(kw);
        }

        foreach (var x in dirs.OfType<XmpDirectory>())
        {
            foreach (var (key, value) in x.GetXmpProperties())
            {
                if (string.IsNullOrWhiteSpace(value)) continue;
                if (key.StartsWith("GPano:", StringComparison.OrdinalIgnoreCase)) m.IsPanorama = true;
                else if (key.StartsWith("dc:description", StringComparison.OrdinalIgnoreCase) || key.StartsWith("photoshop:Headline", StringComparison.OrdinalIgnoreCase)
                         || key.StartsWith("dc:title", StringComparison.OrdinalIgnoreCase))
                    m.Caption ??= value;
                else if (key.StartsWith("dc:subject", StringComparison.OrdinalIgnoreCase) || key.StartsWith("lr:hierarchicalSubject", StringComparison.OrdinalIgnoreCase))
                    keywords.Add(value);
            }
        }
        if (keywords.Count > 0) m.Keywords = string.Join(", ", keywords.Distinct(StringComparer.OrdinalIgnoreCase));

        // Anything else is matched by tag name, which survives library version differences
        // and covers both the HEIC maker note and the QuickTime metadata keys.
        foreach (var d in dirs)
        {
            bool qt = d.Name.StartsWith("QuickTime", StringComparison.OrdinalIgnoreCase);
            foreach (var t in d.Tags)
            {
                var name = t.Name;
                var desc = t.Description;
                if (string.IsNullOrWhiteSpace(desc)) continue;

                if (name.Contains("Content Identifier", StringComparison.OrdinalIgnoreCase) || name.Contains("content.identifier", StringComparison.OrdinalIgnoreCase))
                    m.ContentIdentifier ??= desc;
                else if (name.Contains("Burst", StringComparison.OrdinalIgnoreCase) && name.Contains("UUID", StringComparison.OrdinalIgnoreCase))
                    m.BurstId ??= desc;

                if (!qt) continue;
                if (name.Equals("Creation Date", StringComparison.OrdinalIgnoreCase) && m.Taken == null && TryParseQuickTimeDate(desc, out var qd))
                    m.Taken = qd;
                else if (name.Equals("Make", StringComparison.OrdinalIgnoreCase)) m.Make ??= desc;
                else if (name.Equals("Model", StringComparison.OrdinalIgnoreCase)) m.Model ??= desc;
                else if (name.Equals("Software", StringComparison.OrdinalIgnoreCase)) m.Software ??= desc;
                else if ((name.Contains("ISO 6709", StringComparison.OrdinalIgnoreCase) || name.Contains("GPS Location", StringComparison.OrdinalIgnoreCase) || name.Contains("location.ISO6709", StringComparison.OrdinalIgnoreCase))
                         && m.Latitude == null && TryParseIso6709(desc, out var lat, out var lon, out var alt))
                {
                    m.Latitude = lat; m.Longitude = lon; m.Altitude ??= alt;
                }
                else if (name.Equals("Duration", StringComparison.OrdinalIgnoreCase) && m.DurationSeconds == null)
                {
                    var o = d.GetObject(t.Type);
                    if (o is TimeSpan ts) m.DurationSeconds = ts.TotalSeconds;
                    else if (TimeSpan.TryParse(desc, CultureInfo.InvariantCulture, out var ts2)) m.DurationSeconds = ts2.TotalSeconds;
                }
                else if (name.Equals("Created", StringComparison.OrdinalIgnoreCase) && m.Taken == null && d.GetObject(t.Type) is DateTime created && created.Year > 1970)
                    m.Taken = DateTime.SpecifyKind(created, DateTimeKind.Utc).ToLocalTime();
                else if (d.Name.Contains("Track Header", StringComparison.OrdinalIgnoreCase) && m.Width == 0 && name.Equals("Width", StringComparison.OrdinalIgnoreCase)
                         && d.TryGetInt32(t.Type, out var tw) && tw > 0)
                    m.Width = tw;
                else if (d.Name.Contains("Track Header", StringComparison.OrdinalIgnoreCase) && m.Height == 0 && name.Equals("Height", StringComparison.OrdinalIgnoreCase)
                         && d.TryGetInt32(t.Type, out var th) && th > 0)
                    m.Height = th;
            }
        }

        // Pixel dimensions are reported before rotation; present them as the viewer sees them.
        if (orientation is >= 5 and <= 8 && m.Width > 0) (m.Width, m.Height) = (m.Height, m.Width);

        return new Result(m, orientation, dirs);
    }

    /// <summary>Every tag in every directory, for the "all metadata" view.</summary>
    public static IEnumerable<(string Group, string Name, string Value)> AllTags(IReadOnlyList<MdDirectory> dirs)
    {
        // The interesting groups first; container plumbing last.
        static int Rank(MdDirectory d) => d switch
        {
            ExifIfd0Directory => 0,
            ExifSubIfdDirectory => 1,
            GpsDirectory => 2,
            IptcDirectory => 4,
            XmpDirectory => 5,
            _ when d.Name.Contains("Apple", StringComparison.OrdinalIgnoreCase) => 3,
            _ when d.Name.StartsWith("QuickTime Metadata", StringComparison.OrdinalIgnoreCase) => 1,
            _ when d.Name.StartsWith("QuickTime Movie", StringComparison.OrdinalIgnoreCase) => 2,
            _ => 9
        };
        foreach (var d in dirs.OrderBy(Rank))
        {
            if (d is XmpDirectory x)
            {
                foreach (var (k, v) in x.GetXmpProperties())
                    if (!string.IsNullOrWhiteSpace(v)) yield return ("XMP", k, v);
                continue;
            }
            foreach (var t in d.Tags)
            {
                var v = t.Description;
                if (string.IsNullOrWhiteSpace(v) || v.Length > 400) continue;
                yield return (d.Name, t.Name, v);
            }
        }
    }

    private static string? Str(MdDirectory d, int tag)
    {
        var s = d.GetDescription(tag)?.Trim().Trim('\0');
        return string.IsNullOrWhiteSpace(s) ? null : s;
    }

    private static string ExposureText(double seconds) =>
        seconds >= 1 || seconds <= 0 ? $"{seconds:0.#}s" : $"1/{Math.Round(1 / seconds)}s";

    /// <summary>Apple writes e.g. "2023-03-14T10:22:31-0700": keep the local wall-clock time the phone showed.</summary>
    private static bool TryParseQuickTimeDate(string s, out DateTime dt)
    {
        dt = default;
        var m = QtDate().Match(s);
        if (!m.Success) return false;
        return DateTime.TryParseExact(m.Value, ["yyyy-MM-ddTHH:mm:ss", "yyyy-MM-dd HH:mm:ss"], CultureInfo.InvariantCulture, DateTimeStyles.None, out dt);
    }

    [GeneratedRegex(@"\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}")]
    private static partial Regex QtDate();

    /// <summary>ISO 6709 location like "+51.5034-000.1276+012.345/".</summary>
    private static bool TryParseIso6709(string s, out double lat, out double lon, out double? alt)
    {
        lat = lon = 0; alt = null;
        var m = Iso6709().Match(s);
        if (!m.Success) return false;
        lat = double.Parse(m.Groups[1].Value, CultureInfo.InvariantCulture);
        lon = double.Parse(m.Groups[2].Value, CultureInfo.InvariantCulture);
        if (m.Groups[3].Success) alt = double.Parse(m.Groups[3].Value, CultureInfo.InvariantCulture);
        return !(lat == 0 && lon == 0);
    }

    [GeneratedRegex(@"([+-]\d+(?:\.\d+)?)([+-]\d+(?:\.\d+)?)([+-]\d+(?:\.\d+)?)?")]
    private static partial Regex Iso6709();
}
