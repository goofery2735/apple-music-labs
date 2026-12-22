using System.Linq;
using System.Globalization;
using System.Windows;
using System.Windows.Input;
using System.Windows.Media;

namespace AppleMusicLabs.Loader;

// The comet slider from apple-music-remote (client/app.js CometSlider), redrawn
// with WPF primitives. The head tracks the mouse and the tail chases it on a
// tight spring, so a fast drag smears the thumb into a comet. While held, the
// thumb swells into a clear glass lens over the real background and rail;
// on release it lands with a jelly wobble. The same inward edge profile as
// the remote runs in a WPF pixel shader, with no blur or colour fringes.
//
// Extras: every value in Ticks is a detent. Dragged near one, the thumb glides onto
// it on a spring and wobbles as it catches; the wheel and arrow keys stop on each
// one they cross. Values follow Quantize when set (else Decimals). Double-click (or
// Home) resets to SnapValue. TickLabels, when set, are drawn under their detents,
// and clicking a label jumps to it. Only the rail strip and the labels take clicks.
public sealed class GlassSlider : GlassControl
{
    private const double CometMax = 46;
    private const double Base = 18;        // thumb height and resting width
    private const double RailHeight = 4;

    private static readonly Color Paper = Color.FromRgb(0xF4, 0xF1, 0xEC);
    private static readonly Brush RailBrush = Freeze(new SolidColorBrush(Color.FromArgb(0x33, 0xF4, 0xF1, 0xEC)));
    private static readonly Brush FillBrush = Freeze(new SolidColorBrush(Paper));
    private static readonly Brush ThumbBrush = Freeze(new SolidColorBrush(Paper));
    private static readonly Brush TickBrush = Freeze(new SolidColorBrush(Color.FromArgb(0x80, 0xF4, 0xF1, 0xEC)));
    private static readonly Brush TickLabelBrush = Freeze(new SolidColorBrush(Color.FromRgb(0x9A, 0x9A, 0xA3)));
    private static readonly Brush LensBody = Freeze(new SolidColorBrush(Color.FromArgb(0x1F, 0xFF, 0xFF, 0xFF)));
    private static readonly Pen LensRim = Freeze(new Pen(Freeze(new LinearGradientBrush(
        new GradientStopCollection
        {
            new(Color.FromArgb(0xE6, 0xFF, 0xFF, 0xFF), 0.0),
            new(Color.FromArgb(0x40, 0xFF, 0xFF, 0xFF), 0.45),
            new(Color.FromArgb(0x26, 0xFF, 0xFF, 0xFF), 0.7),
            new(Color.FromArgb(0x8C, 0xFF, 0xFF, 0xFF), 1.0),
        }, new Point(0, 0), new Point(1, 1))), 1.2));
    private static readonly Brush LensSheen = Freeze(new LinearGradientBrush(
        Color.FromArgb(0x59, 0xFF, 0xFF, 0xFF), Color.FromArgb(0x00, 0xFF, 0xFF, 0xFF), 90));

    public static readonly DependencyProperty ValueProperty = DependencyProperty.Register(
        nameof(Value), typeof(double), typeof(GlassSlider),
        new FrameworkPropertyMetadata(1.0, FrameworkPropertyMetadataOptions.BindsTwoWayByDefault,
            (d, e) => ((GlassSlider)d).OnValueChanged((double)e.OldValue, (double)e.NewValue)));

    public double Value
    {
        get => (double)GetValue(ValueProperty);
        set => SetValue(ValueProperty, value);
    }

    public double Minimum { get; set; } = 0.70;    // speed ratio
    public double Maximum { get; set; } = 1.30;
    public double SnapValue { get; set; } = 1.0;    // reset value
    public double SnapRadius { get; set; } = 1e-6;  // in value units
    public double Step { get; set; } = 0.1;         // arrow keys and drag grid
    public double BigStep { get; set; } = 1.0;      // Shift + arrow
    public double WheelStep { get; set; } = 0.5;
    public int Decimals { get; set; } = 1;
    // Puts every value on a grid (e.g. whole Hz). Used for drags, keys and the wheel.
    public Func<double, double>? Quantize { get; set; }

