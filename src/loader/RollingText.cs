using System.Globalization;
using System.Windows;
using System.Windows.Media;

namespace AppleMusicLabs.Loader;

// Readout for the speed ("1.00x") or pitch ("432 Hz") where every digit is its own
// wheel. When the text changes, each digit spins straight from its old value to its
// new one on a spring (375 -> 440: the 3 rolls up to 4, the 7 down to 4, the 5 down
// to 0), with a little motion blur while it moves. Switching between speed and
// pitch does the same for the digits, which also slide to their new places, while
// the rest (".", "x", " Hz") fades across.
public sealed class RollingText : FrameworkElement
{
    private sealed class Wheel
    {
        public required Spring Value;   // the digit shown, 0..9, continuous while spinning
        public double XFrom, XTo;       // slides from XFrom to XTo as the morph runs
        public bool Leaving;            // fades out with the morph (old text had more digits)
    }

    private readonly List<Wheel> _wheels = new();
    private readonly List<(char C, double X)> _oldDecor = new();
    private readonly List<(char C, double X)> _newDecor = new();
    private readonly Spring _morph;     // 0..1 while digits slide / decorations swap
    private string _text = "";
    private double _oldWidth;
    private readonly Dictionary<char, FormattedText> _glyphs = new();
    private double _cachedPpd;

    public double FontSize { get; set; } = 22;
    public FontWeight FontWeight { get; set; } = FontWeights.SemiBold;
    public Brush Foreground { get; set; } = Brushes.White;

    public RollingText()
    {
        _morph = new Spring(1, Springs.Snappy, v =>
        {
            InvalidateVisual();
            if (v == 1) InvalidateMeasure();
        }, 0.002);
        ClipToBounds = true;
    }

    public string Text => _text;

    public void SetText(string text)
    {
        if (text == _text) return;
        bool animate = IsLoaded && ActualWidth > 0;
        string old = _text;
        _oldWidth = MeasureWidth(old);

        // Where each character of the new and old text sits.
        var newDigits = new List<(int D, double X)>();
        var oldDigits = new List<(int D, double X)>();
        _newDecor.Clear();
        var oldDecor = new List<(char C, double X)>();
        Layout(text, newDigits, _newDecor);
        Layout(old, oldDigits, oldDecor);
        bool layoutChanged = old.Length != text.Length || !SameDecor(oldDecor, _newDecor);

        // Current on-screen x of each wheel (it may be mid-slide).
        double m = Math.Clamp(_morph.Value, 0, 1);
        _wheels.RemoveAll(w => w.Leaving);
        for (int i = 0; i < newDigits.Count; i++)
        {
            var (digit, x) = newDigits[i];
            if (i < _wheels.Count)
            {
                Wheel w = _wheels[i];
                w.XFrom = w.XFrom + (w.XTo - w.XFrom) * m;
                w.XTo = x;
                if (animate) w.Value.To(digit);
                else w.Value.Jump(digit);
            }
            else
            {
                var spring = new Spring(digit, Springs.Snappy, _ => InvalidateVisual(), 0.002);
                _wheels.Add(new Wheel { Value = spring, XFrom = x, XTo = x });
            }
        }
        for (int i = newDigits.Count; i < _wheels.Count; i++)
        {
            Wheel w = _wheels[i];
            w.XFrom = w.XFrom + (w.XTo - w.XFrom) * m;
            w.XTo = w.XFrom;
            w.Leaving = true;
        }

        if (layoutChanged)
        {
            _oldDecor.Clear();
            _oldDecor.AddRange(oldDecor);
            if (animate && old.Length > 0) { _morph.Jump(0); _morph.To(1); }
            else _morph.Jump(1);
        }
        else
        {
            foreach (Wheel w in _wheels) w.XFrom = w.XTo;
        }

        _text = text;
        InvalidateMeasure();
        InvalidateVisual();
    }

    private static bool SameDecor(List<(char C, double X)> a, List<(char C, double X)> b)
    {
        if (a.Count != b.Count) return false;
        for (int i = 0; i < a.Count; i++)
        {
            if (a[i].C != b[i].C || Math.Abs(a[i].X - b[i].X) > 0.01) return false;
        }
        return true;
    }

