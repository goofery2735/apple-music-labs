using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using System.Windows.Threading;

namespace AppleMusicLabs.Loader;

// The coloured background, ported from apple-music-remote's ambient field (the
// same one amripper uses): five soft blobs that drift around their home spots,
// get the odd random nudge and breathe a little. Their colours come from the
// current song's cover (k-means, five clusters, darkened so white text stays
// readable) and cross-fade over 1.7 s when the song changes; a bigger share of
// the cover means a bigger, stronger blob.
//
// Runs at 15 fps: this window is transparent, so WPF draws it on the CPU, and the
// blobs move a few pixels a second, so more frames would only cost power. While
// the colours cross-fade to a new cover it redraws every screen frame (at the
// screen's refresh rate) so the fade is smooth.
internal sealed class AmbientField
{
    private const int Count = 5;
    private const double Fps = 15;
    private static readonly double[] HomeX = { 0.24, 0.76, 0.16, 0.84, 0.50 };
    private static readonly double[] HomeY = { 0.10, 0.88, 0.34, 0.68, 0.50 };
    private static readonly string[] DefaultHex = { "#8f1a2e", "#47101b", "#6a2a18", "#20202a", "#3e0c17" };
    private static readonly double[] DefaultWeights = { 0.42, 0.24, 0.15, 0.11, 0.08 };

    private sealed class Blob
    {
        public double X, Y, Vx, Vy, HomeX, HomeY, Sc = 1, ScV, CurW = 300, CurO = 0.5;
        public DateTime NextKick;
        public required Ellipse Shape;
        public required GradientStop[] Stops;
    }

    private readonly Canvas _canvas;
    private readonly double _w, _h;
    private readonly Blob[] _blobs = new Blob[Count];
    private readonly GradientStop[] _base;
    private readonly DispatcherTimer _timer;
    private readonly Random _rng = new();
    private DateTime _last = DateTime.Now;

    private (double H, double S, double L)[] _cur, _from, _to;
    private double[] _weights, _wFrom, _wTo;
    private DateTime _paletteStart = DateTime.MinValue;
    private const double PaletteSeconds = 1.7;

    public AmbientField(Canvas canvas, double width, double height)
    {
        _canvas = canvas;
        _w = width;
        _h = height;
        _cur = DefaultHex.Select(HexToHsl).ToArray();
        _from = _cur.ToArray();
        _to = _cur.ToArray();
        _weights = DefaultWeights.ToArray();
        _wFrom = _weights.ToArray();
        _wTo = _weights.ToArray();

        // Base wash under the blobs.
        _base = new[] { new GradientStop(Colors.Transparent, 0), new GradientStop(Colors.Transparent, 0.52), new GradientStop(Colors.Transparent, 1) };
        var baseRect = new Rectangle
        {
            Width = width,
            Height = height,
            Fill = new LinearGradientBrush(new GradientStopCollection(_base), new Point(0, 0), new Point(1, 1)),
        };
        canvas.Children.Add(baseRect);

        for (int i = 0; i < Count; i++)
        {
            var stops = new[]
            {
                new GradientStop(Colors.Transparent, 0), new GradientStop(Colors.Transparent, 0.42),
                new GradientStop(Colors.Transparent, 0.72), new GradientStop(Colors.Transparent, 1),
            };
            var shape = new Ellipse { Fill = new RadialGradientBrush(new GradientStopCollection(stops)) };
            canvas.Children.Add(shape);
            double hx = width * HomeX[i], hy = height * HomeY[i];
            _blobs[i] = new Blob
            {
                Shape = shape,
                Stops = stops,
                HomeX = hx,
                HomeY = hy,
                X = hx + (_rng.NextDouble() - 0.5) * width * 0.06,
                Y = hy + (_rng.NextDouble() - 0.5) * height * 0.05,
                Vx = (_rng.NextDouble() - 0.5) * 24,
                Vy = (_rng.NextDouble() - 0.5) * 24,
                ScV = (_rng.NextDouble() - 0.5) * 0.06,
                NextKick = DateTime.Now.AddMilliseconds(_rng.NextDouble() * 2600),
            };
        }

        _timer = new DispatcherTimer(DispatcherPriority.Render) { Interval = TimeSpan.FromSeconds(1 / Fps) };
        _timer.Tick += (_, _) => Tick();
        Tick();
    }