    private double Snap(double value) => Quantize?.Invoke(value) ?? Math.Round(value, Decimals);
    public double[] Ticks { get; set; } = { 432, 440 };
    private string[]? _tickLabels;
    public string[]? TickLabels
    {
        get => _tickLabels;
        set { _tickLabels = value; InvalidateVisual(); }
    }
    // Per label: -1 = text ends at its tick, 0 = centred on it, 1 = starts at it.
    // Lets labels of close detents sit side by side.
    public int[]? TickLabelAlign { get; set; }

    // Changes the detents (and their labels) in one go, e.g. for another view. The
    // old set fades out where it was while the new one fades in.
    private (double[] Ticks, string[]? Labels, int[]? Align, Func<double, double>? Scale)? _oldTicks;
    private Spring? _tickFade;

    public void SetTicks(double[] ticks, string[]? labels, int[]? align)
    {
        if (ActualWidth > 0)
        {
            _oldTicks = (Ticks, _tickLabels, TickLabelAlign, _toFraction);
            _tickFade ??= new Spring(1, Springs.Pop, _ => InvalidateVisual());
            _tickFade.Jump(0);
            _tickFade.To(1);
        }
        Ticks = ticks;
        _tickLabels = labels;
        TickLabelAlign = align;
        InvalidateVisual();
    }

    public event Action<double>? ValueChanged;
    public event Action? DragCompleted;

    private readonly Spring _head;  // where the thumb is drawn; glides into detents
    private readonly Spring _tail;
    private readonly Spring _swell;
    private readonly Spring _jelly;
    private bool _pressed;
    private bool _glide;             // the next value change animates instead of following the pointer
    private double _snappedTo = double.NaN; // detent the drag is resting on
    private readonly List<(Rect Box, double Value)> _labelBoxes = new();

    private const double RailHitHalf = 11; // rail strip that takes clicks: centre +/- this

    public GlassSlider()
    {
        Focusable = true;
        FocusVisualStyle = null; // no dotted keyboard-focus box
        Cursor = Cursors.Hand;
        Height = 36;
        SnapsToDevicePixels = false;
        _head = new Spring(0, Springs.Snappy, _ => InvalidateVisual(), 0.04);
        _tail = new Spring(0, Springs.Tail, _ => InvalidateVisual(), 0.04);
        _swell = new Spring(0, Springs.SliderPress, _ => InvalidateVisual());
        _jelly = new Spring(1, Springs.Jelly, _ => InvalidateVisual());
    }

    private static T Freeze<T>(T f) where T : Freezable
    {
        f.Freeze();
        return f;
    }

    // Optional non-linear scale: value -> 0..1 position along the rail, and back.
    // Without it the rail is linear from Minimum to Maximum.
    private Func<double, double>? _toFraction;
    private Func<double, double>? _fromFraction;

    // Switches the scale; the thumb glides to its place on the new one.
    public void SetScale(Func<double, double>? toFraction, Func<double, double>? fromFraction)
    {
        _toFraction = toFraction;
        _fromFraction = fromFraction;
        if (ActualWidth > 0)
        {
            _head.To(Head);
            _tail.To(Head);
        }
        InvalidateVisual();
    }

    private double FractionOf(double value) =>
        Math.Clamp(_toFraction?.Invoke(value) ?? (value - Minimum) / (Maximum - Minimum), 0, 1);

    private double ValueOf(double fraction) =>
        _fromFraction?.Invoke(fraction) ?? Minimum + fraction * (Maximum - Minimum);

    private double Fraction => FractionOf(Value);

    private double Head => Fraction * Math.Max(0, ActualWidth - Base) + Base / 2;

