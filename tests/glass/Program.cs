using System.Reflection;
using System.IO;
using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Markup;
using System.Windows.Media;
using AppleMusicLabs.Loader;

internal static class Program
{
    [STAThread]
    static int Main(string[] args)
    {
        string root = Path.GetFullPath(args[0]), folder = Path.GetFullPath(args[1]);
        Directory.CreateDirectory(folder);
        // The loader's switch file names (Flags.cs) must match what the chain DLL polls.
        var flagsType = typeof(App).Assembly.GetType("AppleMusicLabs.Loader.Flags")!;
        var loaderFlags = ((string[])flagsType.GetField("All")!.GetValue(null)!).OrderBy(f => f).ToArray();
        string chainSource = File.ReadAllText(Path.Combine(root, "src", "native", "chain_probe.cpp"));
        var chainFlags = Regex.Matches(chainSource, @"RootPath\(\w+, MAX_PATH, L""[^""]*\\\\(\w+\.flag)""\)")
            .Select(m => m.Groups[1].Value).Distinct().OrderBy(f => f).ToArray();
        if (!loaderFlags.SequenceEqual(chainFlags))
        {
            Console.Error.WriteLine($"Flag names differ: loader [{string.Join(", ", loaderFlags)}] chain [{string.Join(", ", chainFlags)}]");
            return 1;
        }
        Console.WriteLine($"PASS: Loader and chain DLL agree on {loaderFlags.Length} switch file names.");
        var app = new Application { ShutdownMode = ShutdownMode.OnExplicitShutdown };
        try
        {
            string resources = File.ReadAllText(Path.Combine(root, "src", "loader", "App.xaml"));
            resources = resources[(resources.IndexOf("<Application.Resources>") + "<Application.Resources>".Length)..resources.IndexOf("</Application.Resources>")];
            app.Resources = (ResourceDictionary)XamlReader.Parse(
                "<ResourceDictionary xmlns=\"http://schemas.microsoft.com/winfx/2006/xaml/presentation\" xmlns:x=\"http://schemas.microsoft.com/winfx/2006/xaml\" xmlns:local=\"clr-namespace:AppleMusicLabs.Loader;assembly=AppleMusicLabs.Loader\">" + resources + "</ResourceDictionary>");
            GlassChecks.Run(folder);
            // Parse only the real layout. No loader startup, tray, audio hooks or settings writes.
            string xaml = File.ReadAllText(Path.Combine(root, "src", "loader", "MainWindow.xaml"));
            xaml = Regex.Replace(xaml, "x:Class=\"[^\"]+\"", "");
            xaml = Regex.Replace(xaml, "(?:Loaded|MouseLeftButtonDown|MouseEnter|MouseLeave|Click|Checked|Unchecked|SelectionChanged)=\"[^\"]+\"", "");
            xaml = xaml.Replace("clr-namespace:AppleMusicLabs.Loader", "clr-namespace:AppleMusicLabs.Loader;assembly=AppleMusicLabs.Loader")
                .Replace("pack://application:,,,/app.ico", "pack://application:,,,/AppleMusicLabs.Loader;component/app.ico");
            var window = (Window)XamlReader.Parse(xaml);
            var ambient = (Canvas)window.FindName("Ambient");
            _ = Activator.CreateInstance(typeof(App).Assembly.GetType("AppleMusicLabs.Loader.AmbientField")!,
                BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic, null, new object[] { ambient, 578.0, 514.0 }, null);
            var slider = (GlassSlider)window.FindName("SpeedSlider");
            slider.Minimum = 0.7; slider.Maximum = 1.3; slider.SnapValue = 1; slider.Value = 1;
            slider.Ticks = new[] { 0.85, 0.95, 0.98, 1.0, 1.02, 1.05, 1.15 };
            slider.TickLabels = new[] { "0.85x", "0.95x", "0.98x", "1x", "1.02x", "1.05x", "1.15x" };
            ((RollingText)window.FindName("SpeedValue")).SetText("1.00x");
            var rootVisual = (FrameworkElement)window.Content;
            GlassChecks.Save(GlassChecks.Render(rootVisual, 578, 514), Path.Combine(folder, "labs.png"));
            if (GlassChecks.Lenses(rootVisual) < 4) throw new Exception("Missing control backdrop sources");
            foreach (string name in new[] { "StatusPanel", "ModesPanel" })
                if (((Border)window.FindName(name)).Background is not SolidColorBrush { Color.A: 0 }) throw new Exception("Tile still visible: " + name);
            if (window.FindName("NowPlayingFrost") is not FrostedTile { Effect: null, ActualHeight: > 60 }) throw new Exception("Now Playing frost is missing");
            var toggle = (GlassSegmented)window.FindName("DisplayToggle");
            int WhiteRows(System.Windows.Media.Imaging.BitmapSource bitmap)
            {
                var origin = toggle.TranslatePoint(new Point(0, 0), rootVisual);
                var data = GlassChecks.Pixels(bitmap);
                return Enumerable.Range(3, 26).Count(y => Enumerable.Range(20, 40).Any(x => {
                    int p = (((int)origin.Y + y) * bitmap.PixelWidth + (int)origin.X + x) * 4;
                    return data[p] > 245 && data[p + 1] > 245 && data[p + 2] > 245;
                }));
            }
            int restingRows = WhiteRows(GlassChecks.Render(rootVisual, 578, 514));
            var scale = typeof(GlassSegmented).GetField("_scale", BindingFlags.Instance | BindingFlags.NonPublic)!.GetValue(toggle)!;
            scale.GetType().GetMethod("Jump")!.Invoke(scale, new object[] { 1.3 });
            var pressed = GlassChecks.Render(rootVisual, 578, 514);
            int pressedRows = WhiteRows(pressed);
            if (restingRows < 6 || pressedRows > 14 || Math.Abs(restingRows - pressedRows) > 1)
                throw new Exception($"Capsule labels changed height or stayed dim: rest={restingRows}, pressed={pressedRows}");
            GlassChecks.Save(pressed, Path.Combine(folder, "labs-capsule-pressed.png"));
            Console.WriteLine($"PASS: Capsule labels stay white and keep their height while pressed ({restingRows}/{pressedRows}px).");
            // Exercise the pressed slider lens and moving segment without desktop input.
            typeof(GlassSlider).GetField("_swell", BindingFlags.Instance | BindingFlags.NonPublic)!.GetValue(slider)!
                .GetType().GetMethod("Jump")!.Invoke(typeof(GlassSlider).GetField("_swell", BindingFlags.Instance | BindingFlags.NonPublic)!.GetValue(slider), new object[] { 1.0 });
            GlassChecks.Save(GlassChecks.Render(rootVisual, 578, 514), Path.Combine(folder, "labs-slider.png"));
            if (window.IsVisible) throw new Exception("Test window became visible");
            Console.WriteLine("PASS: Labs Now Playing frost, remaining open sections and pressed slider render without a visible window or playback changes.");
            app.Shutdown(); return 0;
        }
        catch (Exception error) { Console.Error.WriteLine(error); app.Shutdown(); return 1; }
    }
}
