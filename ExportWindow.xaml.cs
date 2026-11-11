using System.Diagnostics;
using System.IO;
using System.Windows;

namespace CameraRoll;

public partial class ExportWindow : Window
{
    private readonly Library _lib;
    private readonly IReadOnlyList<PhotoItem> _items;
    private readonly Settings _settings;
    private string? _dest;
    private CancellationTokenSource? _cts;
    private bool _done;

    public ExportWindow(Library lib, IReadOnlyList<PhotoItem> items, Settings settings)
    {
        InitializeComponent();
        _lib = lib; _items = items; _settings = settings;
        long bytes = items.Sum(i => i.File.Size + (i.LiveVideo?.File.Size ?? 0));
        Heading.Text = $"Export {items.Count:N0} item{(items.Count == 1 ? "" : "s")} ({Format.Bytes(bytes)})";
        _dest = settings.ExportFolder is { } f && Directory.Exists(f) ? f : null;
        DestText.Text = _dest ?? "Choose a folder";
        (settings.ExportNaming == ExportNaming.DatePrefix ? NameDate : NameOriginal).IsChecked = true;
        (settings.ExportLayout switch { ExportLayout.ByMonth => LayoutMonth, ExportLayout.ByYear => LayoutYear, _ => LayoutFlat }).IsChecked = true;
        Companions.IsChecked = settings.ExportCompanions;
        GoButton.IsEnabled = _dest != null;
    }

    private void Choose_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new Microsoft.Win32.OpenFolderDialog { Title = "Export to", InitialDirectory = _dest ?? Environment.GetFolderPath(Environment.SpecialFolder.MyPictures) };
        if (dlg.ShowDialog(this) != true) return;
        _dest = dlg.FolderName;
        DestText.Text = _dest;
        GoButton.IsEnabled = true;
    }

    private async void Go_Click(object sender, RoutedEventArgs e)
    {
        if (_done) { Process.Start(new ProcessStartInfo(_dest!) { UseShellExecute = true }); Close(); return; }
        if (_dest == null) return;

        var o = new Exporter.Options(_dest,
            NameDate.IsChecked == true ? ExportNaming.DatePrefix : ExportNaming.Original,
            LayoutMonth.IsChecked == true ? ExportLayout.ByMonth : LayoutYear.IsChecked == true ? ExportLayout.ByYear : ExportLayout.Flat,
            Companions.IsChecked == true);
        _settings.ExportFolder = o.Destination;
        _settings.ExportNaming = o.Naming;
        _settings.ExportLayout = o.Layout;
        _settings.ExportCompanions = o.IncludeCompanions;

        GoButton.IsEnabled = false;
        ProgressArea.Visibility = Visibility.Visible;
        _cts = new CancellationTokenSource();
        var progress = new Progress<(int Done, int Total, string Name)>(p =>
        {
            Bar.Width = p.Total == 0 ? 0 : (ActualWidth - 48) * p.Done / p.Total;
            ProgressText.Text = p.Name.Length > 0 ? $"{p.Done + 1:N0} of {p.Total:N0} — {p.Name}" : $"{p.Done:N0} of {p.Total:N0}";
        });
        try
        {
            var r = await Task.Run(() => Exporter.Run(_lib, _items, o, progress, _cts.Token));
            var msg = $"Done. {r.Copied:N0} copied ({Format.Bytes(r.Bytes)})";
            if (r.Skipped > 0) msg += $", {r.Skipped:N0} already there";
            if (r.Failed > 0) msg += $", {r.Failed:N0} failed:\n" + string.Join("\n", r.Errors);
            ProgressText.Text = msg;
            _done = true;
            GoButton.Content = "Open folder";
            GoButton.IsEnabled = true;
            CancelButton.Content = "Close";
        }
        catch (OperationCanceledException)
        {
            ProgressText.Text = "Cancelled.";
            GoButton.IsEnabled = true;
        }
    }

    private void Cancel_Click(object sender, RoutedEventArgs e)
    {
        if (_cts != null && !_done && !_cts.IsCancellationRequested) { _cts.Cancel(); return; }
        Close();
    }
}