    private void OnValueChanged(double oldValue, double newValue)
    {
        // Before the first layout there is no head to move yet, but the change
        // still counts (a tray speed pick must still be saved).
        if (ActualWidth > 0) MoveHead();
        ValueChanged?.Invoke(newValue);
    }

    // Pointer x during a drag (NaN otherwise). The value itself moves in steps
    // (Quantize), but the thumb follows the pointer pixel for pixel so a drag stays
    // smooth; it only lines up with the stepped value when let go or on a detent.
    private double _pointerX = double.NaN;

    private double HeadTarget =>
        _pressed && double.IsNaN(_snappedTo) && !double.IsNaN(_pointerX)
            ? Math.Clamp(_pointerX, Base / 2, Math.Max(Base / 2, ActualWidth - Base / 2))
            : Head;

    private void MoveHead()
    {
        // A plain drag follows the pointer exactly. Snapping onto or off a detent,
        // keys, wheel, double-click and outside changes glide there on a spring; a
        // drag keeps gliding until it has caught up with the pointer.
        double target = HeadTarget;
        bool settled = Math.Abs(_head.Value - _head.Target) < 0.5;
        if (_pressed && !_glide && settled) _head.Jump(target);
        else _head.To(target);
        _glide = false;
        if (_pressed || Math.Abs(_tail.Target - target) >= 40) _tail.To(target);
        else _tail.Jump(target);
        InvalidateVisual();
    }

    protected override void OnRenderSizeChanged(SizeChangedInfo sizeInfo)
    {
        base.OnRenderSizeChanged(sizeInfo);
        _head.Jump(Head);
        _tail.Jump(Head);
    }

    // Clicks only land on the rail strip and on the labels under it; the rest of
    // the control's box lets them through. A drag in progress keeps the pointer.
    protected override HitTestResult? HitTestCore(PointHitTestParameters hit)
    {
        Point p = hit.HitPoint;
        if (IsMouseCaptured) return new PointHitTestResult(this, p);
        double cy = ActualHeight / 2;
        bool onRail = p.X >= 0 && p.X <= ActualWidth && Math.Abs(p.Y - cy) <= RailHitHalf;
        bool onLabel = _labelBoxes.Any(l => l.Box.Contains(p));
        return onRail || onLabel ? new PointHitTestResult(this, p) : null;
    }

    // The detent a value is close enough to snap onto. Close neighbours share the
    // space between them, so each one stays reachable.
    private double DetentNear(double value)
    {
        double best = double.NaN;
        double bestGap = double.MaxValue;
        foreach (double t in Ticks)
        {
            double radius = SnapRadius;
            foreach (double other in Ticks)
            {
                if (other != t) radius = Math.Min(radius, Math.Abs(other - t) / 2);
            }
            double gap = Math.Abs(value - t);
            if (gap <= radius && gap < bestGap) { best = t; bestGap = gap; }
        }
        return best;
    }

    private double ValueAt(double x)
    {
        double usable = Math.Max(1, ActualWidth - Base);
        double f = Math.Clamp((x - Base / 2) / usable, 0, 1);
        double exact = ValueOf(f);
        exact = Snap(exact);
        double detent = DetentNear(exact);
        if (!double.IsNaN(detent) && !detent.Equals(_snappedTo))
        {
            _jelly.From(1.10).To(1, null, Springs.Jelly); // the detent "catches"
        }
        if (!detent.Equals(_snappedTo)) _glide = true; // caught by (or let go of) a detent
        _snappedTo = detent;
        if (!double.IsNaN(detent)) return detent;
        return exact;
    }

    protected override void OnMouseLeftButtonDown(MouseButtonEventArgs e)
    {
        base.OnMouseLeftButtonDown(e);
        Focus();
        if (e.ClickCount == 2)
        {
            _glide = true;
            Value = SnapValue;
            _jelly.From(1.3).To(1, -3, Springs.Jelly);
            DragCompleted?.Invoke();
            e.Handled = true;
            return;
        }
        Point at = e.GetPosition(this);
        foreach (var (box, value) in _labelBoxes)
        {
            if (!box.Contains(at)) continue;
            _glide = true;
            Value = value;
            _jelly.From(1.25).To(1, -2, Springs.Jelly);
            DragCompleted?.Invoke();
            e.Handled = true;
            return;
        }
        CaptureMouse();
        BeginDrag(e.GetPosition(this).X);
        e.Handled = true;
    }