    public void Start()
    {
        _last = DateTime.Now;
        _timer.Start();
    }

    public void Stop()
    {
        _timer.Stop();
        if (_fast)
        {
            _fast = false;
            CompositionTarget.Rendering -= OnFrame;
        }
    }

    private bool _fast;

    private void OnFrame(object? sender, EventArgs e) => Tick();

    // Cover image bytes (any format WPF can decode), or null for the default colours.
    public void SetArtwork(byte[]? image)
    {
        (double H, double S, double L)[] colors;
        double[] weights;
        var palette = image is { Length: > 0 } ? PaletteFrom(image) : null;
        if (palette is { } p)
        {
            colors = p.Colors;
            weights = p.Weights;
        }
        else
        {
            colors = DefaultHex.Select(HexToHsl).ToArray();
            weights = DefaultWeights.ToArray();
        }
        _from = _cur.ToArray();
        _wFrom = _weights.ToArray();
        _to = colors;
        _wTo = weights;
        _paletteStart = DateTime.Now;
        // While the colours cross-fade, redraw every screen frame (at the screen's
        // refresh rate) instead of 15 times a second, which looked choppy; back to
        // the 15 fps timer once it has finished.
        if (_timer.IsEnabled && !_fast)
        {
            _fast = true;
            CompositionTarget.Rendering += OnFrame;
        }
        if (!_timer.IsEnabled) Tick();
    }

    private void Tick()
    {
        DateTime now = DateTime.Now;
        double dt = Math.Clamp((now - _last).TotalSeconds, 0, 0.2);
        _last = now;

        // Palette cross-fade (ease-out cubic).
        double raw = _paletteStart == DateTime.MinValue ? 1 : Math.Clamp((now - _paletteStart).TotalSeconds / PaletteSeconds, 0, 1);
        double t = 1 - Math.Pow(1 - raw, 3);
        if (raw >= 1 && _fast)
        {
            _fast = false;
            CompositionTarget.Rendering -= OnFrame;
        }
        for (int i = 0; i < Count; i++)
        {
            _cur[i] = raw >= 1 ? _to[i] : LerpHsl(_from[i], _to[i], t);
            _weights[i] = _wFrom[i] + (_wTo[i] - _wFrom[i]) * t;
        }
        double maxW = Math.Max(1e-6, _weights.Max());
        double maxDim = Math.Max(_w, _h);

        _base[0].Color = ToColor(_cur[0], 0.48);
        _base[1].Color = ToColor(_cur[2], 0.42);
        _base[2].Color = ToColor(_cur[1], 0.50);

        for (int i = 0; i < Count; i++)
        {
            Blob b = _blobs[i];
            Step(b, i, dt, now);
            double strength = Math.Clamp(_weights[i] / maxW, 0, 1);
            double targetW = maxDim * (0.55 + 0.50 * Math.Pow(strength, 1.2));
            double targetO = 0.65 + 0.32 * Math.Pow(strength, 1.1);
            double k = 1 - Math.Exp(-dt * 3.0);
            b.CurW += (targetW - b.CurW) * k;
            b.CurO += (targetO - b.CurO) * k;

            // No "screen" blending in WPF, so the blobs are a bit softer than the remote's.
            double o = b.CurO * 0.78;
            b.Stops[0].Color = ToColor(_cur[i], Math.Clamp(0.92 * o, 0, 1));
            b.Stops[1].Color = ToColor(_cur[i], Math.Clamp(0.58 * o, 0, 1));
            b.Stops[2].Color = ToColor(_cur[i], Math.Clamp(0.22 * o, 0, 1));
            b.Stops[3].Color = ToColor(_cur[i], 0);
            double size = b.CurW * b.Sc;
            b.Shape.Width = size;
            b.Shape.Height = size;
            Canvas.SetLeft(b.Shape, b.X - size / 2);
            Canvas.SetTop(b.Shape, b.Y - size / 2);
        }
    }