    private void Layout(string s, List<(int D, double X)> digits, List<(char C, double X)> decor)
    {
        double x = 0;
        foreach (char c in s)
        {
            if (c is >= '0' and <= '9') digits.Add((c - '0', x));
            else decor.Add((c, x));
            x += Advance(c);
        }
    }

    private FormattedText Glyph(char c)
    {
        double ppd = VisualTreeHelper.GetDpi(this).PixelsPerDip;
        if (ppd != _cachedPpd) { _glyphs.Clear(); _cachedPpd = ppd; }
        if (!_glyphs.TryGetValue(c, out var ft))
        {
            ft = new FormattedText(c.ToString(), CultureInfo.CurrentUICulture, FlowDirection.LeftToRight,
                new Typeface(new FontFamily("Segoe UI Variable Text, Segoe UI"), FontStyles.Normal, FontWeight, FontStretches.Normal),
                FontSize, Foreground, ppd);
            _glyphs[c] = ft;
        }
        return ft;
    }

    // A space on its own measures too wide next to digits; use a narrower gap.
    private double Advance(char c) => c == ' ' ? FontSize * 0.26 : Glyph(c).WidthIncludingTrailingWhitespace;

    private double MeasureWidth(string s)
    {
        double w = 0;
        foreach (char c in s) w += Advance(c);
        return w;
    }

    protected override Size MeasureOverride(Size availableSize)
    {
        double w = MeasureWidth(_text);
        if (_morph.Value < 1) w = Math.Max(w, _oldWidth);
        return new Size(w, Glyph('0').Height);
    }

    protected override void OnRender(DrawingContext dc)
    {
        double h = Math.Max(1, ActualHeight);
        double m = _morph.Value;
        double mc = Math.Clamp(m, 0, 1);

        // Decorations: the old ones fade out where they were, the new ones fade in.
        if (mc < 1)
        {
            dc.PushOpacity(Math.Clamp(1 - mc * 1.6, 0, 1));
            foreach (var (c, x) in _oldDecor) dc.DrawText(Glyph(c), new Point(x, 0));
            dc.Pop();
            dc.PushOpacity(Math.Clamp((mc - 0.25) / 0.75, 0, 1));
            foreach (var (c, x) in _newDecor) dc.DrawText(Glyph(c), new Point(x, 0));
            dc.Pop();
        }
        else
        {
            foreach (var (c, x) in _newDecor) dc.DrawText(Glyph(c), new Point(x, 0));
        }

        foreach (Wheel w in _wheels)
        {
            double x = w.XFrom + (w.XTo - w.XFrom) * m;
            double alpha = w.Leaving ? Math.Clamp(1 - mc * 1.6, 0, 1) : 1;
            if (alpha <= 0.01) continue;
            dc.PushOpacity(alpha);
            DrawWheel(dc, w.Value.Value, w.Value.Velocity, x, h);
            dc.Pop();
        }
    }

    // value: the wheel position (4.3 = 30% of the way from 4 to 5). velocity: digits
    // per second, used for a short vertical motion blur while it spins.
    private void DrawWheel(DrawingContext dc, double value, double velocity, double x, double h)
    {
        value = Math.Clamp(value, -0.49, 9.49);
        double smear = Math.Min(h * 0.9, Math.Abs(velocity) * h / 60.0); // ~one frame of travel
        int samples = smear > 1.5 ? 5 : 1;
        for (int s = 0; s < samples; s++)
        {
            double offset = samples == 1 ? 0 : (s / (double)(samples - 1) - 0.5) * smear;
            double v = value + offset / h * Math.Sign(velocity);
            int lo = (int)Math.Floor(v);
            double f = v - lo;
            double weight = samples == 1 ? 1 : 1.0 / samples * 1.35;
            DrawDigit(dc, lo, x, -f * h, (1 - f) * weight);
            DrawDigit(dc, lo + 1, x, (1 - f) * h, f * weight);
        }
    }

    private void DrawDigit(DrawingContext dc, int digit, double x, double y, double opacity)
    {
        if (digit < 0 || digit > 9 || opacity <= 0.01) return;
        dc.PushOpacity(Math.Clamp(opacity, 0, 1));
        dc.DrawText(Glyph((char)('0' + digit)), new Point(x, y));
        dc.Pop();
    }
}