    protected override void OnMouseMove(MouseEventArgs e)
    {
        base.OnMouseMove(e);
        if (_pressed) DragTo(e.GetPosition(this).X);
    }

    // Drag steps, separate from the mouse plumbing so they can be driven directly.
    internal void BeginDrag(double x)
    {
        _pressed = true;
        _snappedTo = DetentNear(Value);
        if (Math.Abs(_snappedTo - Value) > 1e-9) _snappedTo = double.NaN;
        _swell.To(1, null, Springs.SliderPress);
        DragTo(x);
    }

    internal void DragTo(double x)
    {
        _pointerX = x;
        double before = Value;
        Value = ValueAt(x);
        if (Value.Equals(before) && ActualWidth > 0) MoveHead(); // same step, thumb still moves
    }

    internal void EndDrag()
    {
        if (!_pressed) return;
        _pressed = false;
        _pointerX = double.NaN;
        // No bounce on the way out: oscillating around zero would strobe the lens.
        _swell.To(0, null, Springs.Dismiss);
        _head.To(Head);
        _tail.To(Head);
        // Letting go hands the shape back to a small thumb that lands with a wobble.
        _jelly.From(1.42).To(1, -3, Springs.Jelly);
        DragCompleted?.Invoke();
    }

    protected override void OnMouseLeftButtonUp(MouseButtonEventArgs e)
    {
        base.OnMouseLeftButtonUp(e);
        if (!_pressed) return;
        ReleaseMouseCapture();
    }

    protected override void OnLostMouseCapture(MouseEventArgs e)
    {
        base.OnLostMouseCapture(e);
        EndDrag();
    }

    protected override void OnMouseWheel(MouseWheelEventArgs e)
    {
        base.OnMouseWheel(e);
        Nudge(e.Delta > 0 ? WheelStep : -WheelStep);
        e.Handled = true;
    }

    protected override void OnKeyDown(KeyEventArgs e)
    {
        base.OnKeyDown(e);
        double step = Keyboard.Modifiers.HasFlag(ModifierKeys.Shift) ? BigStep : Step;
        if (e.Key is Key.Left or Key.Down) { Nudge(-step); e.Handled = true; }
        else if (e.Key is Key.Right or Key.Up) { Nudge(step); e.Handled = true; }
        else if (e.Key is Key.Home or Key.Back or Key.Delete) { _glide = true; Value = SnapValue; DragCompleted?.Invoke(); e.Handled = true; }
    }

    private void Nudge(double delta)
    {
        double v = Snap(Math.Clamp(Value + delta, Minimum, Maximum));
        // Crossing a detent stops on it once (the nearest one crossed).
        double stop = double.NaN;
        foreach (double t in Ticks)
        {
            bool crossed = delta > 0 ? (t > Value + 1e-9 && t <= v + 1e-9) : (t < Value - 1e-9 && t >= v - 1e-9);
            if (crossed && (double.IsNaN(stop) || Math.Abs(t - Value) < Math.Abs(stop - Value))) stop = t;
        }
        if (!double.IsNaN(stop))
        {
            v = stop;
            _jelly.From(1.10).To(1, null, Springs.Jelly);
        }
        _glide = true;
        Value = v;
        DragCompleted?.Invoke();
    }

