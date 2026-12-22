using System.Windows;

namespace AppleMusicLabs.Loader;

public partial class App : Application
{
    // Launch with --no-inject to work on the UI without touching Apple Music.
    public static bool NoInject { get; private set; }

    // Launch with --tray to start hidden in the notification area.
    public static bool StartInTray { get; private set; }

    // Two loaders at once both inject and both rewrite mode.txt / profile.txt,
    // so only the first one stays. (--no-inject UI previews are exempt.)
    private static System.Threading.Mutex? _singleInstance;

    protected override void OnStartup(StartupEventArgs e)
    {
        Display.Init(); // animations at the screen's refresh rate
        NoInject = e.Args.Contains("--no-inject");
        StartInTray = e.Args.Contains("--tray");

        if (!NoInject)
        {
            _singleInstance = new System.Threading.Mutex(true, IpcNames.LoaderMutex, out bool first);
            if (!first)
            {
                if (!StartInTray)
                {
                    MessageBox.Show("Apple Music Labs is already running. Look for its icon in the tray.",
                        "Apple Music Labs", MessageBoxButton.OK, MessageBoxImage.Information);
                }
                // StartupUri would still open MainWindow after Shutdown(), so leave hard.
                Environment.Exit(0);
                return;
            }
        }

        // Last line of defence: an unexpected error in a click handler shows a
        // message instead of closing the loader (and leaving the tray icon behind).
        DispatcherUnhandledException += (_, args) =>
        {
            args.Handled = true;
            MessageBox.Show("Something went wrong, but the loader is still running:\n\n" + args.Exception.Message,
                "Apple Music Labs", MessageBoxButton.OK, MessageBoxImage.Warning);
        };

        PressMotion.Attach();
        base.OnStartup(e);
    }
}
