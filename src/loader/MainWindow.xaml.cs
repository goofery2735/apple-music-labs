using System.Globalization;
using System.Diagnostics;
using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media.Animation;
using System.Windows.Media;
using System.Windows.Threading;

namespace AppleMusicLabs.Loader;

public partial class MainWindow : Window
{
    private static readonly string ProjectRoot = FindProjectRoot();

    private static string FindProjectRoot()
    {
        var starts = new List<string>();
        if (!string.IsNullOrEmpty(AppContext.BaseDirectory))
        {
            starts.Add(AppContext.BaseDirectory);
        }

        if (!string.IsNullOrEmpty(Environment.ProcessPath))
        {
            string? processDir = Path.GetDirectoryName(Environment.ProcessPath);
            if (!string.IsNullOrEmpty(processDir))
            {
                starts.Add(processDir);
            }
        }

        foreach (string start in starts)
        {
            DirectoryInfo? current = new DirectoryInfo(Path.GetFullPath(start));
            for (int depth = 0; depth < 8 && current is not null; depth++, current = current.Parent)
            {
                if (Directory.Exists(Path.Combine(current.FullName, "assets")) &&
                    Directory.Exists(Path.Combine(current.FullName, "dist")))
                {
                    return current.FullName;
                }
            }
        }

        return Path.TrimEndingDirectorySeparator(Path.GetFullPath(AppContext.BaseDirectory));
    }

    private readonly string _modePath;
    private readonly string _noEffectsPath;
    private readonly string _tunePath;
    private readonly string _displayPath;
    private readonly DispatcherTimer _speedWrite = new() { Interval = TimeSpan.FromMilliseconds(60) };
    private double _writtenSpeed = double.NaN;
    private bool _showPitch;

    // Notches on the speed slider. Speed and pitch move together, so a reference
    // pitch such as A = 432 Hz is the speed 432/440.
    private static readonly (double Ratio, string Name)[] SpeedPresets =
    {
        (375.0 / 440.0, "Daycore"),   // A = 375 Hz, about 0.85x
        (418.0 / 440.0, "418 Hz"),    // 0.95x
        (432.0 / 440.0, "432 Hz"),    // about 0.98x
        (1.0, "Normal"),
        (449.0 / 440.0, "449 Hz"),    // about 1.02x
        (462.0 / 440.0, "462 Hz"),    // 1.05x
        (505.0 / 440.0, "Nightcore"), // A = 505 Hz, about 1.15x
    };

    // Notches in the pitch view (A in Hz).
    // Roughly -0.15, -0.05, -0.02, 0, +0.02, +0.05, +0.15x, keeping the popular 432 Hz
    // and Daycore / Nightcore at 375 / 505 Hz.
    private static readonly double[] PitchNotches = { 375, 418, 432, 440, 449, 462, 505 };
    // The same seven steps in the Speed view, so switching views morphs each notch
    // into its twin (0.85x and 1.15x are Daycore / Nightcore exactly).
    private static readonly double[] SpeedNotches = { 375.0 / 440.0, 0.95, 0.98, 1.0, 1.02, 1.05, 505.0 / 440.0 };
    private static readonly string[] SpeedNotchLabels = { "0.85x", "0.95x", "0.98x", "1x", "1.02x", "1.05x", "1.15x" };
    private readonly string _chainDll;
    private readonly string _modesDll;
    private readonly DispatcherTimer _timer;
    private readonly Tray _tray;
    private bool _trayHintShown;
    private bool _quitting;

    private int _injectedPid = -1;
    private int _failedPid = -1;
    private bool _injecting;          // an injection runs on a worker thread
    private bool _engineChecked;      // the chain module's ready/failed answer was shown
    private DateTime _injectedAt;