    protected override void OnRender(DrawingContext unused)
    {
        using var dc = OpenScene();
        double w = ActualWidth;
        double h = ActualHeight;
        if (w <= 0) return;
        double cy = h / 2;

        double head = _head.Value;
        double lag = head - _tail.Value;
        double comet = Math.Clamp(lag, -CometMax, CometMax);
        double swell = Math.Clamp(_swell.Value, -0.2, 1.2);
        double width = Base + Math.Abs(comet);
        double left = head - Base / 2 - Math.Max(0, comet);
        double squash = 1 + swell * 0.16 - Math.Min(0.2, Math.Abs(comet) / 200);
        double jelly = Math.Max(0.3, _jelly.Value);

        // Detent ticks under the rail, with their labels below when given. On a view
        // change each old notch travels along the rail to its partner in the new set
        // (same index: 0.85x -> 432 Hz, 1x -> 440 Hz, 1.15x -> 444 Hz) while its label
        // morphs from the old text into the new. Sets of different sizes cross-fade.
        _labelBoxes.Clear();
        double p = _tickFade is null ? 1 : _tickFade.Value; // may overshoot a little: springy
        Func<double, double> newAt = v => FractionOf(v) * (w - Base) + Base / 2;
        if (_oldTicks is { } old && Math.Abs(p - 1) > 0.002)
        {
            Func<double, double> oldAt = v => Math.Clamp(
                old.Scale?.Invoke(v) ?? (v - Minimum) / (Maximum - Minimum), 0, 1) * (w - Base) + Base / 2;
            if (old.Ticks.Length == Ticks.Length)
            {
                double fade = Math.Clamp(p, 0, 1);
                for (int i = 0; i < Ticks.Length; i++)
                {
                    double x = oldAt(old.Ticks[i]) + (newAt(Ticks[i]) - oldAt(old.Ticks[i])) * p;
                    dc.DrawEllipse(TickBrush, null, new Point(x, cy + 9), 1.3, 1.3);
                    DrawTickLabel(dc, old.Labels, old.Align, i, x, cy, w, 1 - fade, double.NaN);
                    DrawTickLabel(dc, _tickLabels, TickLabelAlign, i, x, cy, w, fade, double.NaN);
                }
            }
            else
            {
                // Different sizes: the outermost notches morph into each other (first
                // to first, last to last); the extra inner ones come out of (or merge
                // into) the inner notch of the other set nearest in value, e.g. 1x.
                double fade = Math.Clamp(p, 0, 1);
                static int Partner(double[] set, int i, double[] other)
                {
                    if (i == 0) return 0;
                    if (i == set.Length - 1) return other.Length - 1;
                    if (other.Length <= 2) return other.Length / 2;
                    int best = 1;
                    for (int k = 2; k < other.Length - 1; k++)
                        if (Math.Abs(other[k] - set[i]) < Math.Abs(other[best] - set[i])) best = k;
                    return best;
                }
                for (int i = 0; i < old.Ticks.Length && Ticks.Length > 0; i++)
                {
                    double from = oldAt(old.Ticks[i]);
                    double x = from + (newAt(Ticks[Partner(old.Ticks, i, Ticks)]) - from) * p;
                    dc.PushOpacity(1 - fade);
                    dc.DrawEllipse(TickBrush, null, new Point(x, cy + 9), 1.3, 1.3);
                    dc.Pop();
                    DrawTickLabel(dc, old.Labels, old.Align, i, x, cy, w, 1 - fade, double.NaN);
                }
                for (int i = 0; i < Ticks.Length; i++)
                {
                    double to = newAt(Ticks[i]);
                    double from = old.Ticks.Length > 0 ? oldAt(old.Ticks[Partner(Ticks, i, old.Ticks)]) : to;
                    double x = from + (to - from) * p;
                    dc.DrawEllipse(TickBrush, null, new Point(x, cy + 9), 1.3, 1.3);
                    DrawTickLabel(dc, _tickLabels, TickLabelAlign, i, x, cy, w, fade, double.NaN);
                }
            }
        }
        else
        {
            for (int i = 0; i < Ticks.Length; i++)
            {
                double x = newAt(Ticks[i]);
                dc.DrawEllipse(TickBrush, null, new Point(x, cy + 9), 1.3, 1.3);
                DrawTickLabel(dc, _tickLabels, TickLabelAlign, i, x, cy, w, 1, Ticks[i]); // clickable
            }
        }

        // Rail and fill (the rail swells while held).
        double railH = RailHeight * (1 + Math.Max(0, swell) * 0.85);
        var rail = new Rect(0, cy - railH / 2, w, railH);
        dc.DrawRoundedRectangle(RailBrush, null, rail, railH / 2, railH / 2);
        dc.PushClip(new RectangleGeometry(rail, railH / 2, railH / 2));
        dc.DrawRectangle(FillBrush, null, new Rect(0, rail.Y, head, railH));
        dc.Pop();

        double lens = Math.Clamp(swell, 0, 1);

        // Solid thumb (fades out as the lens takes over).
        if (lens < 0.99)
        {
            double stretchX = (1 + swell * 0.06) * (2 - 1 / jelly);
            double scaleY = squash / (2 - 1 / jelly) * jelly;
            double tw = width * stretchX;
            double th = Base * scaleY;
            double cx = left + width / 2;
            var thumb = new Rect(cx - tw / 2, cy - th / 2, tw, th);
            dc.PushOpacity(1 - lens);
            DrawShadow(dc, thumb, 0.35);
            dc.DrawRoundedRectangle(ThumbBrush, null, thumb, th / 2, th / 2);
            dc.Pop();
        }

        // Glass lens while held.
        if (lens > 0.01)
        {
            double lh = Base + lens * 8;
            double lw = width + lens * 18;
            double cx = left + width / 2;
            var r = new Rect(cx - lw / 2, cy - lh / 2, lw, lh);
            var shape = new RectangleGeometry(r, lh / 2, lh / 2);
            dc.PushOpacity(lens);
            DrawShadow(dc, r, 0.3);

            dc.Pop();
            DrawLens(r, lh / 2, 1, lens, LensRim);
        }
    }

