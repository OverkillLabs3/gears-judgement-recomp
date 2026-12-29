using System.IO;
using System.Windows;

namespace GameLauncher;

public partial class App : Application
{
    protected override void OnStartup(StartupEventArgs e)
    {
        DispatcherUnhandledException += (_, args) =>
        {
            var root = Path.GetDirectoryName(Environment.ProcessPath)!;
            try { Directory.CreateDirectory(Path.Combine(root, "logs")); File.WriteAllText(Path.Combine(root, "logs", "launcher-error.txt"), args.Exception.ToString()); } catch (Exception) { }
            MessageBox.Show(args.Exception.Message, "Launcher", MessageBoxButton.OK, MessageBoxImage.Warning);
            args.Handled = true;
            if (MainWindow is not { IsLoaded: true }) Shutdown(1);
        };
        base.OnStartup(e);
    }
}