    public MainWindow()
    {
        InitializeComponent();
        _ = Task.Run(LogTrim.Run); // keep the DLL logs from piling up (see LogTrim.cs)

        _modePath = Path.Combine(ProjectRoot, "assets", "modes", "mode.txt");
        _tunePath = Path.Combine(ProjectRoot, "assets", "modes", "tune.txt");
        _displayPath = Path.Combine(ProjectRoot, "assets", "modes", "display.txt");
        _reverbPath = Path.Combine(ProjectRoot, "assets", "modes", "reverb.txt");
        _noEffectsPath = Path.Combine(ProjectRoot, "assets", "modes", Flags.NoEffects);
        _chainDll = Path.Combine(ProjectRoot, "dist", "AppleMusicLabsChainProbe71.dll");
        _modesDll = Path.Combine(ProjectRoot, "dist", "AppleMusicLabsModesProbe19.dll");

        _timer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
        _timer.Tick += Watcher_Tick;

        _tray = new Tray(ShowFromTray, SpeedPresets, ratio => SpeedSlider.Value = ratio, Quit);
        PlayIntro();
    }

    private string _reverbPath = "";

    // Cards start hidden and spring in one after another (the "pop" preset).
    private async void PlayIntro()
    {
        Border[] panels = { StatusPanel, NowPlayingPanel, ModesPanel };
        var scales = new ScaleTransform[panels.Length];
        var shifts = new TranslateTransform[panels.Length];

        for (int i = 0; i < panels.Length; i++)
        {
            scales[i] = new ScaleTransform(0.94, 0.94);
            shifts[i] = new TranslateTransform(0, 30);
            panels[i].RenderTransformOrigin = new Point(0.5, 0.5);
            panels[i].RenderTransform = new TransformGroup { Children = { scales[i], shifts[i] } };
            panels[i].Opacity = 0;
        }

        for (int i = 0; i < panels.Length; i++)
        {
            int index = i;
            var spring = new Spring(0, Springs.Pop, v =>
            {
                panels[index].Opacity = Math.Clamp(v * 1.6, 0, 1);
                double scale = 0.94 + 0.06 * v;
                scales[index].ScaleX = scale;
                scales[index].ScaleY = scale;
                shifts[index].Y = 30 * (1 - v);
            });
            spring.To(1);
            await Task.Delay(70);
        }
    }

    // Background blobs coloured from the song's cover (AmbientField.cs) and the
    // Now Playing card, both fed by Windows' media controls (NowPlaying.cs). The
    // blobs run at 15 fps and stop while the window is hidden or minimized.
    private AmbientField? _ambient;
    private readonly NowPlaying _nowPlaying = new();
    private DispatcherTimer? _nowPlayingTimer;
    private bool _driftRunning;