    // One notch label at x. `value` is the notch it jumps to when clicked (NaN while
    // the notches are moving: not clickable then).
    private void DrawTickLabel(DrawingContext dc, string[]? labels, int[]? aligns, int i,
        double tx, double cy, double w, double opacity, double value)
    {
        if (opacity <= 0.01) return;
        string? label = labels is not null && i < labels.Length ? labels[i] : null;
        if (string.IsNullOrEmpty(label)) return;
        double ppd = VisualTreeHelper.GetDpi(this).PixelsPerDip;
        var text = new FormattedText(label, CultureInfo.CurrentUICulture, FlowDirection.LeftToRight,
            new Typeface("Segoe UI"), 10, TickLabelBrush, ppd);
        int align = aligns is not null && i < aligns.Length ? aligns[i] : 0;
        double lx = align < 0 ? tx + 3 - text.Width : align > 0 ? tx - 3 : tx - text.Width / 2;
        lx = Math.Clamp(lx, 0, Math.Max(0, w - text.Width));
        dc.PushOpacity(opacity);
        dc.DrawText(text, new Point(lx, cy + 12));
        dc.Pop();
        if (!double.IsNaN(value)) _labelBoxes.Add((new Rect(lx - 4, cy + 10, text.Width + 8, text.Height + 4), value));
    }

    // Soft shadow from a few stacked translucent pills (no bitmap effects needed).
    private static void DrawShadow(DrawingContext dc, Rect r, double strength)
    {
        for (int i = 3; i >= 1; i--)
        {
            double grow = i * 1.6;
            var s = new Rect(r.X - grow, r.Y - grow + 2, r.Width + grow * 2, r.Height + grow * 2);
            byte a = (byte)(255 * strength * 0.18 * (4 - i) / 3);
            var brush = new SolidColorBrush(Color.FromArgb(a, 0, 0, 0));
            dc.DrawRoundedRectangle(brush, null, s, s.Height / 2, s.Height / 2);
        }
    }
}
