using System.IO;

namespace CameraRoll;

public enum ExportNaming { Original, DatePrefix }
public enum ExportLayout { Flat, ByYear, ByMonth }

/// <summary>
/// Copies files byte-for-byte (so every bit of metadata survives), optionally renamed by
/// capture date and sorted into year/month folders. Live Photo videos and .AAE edit files
/// travel with their photo and get the same name stem, so they stay paired.
/// </summary>
public static class Exporter
{
    public sealed record Options(string Destination, ExportNaming Naming, ExportLayout Layout, bool IncludeCompanions);
    public sealed record Outcome(int Copied, int Skipped, int Failed, long Bytes, List<string> Errors);

    public static Outcome Run(Library lib, IReadOnlyList<PhotoItem> items, Options o,
        IProgress<(int Done, int Total, string Name)> progress, CancellationToken ct)
    {
        var jobs = new List<(PhotoItem File, PhotoItem Owner)>();
        foreach (var i in items)
        {
            jobs.Add((i, i));
            if (o.IncludeCompanions)
            {
                if (i.LiveVideo != null) jobs.Add((i.LiveVideo, i));
                if (i.Aae != null) jobs.Add((i.Aae, i));
            }
        }

        int copied = 0, skipped = 0, failed = 0, done = 0;
        long bytes = 0;
        var errors = new List<string>();
        foreach (var (file, owner) in jobs)
        {
            ct.ThrowIfCancellationRequested();
            progress.Report((done, jobs.Count, file.Name));
            try
            {
                var when = owner.Taken == DateTime.MinValue ? (file.File.Modified ?? DateTime.Now) : owner.Taken;
                var folder = o.Layout switch
                {
                    ExportLayout.ByYear => Path.Combine(o.Destination, when.ToString("yyyy")),
                    ExportLayout.ByMonth => Path.Combine(o.Destination, when.ToString("yyyy"), when.ToString("yyyy-MM")),
                    _ => o.Destination
                };
                Directory.CreateDirectory(folder);
                var name = o.Naming == ExportNaming.DatePrefix ? $"{when:yyyy-MM-dd HH.mm.ss} {file.Name}" : file.Name;
                var dest = Path.Combine(folder, name);

                if (File.Exists(dest) && new FileInfo(dest).Length == file.File.Size) { skipped++; }
                else
                {
                    var tmp = dest + ".part";
                    var local = lib.Source.LocalPath(file.File);
                    if (local != null) File.Copy(local, tmp, true);
                    else using (var fs = File.Create(tmp)) lib.Source.CopyTo(file.File, fs);
                    File.Move(tmp, dest, true);
                    if (when != DateTime.MinValue)
                    {
                        File.SetCreationTime(dest, when);
                        File.SetLastWriteTime(dest, when);
                    }
                    copied++;
                    bytes += file.File.Size;
                }
            }
            catch (Exception ex)
            {
                failed++;
                if (errors.Count < 20) errors.Add($"{file.Name}: {ex.Message}");
            }
            done++;
        }
        progress.Report((done, jobs.Count, ""));
        return new Outcome(copied, skipped, failed, bytes, errors);
    }
}