    private void StartAmbientDrift()
    {
        _ambient ??= new AmbientField(Ambient, Ambient.Width, Ambient.Height);
        if (_nowPlayingTimer is null)
        {
            _nowPlaying.Changed += ShowNowPlaying;
            Marquee.Attach(TitleStrip, TrackTitle);
            Marquee.Attach(ArtistStrip, TrackArtist);
            Marquee.Attach(AlbumStrip, TrackAlbum);
            PrevButton.Click += () => _ = _nowPlaying.PreviousAsync();
            NextButton.Click += () => _ = _nowPlaying.NextAsync();
            PlayButton.Click += async () =>
            {
                // Flip the icon straight away so it feels instant, then always
                // put it back to what Windows really reports once the command is
                // done, so a refused command cannot leave it wrong.
                PlayButton.SetPlaying(!_nowPlaying.Playing);
                await _nowPlaying.PlayPauseAsync();
                PlayButton.SetPlaying(_nowPlaying.Playing);
            };
            _nowPlayingTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1.5) };
            _nowPlayingTimer.Tick += async (_, _) => await _nowPlaying.RefreshAsync();
            _ = _nowPlaying.RefreshAsync();
        }
        _nowPlayingTimer.Start();
        if (_driftRunning || !SystemParameters.ClientAreaAnimation) return;
        _driftRunning = true;
        _ambient.Start();
    }

    private void StopAmbientDrift()
    {
        _nowPlayingTimer?.Stop();
        if (!_driftRunning) return;
        _driftRunning = false;
        _ambient?.Stop();
    }

    private byte[]? _shownArt;

    private void ShowNowPlaying()
    {
        if (!_nowPlaying.Connected || _nowPlaying.Title.Length == 0)
        {
            TrackTitle.Text = "Nothing playing";
            TrackArtist.Text = "Play something in Apple Music";
            TrackAlbum.Text = "";
        }
        else
        {
            TrackTitle.Text = _nowPlaying.Title;
            TrackArtist.Text = _nowPlaying.Artist;
            TrackAlbum.Text = _nowPlaying.Album;
        }
        PlayButton.SetPlaying(_nowPlaying.Playing);
        byte[]? art = _nowPlaying.Artwork;
        if (ReferenceEquals(art, _shownArt)) return;
        _shownArt = art;
        ArtImage.Source = art is { Length: > 0 } ? DecodeArt(art) : null;
        _ambient?.SetArtwork(art);
    }

    private static ImageSource? DecodeArt(byte[] bytes)
    {
        try
        {
            var image = new System.Windows.Media.Imaging.BitmapImage();
            image.BeginInit();
            image.CacheOption = System.Windows.Media.Imaging.BitmapCacheOption.OnLoad;
            image.DecodePixelWidth = 160;
            image.StreamSource = new MemoryStream(bytes);
            image.EndInit();
            image.Freeze();
            return image;
        }
        catch (Exception error) when (error is NotSupportedException or FileFormatException or ArgumentException or System.Runtime.InteropServices.COMException)
        {
            return null;
        }
    }

    protected override void OnStateChanged(EventArgs e)
    {
        base.OnStateChanged(e);
        if (WindowState == WindowState.Minimized) StopAmbientDrift();
        else if (IsVisible) StartAmbientDrift();
    }


    private void Window_Loaded(object sender, RoutedEventArgs e)
    {
        if (!File.Exists(_chainDll) || !File.Exists(_modesDll) ||
            !Directory.Exists(Path.Combine(ProjectRoot, "assets", "modes")))
        {
            MessageBox.Show(
                "The Apple Music Labs files are incomplete.\n\n" +
                "Extract the whole ZIP to a normal folder (not Program Files), then " +
                "run AppleMusicLabs.Loader.exe from that folder.",
                "Apple Music Labs", MessageBoxButton.OK, MessageBoxImage.Warning);
        }

        StartAmbientDrift();
        LoadState();
        _timer.Start();
        Watcher_Tick(null!, EventArgs.Empty);

        if (App.StartInTray)
        {
            _trayHintShown = true;
            HideToTray();
        }
    }

    private void LoadState()
    {
        Directory.CreateDirectory(Path.GetDirectoryName(_modePath)!);

        // Speed and pitch are one control now. The old pitch-only tuning is retired:
        // its files are removed so the DLL's tuning stage stays off.
        SafeFile.Delete(_tunePath);

        SpeedSlider.Minimum = 0.70;
        SpeedSlider.Maximum = 1.30;
        SpeedSlider.SnapValue = 1.0;
        // Every value sits on a whole-Hz grid for A (1 Hz = 1/440 = 0.0023x), in both
        // views. Notches are points on that grid, not magnets: a magnet pulled the
        // value onto 432/440/444 from a few Hz away, which made it jump 4 to 6 Hz.
        SpeedSlider.SnapRadius = 1e-6; // steps (set per view in ApplyView) come from Quantize
        SpeedSlider.Value = ReadSpeed();
        SpeedSlider.ValueChanged += OnSpeedChanged;
        SpeedSlider.DragCompleted += () => WriteSpeed();
        _speedWrite.Tick += (_, _) => WriteSpeed();

        _showPitch = SafeFile.ReadText(_displayPath)?.Trim() == "pitch";
        DisplayToggle.Items = new[] { "Speed", "Pitch" };
        DisplayToggle.SelectedIndex = _showPitch ? 1 : 0;
        ApplyView();
        DisplayToggle.SelectionChanged += index =>
        {
            _showPitch = index == 1;
            SafeFile.WriteText(_displayPath, _showPitch ? "pitch" : "speed");
            ApplyView();
            UpdateSpeedLabel(SpeedSlider.Value, _showPitch ? 1 : -1);
        };
        UpdateSpeedLabel(SpeedSlider.Value);
        // Room: Off / Reverb / Extra, kept in reverb.txt as 0 / 2 / 1.
        var room = SafeFile.ReadText(_reverbPath)?.Trim() switch
        {
            "1" => RoomMode.Extra,
            "2" => RoomMode.Reverb,
            _ => RoomMode.Off,
        };
        RoomToggle.Items = new[] { "Off", "Reverb", "Extra" };
        RoomToggle.SelectedIndex = (int)room;
        RoomToggle.SelectionChanged += index => ApplyRoom((RoomMode)index, announce: true);
        // The chain DLL still contains the old Width / Spread / Pan / Clarity / Punch
        // stages. Their switches are gone, so this flag keeps all five off for good.
        WriteOffFlag(_noEffectsPath, on: false);
        ApplyRoom(room, announce: false);
    }

    private void Watcher_Tick(object? sender, EventArgs e)
    {
        if (App.NoInject)
        {
            SetStatus("UI preview mode", "Injection disabled (--no-inject)", false);
            return;
        }

        Process[] processes = Process.GetProcessesByName("AMPLibraryAgent");
        int pid = processes.Length > 0 ? processes[0].Id : -1;
        foreach (Process p in processes)
        {
            p.Dispose();
        }

        if (pid < 0)
        {
            _injectedPid = -1;
            SetStatus("Waiting for Apple Music",
                "Start Apple Music and the loader will inject.",
                false);
            return;
        }

        if (pid == _injectedPid)
        {
            CheckEngine(pid);
            return;
        }
        // Injection already failed in this Apple Music process: do not retry every
        // second (the module that did load would just be loaded again and again).
        if (pid == _failedPid)
        {
            return;
        }
        if (_injecting)
        {
            return;
        }

        // An older build still loaded in the same process would process the audio a
        // second time (double pitch shift, double convolution). Refuse to stack on it.
        string? stale = FindStaleModule(pid);
        if (stale is not null)
        {
            _injectedPid = -1;
            SetStatus("Restart Apple Music to finish updating",
                $"PID {pid} still has an old module loaded: {stale}",
                false);
            return;
        }

        // Loading can take a moment (up to 15 s per module worst case), so it runs
        // off the window's thread: the loader never freezes while it waits.
        _injecting = true;
        SetStatus("Starting audio engine", $"PID {pid}  |  loading the Labs modules", false);
        string chainDll = _chainDll, modesDll = _modesDll;
        System.Threading.Tasks.Task.Run(() =>
        {
            bool chain = Injector.Inject(pid, chainDll);
            bool modes = Injector.Inject(pid, modesDll);
            Dispatcher.BeginInvoke(() =>
            {
                _injecting = false;
                if (chain && modes)
                {
                    _injectedPid = pid;
                    _injectedAt = DateTime.UtcNow;
                    _engineChecked = false;
                    CheckEngine(pid);
                }
                else
                {
                    _injectedPid = -1;
                    _failedPid = pid; // retried once Apple Music restarts (new PID)
                    string which = !chain && !modes ? "both modules" : !chain ? "the chain module" : "the modes module";
                    SetStatus("Injection failed",
                        $"PID {pid}  |  could not load {which}; try running the loader as administrator",
                        false);
                }
            });
        });
    }

    // "Injected" only once the chain module says its audio hook is live (loaded is
    // not enough: its setup can still fail afterwards, e.g. a missing room filter).
    private void CheckEngine(int pid)
    {
        if (_engineChecked) return;
        int state = Injector.EngineState(pid);
        if (state > 0)
        {
            _engineChecked = true;
            SetStatus("Injected into playback engine",
                $"PID {pid}  |  audio engine running, chain and modes modules loaded",
                true);
        }
        else if (state < 0)
        {
            _engineChecked = true;
            SetStatus("Audio engine problem",
                $"PID {pid}  |  {Injector.LastStartFailure() ?? "setup failed"} (Labs effects are off)",
                false);
        }
        else if (DateTime.UtcNow - _injectedAt > TimeSpan.FromSeconds(20))
        {
            _engineChecked = true;
            SetStatus("Audio engine problem",
                $"PID {pid}  |  the chain module never reported in (older build, or it is stuck)",
                false);
        }
        else
        {
            SetStatus("Starting audio engine", $"PID {pid}  |  modules loaded, waiting for the audio hook", false);
        }
    }

    private static bool SamePath(string? a, string b) =>
        a is not null && string.Equals(Path.GetFullPath(a), Path.GetFullPath(b), StringComparison.OrdinalIgnoreCase);

    private string? FindStaleModule(int pid)
    {
        try
        {
            using Process target = Process.GetProcessById(pid);
            foreach (ProcessModule module in target.Modules)
            {
                // The full path: a copy of Labs in another folder uses the same names, but reads
                // its own switches, so this window would control nothing.
                string name = module.ModuleName;
                if (name.StartsWith("AppleMusicLabs", StringComparison.OrdinalIgnoreCase) &&
                    !SamePath(module.FileName, _chainDll) && !SamePath(module.FileName, _modesDll))
                {
                    return module.FileName ?? name;
                }
            }
        }
        catch (Exception error) when (error is System.ComponentModel.Win32Exception or InvalidOperationException or ArgumentException)
        {
            // Module list unavailable (process exited or access denied); inject as before.
        }

        return null;
    }

    private void SetStatus(string text, string detail, bool ok)
    {
        // One short word next to the dot; the full status and details on hover.
        string shortText = text switch
        {
            "Injected into playback engine" => "Injected",
            "Waiting for Apple Music" => "Waiting",
            "Injection failed" => "Failed",
            "Starting audio engine" => "Starting",
            "Audio engine problem" => "Problem",
            "Restart Apple Music to finish updating" => "Restart needed",
            "UI preview mode" => "Preview",
            _ => text,
        };
        StatusText.Text = shortText;
        PidText.Text = detail;
        PidText.Visibility = Visibility.Collapsed;
        string tip = string.IsNullOrEmpty(detail) ? text : text + "\n" + detail;
        StatusPopupText.Text = tip;
        StatusDot.Fill = new SolidColorBrush(ok
            ? Color.FromRgb(0x30, 0xD1, 0x58)
            : Color.FromRgb(0xFF, 0x9F, 0x0A));
    }

    // Own hover card instead of a ToolTip: tooltips never appeared for the user here.
    // Fades and drops in (220 ms ease-out), fades back up and out (150 ms).
    private void StatusHover_MouseEnter(object sender, System.Windows.Input.MouseEventArgs e)
    {
        if (string.IsNullOrEmpty(StatusPopupText.Text)) return;
        StatusPopup.IsOpen = true;
        AnimateStatusCard(true);
    }

    private void StatusHover_MouseLeave(object sender, System.Windows.Input.MouseEventArgs e) =>
        AnimateStatusCard(false);

    private void AnimateStatusCard(bool show)
    {
        var time = TimeSpan.FromMilliseconds(show ? 220 : 150);
        System.Windows.Media.Animation.IEasingFunction ease = show
            ? new System.Windows.Media.Animation.CubicEase { EasingMode = System.Windows.Media.Animation.EasingMode.EaseOut }
            : new System.Windows.Media.Animation.CubicEase { EasingMode = System.Windows.Media.Animation.EasingMode.EaseIn };
        System.Windows.Media.Animation.DoubleAnimation To(double value) =>
            new(value, time) { EasingFunction = ease };

        var fade = To(show ? 1 : 0);
        if (!show)
            fade.Completed += (_, _) => { if (!StatusHover.IsMouseOver) StatusPopup.IsOpen = false; };
        StatusCard.BeginAnimation(OpacityProperty, fade);
        StatusCardShift.BeginAnimation(TranslateTransform.YProperty, To(show ? 0 : -6));
        StatusCardScale.BeginAnimation(ScaleTransform.ScaleXProperty, To(show ? 1 : 0.96));
        StatusCardScale.BeginAnimation(ScaleTransform.ScaleYProperty, To(show ? 1 : 0.96));
    }

    // mode.txt holds the speed as a ratio ("0.981818"); the DLLs also still accept
    // the older "nightcore" / "daycore" / "off".
    private double ReadSpeed()
    {
        string? raw = SafeFile.ReadText(_modePath);
        if (raw is null) return 1.0;
        string text = raw.Trim().ToLowerInvariant();
        // Same values the native modules use for these old words (they showed
        // 1.15x / 0.85x here while the audio played 1.25x / 0.85x).
        if (text.Contains("night")) return 550.0 / 440.0; // 1.25x
        if (text.Contains("day")) return 374.0 / 440.0;   // 0.85x
        if (double.TryParse(text, NumberStyles.Float, CultureInfo.InvariantCulture, out double ratio) &&
            ratio >= SpeedSlider.Minimum && ratio <= SpeedSlider.Maximum)
        {
            // The file has six decimals: put a whole-Hz value back exactly on the grid, and leave
            // the others (0.98x and friends, from the Speed view) as they were saved.
            double onGrid = Math.Round(ratio * 440) / 440;
            return Math.Abs(ratio - onGrid) < 2e-6 ? onGrid : ratio;
        }
        return 1.0;
    }

    private void OnSpeedChanged(double ratio)
    {
        UpdateSpeedLabel(ratio);
        // Coalesce drag updates: the DLLs poll every 100 to 500 ms anyway.
        if (!_speedWrite.IsEnabled) _speedWrite.Start();
    }

    private static string? PresetName(double ratio) =>
        SpeedPresets.FirstOrDefault(p => Math.Abs(p.Ratio - ratio) < 1e-6).Name;

    private static string Semitones(double ratio)
    {
        double st = 12 * Math.Log2(ratio);
        if (Math.Abs(st) < 0.005) return "0 semitones";
        return (st > 0 ? "+" : "\u2212") + Math.Abs(st).ToString("0.00", CultureInfo.InvariantCulture) + " semitones";
    }

    private static string SpeedText(double ratio) =>
        ratio.ToString("0.00", CultureInfo.InvariantCulture) + "x";

    private static string PitchText(double ratio) =>
        Math.Round(440 * ratio).ToString("0", CultureInfo.InvariantCulture) + " Hz";

    // Slider scale for both views: each notch gets its own stretch of rail so the
    // close ones (432, 440, 449) are as easy to hit as the far ones. Piecewise linear in Hz
    // between the notches, so it maps both ways exactly.
    private static readonly (double Hz, double At)[] PitchScale =
    {
        (0.70 * 440, 0.0), (375, 0.10), (418, 0.26), (432, 0.38), (440, 0.5),
        (449, 0.62), (462, 0.74), (505, 0.90), (1.30 * 440, 1.0),
    };

    private static double PitchToFraction(double ratio) => Piecewise(ratio * 440, p => p.Hz, p => p.At);

    private static double PitchFromFraction(double fraction) => Piecewise(fraction, p => p.At, p => p.Hz) / 440;

    private static double Piecewise(double x, Func<(double Hz, double At), double> from,
        Func<(double Hz, double At), double> to)
    {
        for (int i = 1; i < PitchScale.Length; i++)
        {
            if (x <= from(PitchScale[i]) || i == PitchScale.Length - 1)
            {
                var a = PitchScale[i - 1];
                var b = PitchScale[i];
                double t = (x - from(a)) / (from(b) - from(a));
                return to(a) + Math.Clamp(t, 0, 1) * (to(b) - to(a));
            }
        }
        return to(PitchScale[^1]);
    }

    // Each view has its own notches: speeds (Daycore, normal, Nightcore) or pitches
    // (A = 432, 440, 444 Hz). The 432/444 labels sit either side of 440's notch.
    private void ApplyView()
    {
        if (_showPitch)
        {
            SpeedSlider.SetTicks(PitchNotches.Select(hz => hz / 440).ToArray(),
                PitchNotches.Select(hz => hz.ToString("0", CultureInfo.InvariantCulture)).ToArray(), null);
            SpeedSlider.SetScale(PitchToFraction, PitchFromFraction);
            // Pitch view moves in whole Hz.
            SpeedSlider.Quantize = ratio => Math.Round(ratio * 440) / 440;
            SpeedSlider.Step = 1.0 / 440;      // arrow keys and wheel: 1 Hz
            SpeedSlider.BigStep = 10.0 / 440;  // Shift + arrow: 10 Hz
            SpeedSlider.WheelStep = 1.0 / 440;
        }
        else
        {
            SpeedSlider.SetTicks(SpeedNotches, SpeedNotchLabels, null);
            // Same stretched scale as the Pitch view, so the close notches have room.
            SpeedSlider.SetScale(PitchToFraction, PitchFromFraction);
            // Speed view moves in 0.01x.
            // 0.85x and 1.15x land exactly on Daycore (375 Hz) and Nightcore (505 Hz).
            SpeedSlider.Quantize = ratio =>
            {
                double q = Math.Round(ratio * 100) / 100;
                if (Math.Abs(q - 0.85) < 1e-9) return 375.0 / 440.0;
                if (Math.Abs(q - 1.15) < 1e-9) return 505.0 / 440.0;
                return q;
            };
            SpeedSlider.Step = 0.01;
            SpeedSlider.BigStep = 0.05;
            SpeedSlider.WheelStep = 0.01;
        }
    }

    // The speed part of the detail line (" · 0.95x"), shown in the Pitch view only.
    // It slides in from the right while its width grows from nothing, which pushes
    // the rest of the line left; leaving, it shrinks away and the rest slides back.
    private readonly TranslateTransform _speedPartShift = new();
    private Spring? _speedPartSpring;

    // The preset name in front of the detail line. Leaving a preset, the old name
    // shrinks to nothing and fades (so the line slides over instead of jumping);
    // landing on one, the name grows in from nothing. Name to another name swaps.
    private readonly TranslateTransform _namePartShift = new();
    private Spring? _namePartSpring;

    private void ShowNamePart(string? text)
    {
        NamePartText.RenderTransform = _namePartShift;
        bool animate = IsLoaded;
        _namePartSpring ??= new Spring(0, Springs.Pop, v =>
        {
            NamePartText.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
            double full = NamePartText.DesiredSize.Width;
            bool settled = _namePartSpring is { Velocity: 0 } sp && v == sp.Target;
            NamePart.Width = settled && v == 1 ? double.NaN : Math.Max(0, full * v);
            NamePartText.Opacity = Math.Clamp(v, 0, 1);
            _namePartShift.X = -(1 - Math.Clamp(v, 0, 1)) * 10;
        });
        if (text is not null)
        {
            NamePartText.Text = text; // the old text stays while it shrinks away
            if (animate) _namePartSpring.To(1); else _namePartSpring.Jump(1);
        }
        else if (animate) _namePartSpring.To(0);
        else _namePartSpring.Jump(0);
        if (!animate) NamePart.Width = text is null ? 0 : double.NaN;
    }

    private void ShowSpeedPart(bool show, bool animate)
    {
        SpeedPartText.RenderTransform = _speedPartShift;
        _speedPartSpring ??= new Spring(0, Springs.Pop, v =>
        {
            SpeedPartText.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
            double full = SpeedPartText.DesiredSize.Width;
            bool settled = _speedPartSpring is { Velocity: 0 } sp && v == sp.Target;
            SpeedPart.Width = settled && v == 1 ? double.NaN : Math.Max(0, full * v);
            SpeedPartText.Opacity = Math.Clamp(v, 0, 1);
            _speedPartShift.X = (1 - Math.Clamp(v, 0, 1)) * 16;
        });
        if (animate) _speedPartSpring.To(show ? 1 : 0);
        else _speedPartSpring.Jump(show ? 1 : 0);
    }

    // Speed view: "0.85x" with the preset name / semitones beside it. Pitch view: the
    // A it puts you at ("432 Hz") with the name, semitones and the speed beside it.
    // The big number's digits are wheels: each one spins straight to its new digit
    // (also when switching between Speed and Pitch).
    private void UpdateSpeedLabel(double ratio, int viewSwitch = 0)
    {
        string? name = PresetName(ratio);
        string semis = Semitones(ratio);
        SpeedValue.SetText(_showPitch ? PitchText(ratio) : SpeedText(ratio));
        // In the Pitch view a Hz preset name would just repeat the big number.
        bool showName = name is not null && !(_showPitch && name.EndsWith(" Hz", StringComparison.Ordinal));
        ShowNamePart(showName ? name + "  \u00b7  " : null);
        SpeedDetail.Text = semis;
        SpeedPartText.Text = "  \u00b7  " + SpeedText(ratio);
        ShowSpeedPart(_showPitch, animate: viewSwitch != 0);
        if (_speedPartSpring is { Value: 1, Velocity: 0 } && _showPitch) SpeedPart.Width = double.NaN;
        _tray.SetSpeed(ratio, name is null ? SpeedText(ratio) : $"{name} ({SpeedText(ratio)})");
    }

    private void WriteSpeed()
    {
        _speedWrite.Stop();
        double ratio = SpeedSlider.Value;
        if (ratio == _writtenSpeed) return;
        if (!SafeFile.WriteText(_modePath, ratio.ToString("0.000000", CultureInfo.InvariantCulture)))
        {
            if (FooterText is not null) FooterText.Text = "Could not save the speed (is the folder writable?).";
            return; // _writtenSpeed unchanged, so the next change tries again
        }
        _writtenSpeed = ratio;
        if (FooterText is not null)
        {
            string? name = PresetName(ratio);
            FooterText.Text = Math.Abs(ratio - 1) < 1e-9
                ? "Normal speed and pitch."
                : $"Speed {SpeedText(ratio)}, A = {PitchText(ratio)}" + (name is null ? "." : $" ({name}).");
        }
    }

    // Room selector index. Reverb is the Extra room turned down (REVERB_SOFT in chain_probe.cpp).
    private enum RoomMode { Off = 0, Reverb = 1, Extra = 2 }

    private void ApplyRoom(RoomMode room, bool announce)
    {
        bool saved = SafeFile.WriteText(_reverbPath, room switch
        {
            RoomMode.Extra => "1",
            RoomMode.Reverb => "2",
            _ => "0",
        });
        if (announce && FooterText is not null)
            FooterText.Text = !saved ? "Could not save the room (is the folder writable?)." : room switch
            {
                RoomMode.Off => "Room off.",
                RoomMode.Reverb => "Reverb on.",
                _ => "Extra reverb on.",
            };
    }

    // Switch files: present = off (on == false), read live by the chain DLL.
    private static bool WriteOffFlag(string path, bool on) =>
        on ? SafeFile.Delete(path) : SafeFile.WriteText(path, string.Empty);

    private void Window_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        if (e.ButtonState == MouseButtonState.Pressed)
        {
            DragMove();
        }
    }

    private void Close_Click(object sender, RoutedEventArgs e) => Quit();

    private void Hide_Click(object sender, RoutedEventArgs e) => HideToTray();

    // Hidden, the loader keeps watching Apple Music and re-injects after it restarts.
    private void HideToTray()
    {
        _tray.Visible = true;
        StopAmbientDrift();
        Hide();
        if (!_trayHintShown)
        {
            _trayHintShown = true;
            _tray.Notify("Still running in the tray. Click the icon to open it again.");
        }
    }

    private void ShowFromTray()
    {
        Show();
        WindowState = WindowState.Normal;
        StartAmbientDrift();
        Activate();
        _tray.Visible = false;
    }

    private void Quit()
    {
        _quitting = true;
        Close();
    }

    protected override void OnClosing(System.ComponentModel.CancelEventArgs e)
    {
        // Alt+F4 and other close requests tuck the window away instead of quitting.
        if (!_quitting)
        {
            e.Cancel = true;
            HideToTray();
            return;
        }
        base.OnClosing(e);
    }

    protected override void OnClosed(EventArgs e)
    {
        _timer.Stop();
        _tray.Dispose();
        base.OnClosed(e);
        System.Windows.Application.Current.Shutdown();
    }
}