    // Drift: random kicks, a little jitter, a pull back home, a slow vertical sway,
    // drag, a speed cap, breathing scale, and soft bounces at the edges.
    private void Step(Blob b, int index, double dt, DateTime now)
    {
        if (now >= b.NextKick)
        {
            double a = _rng.NextDouble() * Math.PI * 2;
            double kick = 10 + _rng.NextDouble() * 30;
            b.Vx += Math.Cos(a) * kick;
            b.Vy += Math.Sin(a) * kick;
            b.ScV += (_rng.NextDouble() - 0.5) * 0.05;
            b.NextKick = now.AddMilliseconds(900 + _rng.NextDouble() * 3600);
        }
        b.Vx += (_rng.NextDouble() - 0.5) * 15 * dt;
        b.Vy += (_rng.NextDouble() - 0.5) * 15 * dt;
        b.Vx += (b.HomeX - b.X) * 0.018 * dt;
        b.Vy += (b.HomeY - b.Y) * 0.024 * dt;
        b.Vy += Math.Sin(Environment.TickCount64 * 0.00013 + index * 1.7) * 3.5 * dt;
        double drag = Math.Max(0, 1 - 0.42 * dt);
        b.Vx *= drag;
        b.Vy *= drag;
        double speed = Math.Sqrt(b.Vx * b.Vx + b.Vy * b.Vy);
        if (speed > 40) { b.Vx *= 40 / speed; b.Vy *= 40 / speed; }
        b.X += b.Vx * dt;
        b.Y += b.Vy * dt;
        b.Sc += b.ScV * dt;
        if (b.Sc > 1.12) { b.Sc = 1.12; b.ScV = -Math.Abs(b.ScV); }
        if (b.Sc < 0.9) { b.Sc = 0.9; b.ScV = Math.Abs(b.ScV); }
        double mx = b.CurW * 0.34, my = b.CurW * 0.34;
        if (b.X < -mx) { b.X = -mx; b.Vx = Math.Abs(b.Vx) * 0.8; }
        if (b.X > _w + mx) { b.X = _w + mx; b.Vx = -Math.Abs(b.Vx) * 0.8; }
        if (b.Y < -my) { b.Y = -my; b.Vy = Math.Abs(b.Vy) * 0.8; }
        if (b.Y > _h + my) { b.Y = _h + my; b.Vy = -Math.Abs(b.Vy) * 0.8; }
    }

    // ---- Palette from the cover -------------------------------------------------

    private static ((double H, double S, double L)[] Colors, double[] Weights)? PaletteFrom(byte[] image)
    {
        int w, h;
        byte[] data;
        try
        {
            var frame = BitmapDecoder.Create(new MemoryStream(image), BitmapCreateOptions.None, BitmapCacheOption.OnLoad).Frames[0];
            const int size = 32;
            var small = new TransformedBitmap(frame, new ScaleTransform(size / (double)frame.PixelWidth, size / (double)frame.PixelHeight));
            var bgra = new FormatConvertedBitmap(small, PixelFormats.Bgra32, null, 0);
            w = bgra.PixelWidth; h = bgra.PixelHeight;
            data = new byte[w * h * 4];
            bgra.CopyPixels(data, w * 4, 0);
        }
        catch (Exception error) when (error is NotSupportedException or FileFormatException or ArgumentException or System.Runtime.InteropServices.COMException)
        {
            return null;
        }
        var pixels = new List<double[]>(w * h);
        for (int i = 0; i < data.Length; i += 4)
        {
            if (data[i + 3] < 128) continue;
            pixels.Add(new double[] { data[i + 2], data[i + 1], data[i] });
        }
        if (pixels.Count == 0) return null;
        var (centroids, counts) = KMeans(pixels, Count);
        int total = Math.Max(1, counts.Sum());
        var order = Enumerable.Range(0, centroids.Count).OrderByDescending(i => counts[i]).ToArray();
        var colors = order.Select(i => Field(centroids[i])).ToList();
        var weights = order.Select(i => counts[i] / (double)total).ToList();
        while (colors.Count < Count) { colors.Add(colors[colors.Count % Math.Max(1, colors.Count)]); weights.Add(0.05); }
        return (colors.Take(Count).ToArray(), weights.Take(Count).ToArray());
    }

