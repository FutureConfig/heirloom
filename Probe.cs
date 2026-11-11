using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.Json;

namespace CameraRoll;

/// <summary>
/// Diagnostic mode: <c>CameraRoll.exe --probe [outDir]</c> connects to the first device, lists it,
/// reads a sample of files and writes a report plus decoded images. Useful when something about a
/// particular phone looks wrong.
/// </summary>
public static class Probe
{
    public static void Run(string outDir)
    {
        Directory.CreateDirectory(outDir);
        var log = new StringBuilder();
        void L(string s) { log.AppendLine(s); File.WriteAllText(Path.Combine(outDir, "probe.txt"), log.ToString()); }
        var json = new JsonSerializerOptions { WriteIndented = true };
        try
        {
            var devices = DeviceSource.Discover();
            L($"devices: {string.Join(", ", devices.Select(d => d.Name))}");
            if (devices.Count == 0) return;
            var sw = Stopwatch.StartNew();
            using var src = devices[0].Open();
            L($"opened {src.DisplayName} id={src.Id} in {sw.ElapsedMilliseconds} ms");

            sw.Restart();
            var files = src.Enumerate(CancellationToken.None).ToList();
            L($"enumerated {files.Count} files in {sw.ElapsedMilliseconds} ms");
            foreach (var g in files.GroupBy(f => Path.GetExtension(f.Name).ToUpperInvariant()).OrderByDescending(g => g.Count()))
                L($"  {g.Key}: {g.Count()}  ({Format.Bytes(g.Sum(f => f.Size))})");
            var folders = files.Select(f => Path.GetDirectoryName(f.Path)).Distinct().ToList();
            L($"folders ({folders.Count}): {string.Join(" | ", folders.Take(12))}");
            L($"sample paths: {string.Join(" | ", files.Take(3).Select(f => f.Path + " @" + f.Modified))}");

            var items = files.Select(f => new PhotoItem(f)).ToList();
            var shown = Library.Arrange(items);
            L($"grid items: {shown.Count}, live: {shown.Count(i => i.IsLive)}, aae: {items.Count(i => i.Kind == MediaKind.Sidecar)}, edited renders: {items.Count(i => i.IsEditedRender)}");

            var newest = files.OrderByDescending(f => f.Path, StringComparer.OrdinalIgnoreCase).ToList();
            var sample = new List<SourceFile>();
            foreach (var ext in new[] { ".HEIC", ".JPG", ".PNG", ".MOV", ".DNG", ".MP4" })
                sample.AddRange(newest.Where(f => f.Name.EndsWith(ext, StringComparison.OrdinalIgnoreCase)).Take(ext == ".HEIC" ? 6 : 2));

            foreach (var f in sample)
            {
                L($"\n== {f.Path}  {Format.Bytes(f.Size)}  device date {f.Modified}");
                try
                {
                    sw.Restart();
                    var dt = src.ReadDeviceThumbnail(f);
                    L($"device thumbnail: {(dt == null ? "none" : dt.Length + " bytes")} in {sw.ElapsedMilliseconds} ms");
                    if (dt != null) File.WriteAllBytes(Path.Combine(outDir, f.Name + ".devthumb.jpg"), dt);

                    if (PhotoItem.KindOf(Path.GetExtension(f.Name).TrimStart('.').ToUpperInvariant()) == MediaKind.Video && f.Size > 80_000_000)
                    { L("skipping big video download"); continue; }

                    sw.Restart();
                    using var s = src.OpenRead(f);
                    L($"download: {sw.ElapsedMilliseconds} ms ({f.Size / Math.Max(1, sw.ElapsedMilliseconds) / 1000.0:0.0} MB/s)");
                    sw.Restart();
                    var r = MetaReader.Read(s);
                    L($"metadata: {sw.ElapsedMilliseconds} ms, orientation {r.Orientation}");
                    L(JsonSerializer.Serialize(r.Meta, json));
                    if (f.Name.EndsWith(".HEIC", StringComparison.OrdinalIgnoreCase) && f == sample[0])
                        File.WriteAllLines(Path.Combine(outDir, f.Name + ".tags.txt"), MetaReader.AllTags(r.Directories).Select(t => $"{t.Group} | {t.Name} | {t.Value}"));

                    if (PhotoItem.KindOf(Path.GetExtension(f.Name).TrimStart('.').ToUpperInvariant()) == MediaKind.Photo)
                    {
                        sw.Restart();
                        s.Position = 0;
                        var thumb = Imaging.Decode(s, 420, r.Orientation, Path.GetExtension(f.Name).TrimStart('.').ToUpperInvariant());
                        L($"decode thumb: {thumb.PixelWidth}x{thumb.PixelHeight} in {sw.ElapsedMilliseconds} ms");
                        Imaging.SaveJpeg(thumb, Path.Combine(outDir, f.Name + ".thumb.jpg"));
                        s.Position = 0;
                        var raw = Imaging.Decode(s, 420, 1, "JPG");
                        L($"decode without EXIF rotation: {raw.PixelWidth}x{raw.PixelHeight}");
                    }
                }
                catch (Exception ex) { L("ERROR " + ex); }
            }
        }
        catch (Exception ex) { L("FATAL " + ex); }
    }
}
