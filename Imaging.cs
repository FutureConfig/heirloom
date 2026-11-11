using System.IO;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace CameraRoll;

/// <summary>
/// Image decoding via WIC, which picks up the HEIF/HEVC codecs from the Microsoft Store
/// extensions, so iPhone HEIC files decode natively. Video frames come from the Windows
/// shell thumbnailer (the same thing Explorer uses).
/// </summary>
public static class Imaging
{
    /// <summary>Decode an image so its shorter edge is about <paramref name="shortEdge"/> pixels (0 = full size, capped by <paramref name="maxLongEdge"/>).</summary>
    public static BitmapSource Decode(Stream s, int shortEdge, int orientation, string ext, int maxLongEdge = 0)
    {
        long start = s.Position;
        // Peek at the dimensions without decoding pixels, so we can ask WIC to scale during decode
        // (much faster and far less memory than decoding a 48MP frame and shrinking it).
        var probe = BitmapFrame.Create(s, BitmapCreateOptions.DelayCreation | BitmapCreateOptions.IgnoreColorProfile, BitmapCacheOption.None);
        int w = probe.PixelWidth, h = probe.PixelHeight;
        s.Position = start;

        var bi = new BitmapImage();
        bi.BeginInit();
        bi.CacheOption = BitmapCacheOption.OnLoad;
        bi.CreateOptions = BitmapCreateOptions.IgnoreColorProfile;
        bi.StreamSource = s;
        if (shortEdge > 0 && Math.Min(w, h) > shortEdge)
        {
            if (w <= h) bi.DecodePixelWidth = shortEdge; else bi.DecodePixelHeight = shortEdge;
        }
        else if (maxLongEdge > 0 && Math.Max(w, h) > maxLongEdge)
        {
            if (w >= h) bi.DecodePixelWidth = maxLongEdge; else bi.DecodePixelHeight = maxLongEdge;
        }
        bi.EndInit();
        bi.Freeze();
        return Orient(bi, NeedsExifRotation(ext) ? orientation : 1);
    }

    /// <summary>
    /// JPEG/PNG/TIFF decoders hand back the stored pixels, so EXIF orientation must be applied.
    /// The HEIF decoder already applies the container's rotation (irot/imir), so applying EXIF
    /// on top would rotate twice.
    /// </summary>
    public static bool NeedsExifRotation(string ext) => ext is not ("HEIC" or "HEIF");

    public static BitmapSource Orient(BitmapSource src, int orientation)
    {
        if (orientation is <= 1 or > 8) return src;
        var t = new TransformGroup();
        bool flip = orientation is 2 or 4 or 5 or 7;
        double angle = orientation switch { 3 or 4 => 180, 5 or 6 => 90, 7 or 8 => 270, _ => 0 };
        if (flip) t.Children.Add(new ScaleTransform(-1, 1));
        if (angle != 0) t.Children.Add(new RotateTransform(angle));
        var tb = new TransformedBitmap(src, t);
        tb.Freeze();
        return tb;
    }

    public static BitmapSource? FromBytes(byte[] bytes, int shortEdge)
    {
        try
        {
            using var ms = new MemoryStream(bytes);
            return Decode(ms, shortEdge, 1, "JPG");
        }
        catch { return null; }
    }

    public static void SaveJpeg(BitmapSource src, string path, int quality = 84)
    {
        var enc = new JpegBitmapEncoder { QualityLevel = quality };
        enc.Frames.Add(BitmapFrame.Create(src));
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        var tmp = path + ".tmp";
        using (var fs = File.Create(tmp)) enc.Save(fs);
        File.Move(tmp, path, true);
    }

    public static BitmapSource? LoadJpeg(string path, int shortEdge)
    {
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read);
            return Decode(fs, shortEdge, 1, "JPG");
        }
        catch { return null; }
    }

    // ---------- shell thumbnails (videos, and a fallback for anything WIC can't read) ----------

    public static BitmapSource? ShellThumbnail(string path, int size)
    {
        IShellItemImageFactory? factory = null;
        IntPtr hbmp = IntPtr.Zero;
        try
        {
            var iid = typeof(IShellItemImageFactory).GUID;
            int hr = SHCreateItemFromParsingName(path, IntPtr.Zero, ref iid, out factory);
            if (hr != 0 || factory == null) return null;
            hr = factory.GetImage(new SIZE { cx = size, cy = size }, SIIGBF.BiggerSizeOk | SIIGBF.ThumbnailOnly, out hbmp);
            if (hr != 0 || hbmp == IntPtr.Zero) return null;
            var src = Imaging_CreateFromHBitmap(hbmp);
            src.Freeze();
            return src;
        }
        catch { return null; }
        finally
        {
            if (hbmp != IntPtr.Zero) DeleteObject(hbmp);
            if (factory != null) Marshal.ReleaseComObject(factory);
        }
    }

    private static BitmapSource Imaging_CreateFromHBitmap(IntPtr h) =>
        System.Windows.Interop.Imaging.CreateBitmapSourceFromHBitmap(h, IntPtr.Zero, Int32Rect.Empty, BitmapSizeOptions.FromEmptyOptions());

    [Flags]
    private enum SIIGBF { ResizeToFit = 0, BiggerSizeOk = 1, MemoryOnly = 2, IconOnly = 4, ThumbnailOnly = 8, InCacheOnly = 16 }

    [StructLayout(LayoutKind.Sequential)]
    private struct SIZE { public int cx, cy; }

    [ComImport, Guid("bcc18b79-ba16-442f-80c4-8a59c30c463b"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IShellItemImageFactory
    {
        [PreserveSig] int GetImage(SIZE size, SIIGBF flags, out IntPtr phbm);
    }

    [DllImport("shell32.dll", CharSet = CharSet.Unicode, PreserveSig = true)]
    private static extern int SHCreateItemFromParsingName(string path, IntPtr pbc, ref Guid riid,
        [MarshalAs(UnmanagedType.Interface)] out IShellItemImageFactory factory);

    [DllImport("gdi32.dll")]
    private static extern bool DeleteObject(IntPtr h);
}