    // k-means++ seeding, 12 rounds, fixed seed so the same cover gives the same colours.
    private static (List<double[]> Centroids, int[] Counts) KMeans(List<double[]> px, int k)
    {
        var rng = new Random(7);
        k = Math.Min(k, px.Count);
        var cents = new List<double[]> { (double[])px[rng.Next(px.Count)].Clone() };
        while (cents.Count < k)
        {
            var d2 = new double[px.Count];
            double sum = 0;
            for (int i = 0; i < px.Count; i++)
            {
                double best = double.MaxValue;
                foreach (var c in cents) best = Math.Min(best, Dist2(px[i], c));
                d2[i] = best;
                sum += best;
            }
            if (sum < 1e-6) { cents.Add((double[])px[rng.Next(px.Count)].Clone()); continue; }
            double pick = rng.NextDouble() * sum;
            int idx = 0;
            for (; idx < px.Count - 1; idx++) { pick -= d2[idx]; if (pick <= 0) break; }
            cents.Add((double[])px[idx].Clone());
        }
        var counts = new int[k];
        for (int iter = 0; iter < 12; iter++)
        {
            var sums = new double[k, 4];
            foreach (var p in px)
            {
                int best = 0;
                double bd = double.MaxValue;
                for (int j = 0; j < k; j++)
                {
                    double d = Dist2(p, cents[j]);
                    if (d < bd) { bd = d; best = j; }
                }
                sums[best, 0] += p[0]; sums[best, 1] += p[1]; sums[best, 2] += p[2]; sums[best, 3]++;
            }
            for (int j = 0; j < k; j++)
            {
                if (sums[j, 3] <= 0) continue;
                cents[j] = new[] { sums[j, 0] / sums[j, 3], sums[j, 1] / sums[j, 3], sums[j, 2] / sums[j, 3] };
                counts[j] = (int)sums[j, 3];
            }
        }
        return (cents, counts);
    }

    private static double Dist2(double[] a, double[] b)
    {
        double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
        return dx * dx + dy * dy + dz * dz;
    }

    // Dark enough for off-white text on any cover, but keeps the cover's colour.
    private static (double H, double S, double L) Field(double[] rgb)
    {
        var (h, s, l) = RgbToHsl(rgb[0], rgb[1], rgb[2]);
        if (s < 0.12) { s = 0.07; l = Math.Clamp(l * 0.5, 0.14, 0.3); }
        else { s = Math.Clamp(s * 1.05, 0.42, 0.84); l = Math.Clamp(l * 0.62, 0.2, 0.44); }
        return (h, s, l);
    }

    // ---- Colour helpers ---------------------------------------------------------

    private static (double H, double S, double L) RgbToHsl(double r, double g, double b)
    {
        r /= 255; g /= 255; b /= 255;
        double max = Math.Max(r, Math.Max(g, b)), min = Math.Min(r, Math.Min(g, b));
        double l = (max + min) / 2, d = max - min, h = 0, s = 0;
        if (d > 0.0001)
        {
            s = d / (1 - Math.Abs(2 * l - 1));
            if (max == r) h = ((g - b) / d) % 6;
            else if (max == g) h = (b - r) / d + 2;
            else h = (r - g) / d + 4;
            h *= 60;
            if (h < 0) h += 360;
        }
        return (h, Math.Clamp(s, 0, 1), l);
    }

    private static (double H, double S, double L) HexToHsl(string hex)
    {
        int n = Convert.ToInt32(hex.TrimStart('#'), 16);
        return RgbToHsl((n >> 16) & 255, (n >> 8) & 255, n & 255);
    }

    private static (double H, double S, double L) LerpHsl((double H, double S, double L) a, (double H, double S, double L) b, double t)
    {
        double dh = b.H - a.H;
        if (dh > 180) dh -= 360;
        if (dh < -180) dh += 360;
        return ((a.H + dh * t + 360) % 360, a.S + (b.S - a.S) * t, a.L + (b.L - a.L) * t);
    }

    private static Color ToColor((double H, double S, double L) c, double alpha)
    {
        double h = c.H / 360, s = c.S, l = c.L;
        double q = l < 0.5 ? l * (1 + s) : l + s - l * s;
        double p = 2 * l - q;
        double Hue(double t)
        {
            if (t < 0) t += 1;
            if (t > 1) t -= 1;
            if (t < 1.0 / 6) return p + (q - p) * 6 * t;
            if (t < 0.5) return q;
            if (t < 2.0 / 3) return p + (q - p) * (2.0 / 3 - t) * 6;
            return p;
        }
        double r = s == 0 ? l : Hue(h + 1.0 / 3), g = s == 0 ? l : Hue(h), bl = s == 0 ? l : Hue(h - 1.0 / 3);
        return Color.FromArgb((byte)Math.Round(Math.Clamp(alpha, 0, 1) * 255),
            (byte)Math.Round(r * 255), (byte)Math.Round(g * 255), (byte)Math.Round(bl * 255));
    }
}
