using System.IO;
using System.Windows;

namespace CameraRoll;

public partial class App : Application
{
    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        if (e.Args.Length > 0 && e.Args[0] == "--probe")
        {
            Probe.Run(e.Args.Length > 1 ? e.Args[1] : Path.Combine(Library.AppDir, "probe"));
            Shutdown();
            return;
        }
        // CameraRoll.exe "D:\Some\Folder" opens that folder straight away.
        var folder = e.Args.FirstOrDefault(a => !a.StartsWith("--") && Directory.Exists(a));
        new MainWindow(folder).Show();
    }
}
