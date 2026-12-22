using System.Globalization;
using System.Windows;
using System.Windows.Input;
using System.Windows.Media;

namespace AppleMusicLabs.Loader;

// Two-or-more option switch with the sliding glass "drop" from apple-music-remote's
// iPad tab bar (client/app.js: DROP, placeDrop, initDockDrag). The drop springs
// sideways to the chosen option, stretches wider and flatter while it moves fast,
// inflates a little while pressed, and can be dragged along the bar; letting go
// selects whichever option it is over.
public sealed class GlassSegmented : GlassControl
{
    private const double Pad = 3;

    private static readonly Brush TrackBrush = Freeze(new SolidColorBrush(Color.FromArgb(0x1A, 0xFF, 0xFF, 0xFF)));
    private static readonly Pen TrackRim = Freeze(new Pen(Freeze(new SolidColorBrush(Color.FromArgb(0x1F, 0xFF, 0xFF, 0xFF))), 1));
    private static readonly Brush DropBody = Freeze(new SolidColorBrush(Color.FromArgb(0x2E, 0xFF, 0xFF, 0xFF)));
    private static readonly Brush DropSheen = Freeze(new LinearGradientBrush(
        Color.FromArgb(0x55, 0xFF, 0xFF, 0xFF), Color.FromArgb(0x00, 0xFF, 0xFF, 0xFF), 90));
    private static readonly Pen DropRim = Freeze(new Pen(Freeze(new LinearGradientBrush(
        new GradientStopCollection
        {
            new(Color.FromArgb(0xD9, 0xFF, 0xFF, 0xFF), 0.0),
            new(Color.FromArgb(0x33, 0xFF, 0xFF, 0xFF), 0.5),
            new(Color.FromArgb(0x80, 0xFF, 0xFF, 0xFF), 1.0),
        }, new Point(0, 0), new Point(1, 1))), 1.1));
    private static readonly Color TextOn = Colors.White;
    private static readonly Color TextOff = Color.FromRgb(0xD3, 0xD3, 0xDC);

    public string[] Items { get; set; } = { "Speed", "Pitch" };

    public event Action<int>? SelectionChanged;

    // apple-music-remote's own spring settings (SPRINGS.snappy / SPRINGS.pop), a bit
    // bouncier than the loader's shared presets, so the drop overshoots and wobbles.
    private static readonly SpringPreset DropMove = new(0.34, 0.76);
    private static readonly SpringPreset DropPop = new(0.40, 0.68);
    private const double PressScale = 1.08;  // Remote's tab capsule: swells a little, stays inside the bar
    // The shared shader bends by 0.2 x height; Remote's capsule bends by about 0.52 x
    // height (24 px on a 46 px capsule). Only this switch gets the stronger bend.
    private const double RemoteBend = 2.6;
    private const double RubberMax = 9;      // most a drag past an end can pull it out

    private readonly Spring _x;      // drop centre
    private readonly Spring _w;      // drop width
    private readonly Spring _scale;  // 1 at rest, PressScale while pressed
    private int _selected;
    private bool _pressed;
    private bool _moved;
    private double _downX;

    public GlassSegmented()
    {
        Focusable = true;
        FocusVisualStyle = null; // no dotted keyboard-focus box around the switch
        Cursor = Cursors.Hand;
        Height = 32;
        _x = new Spring(0, DropMove, _ => InvalidateVisual(), 0.05);
        _w = new Spring(0, DropMove, _ => InvalidateVisual(), 0.05);
        _scale = new Spring(1, DropPop, _ => InvalidateVisual());
    }

    private static T Freeze<T>(T f) where T : Freezable
    {
        f.Freeze();
        return f;
    }

    public int SelectedIndex
    {
        get => _selected;
        set
        {
            int index = Math.Clamp(value, 0, Math.Max(0, Items.Length - 1));
            bool changed = index != _selected;
            _selected = index;
            Aim(SegmentCentre(index), SegmentWidth, animate: ActualWidth > 0);
            if (changed) SelectionChanged?.Invoke(index);
        }
    }

    private double SegmentWidth => Math.Max(1, (ActualWidth - Pad * 2) / Math.Max(1, Items.Length));

    private double SegmentCentre(int index) => Pad + SegmentWidth * (index + 0.5);

    private int IndexAt(double x) =>
        Math.Clamp((int)Math.Floor((x - Pad) / SegmentWidth), 0, Math.Max(0, Items.Length - 1));

    private void Aim(double centre, double width, bool animate)
    {
        if (animate)
        {
            _x.To(centre);
            _w.To(width);
        }
        else
        {
            _x.Jump(centre);
            _w.Jump(width);
        }
        InvalidateVisual();
    }

    protected override void OnRenderSizeChanged(SizeChangedInfo sizeInfo)
    {
        base.OnRenderSizeChanged(sizeInfo);
        Aim(SegmentCentre(_selected), SegmentWidth, animate: false);
    }

    protected override void OnMouseLeftButtonDown(MouseButtonEventArgs e)
    {
        base.OnMouseLeftButtonDown(e);
        Focus();
        CaptureMouse();
        _pressed = true;
        _moved = false;
        _downX = e.GetPosition(this).X;
        // Pressing inflates the glass over the pressed option.
        Aim(SegmentCentre(IndexAt(_downX)), SegmentWidth, animate: true);
        _scale.To(PressScale, null, DropPop);
        e.Handled = true;
    }

    protected override void OnMouseMove(MouseEventArgs e)
    {
        base.OnMouseMove(e);
        if (!_pressed) return;
        double x = e.GetPosition(this).X;
        if (!_moved && Math.Abs(x - _downX) < 4) return;
        _moved = true;
        // As in the remote: the drop follows the pointer with a 30% pull toward the
        // option under it. Past either end it stretches out on a rubber band instead
        // of stopping dead, and springs back on release.
        double half = SegmentWidth / 2;
        double follow = x + (SegmentCentre(IndexAt(x)) - x) * 0.3;
        double lo = Pad + half, hi = ActualWidth - Pad - half;
        double centre = follow, width = SegmentWidth;
        if (follow < lo || follow > hi)
        {
            double over = follow < lo ? lo - follow : follow - hi;
            double pull = RubberMax * (1 - Math.Exp(-over / 60));
            centre = follow < lo ? lo - pull * 0.6 : hi + pull * 0.6;
            width = SegmentWidth + pull * 1.2;
        }
        Aim(centre, width, animate: true);
    }

    protected override void OnMouseLeftButtonUp(MouseButtonEventArgs e)
    {
        base.OnMouseLeftButtonUp(e);
        if (!_pressed) return;
        double x = e.GetPosition(this).X;
        ReleaseMouseCapture(); // OnLostMouseCapture finishes the press
        SelectedIndex = IndexAt(x);
    }

    protected override void OnLostMouseCapture(MouseEventArgs e)
    {
        base.OnLostMouseCapture(e);
        if (!_pressed) return;
        _pressed = false;
        _scale.To(1, null, DropPop);
        Aim(SegmentCentre(_selected), SegmentWidth, animate: true);
    }

    protected override void OnKeyDown(KeyEventArgs e)
    {
        base.OnKeyDown(e);
        if (e.Key is Key.Left) { SelectedIndex = _selected - 1; e.Handled = true; }
        else if (e.Key is Key.Right) { SelectedIndex = _selected + 1; e.Handled = true; }
    }

    protected override void OnRender(DrawingContext unused)
    {
        using var dc = OpenScene();
        double w = ActualWidth;
        double h = ActualHeight;
        if (w <= 0 || Items.Length == 0) return;

        // Track.
        var track = new Rect(0.5, 0.5, w - 1, h - 1);
        dc.DrawRoundedRectangle(TrackBrush, TrackRim, track, track.Height / 2, track.Height / 2);

        // Drop: stretches with speed exactly like Remote's tab capsule (wider by the
        // stretch, shorter by 0.22 of it), with the cap scaled to this capsule's height.
        double s = Math.Clamp(_scale.Value, 0, 1.1);
        double rest = h - Pad * 2;
        double stretch = Math.Min(rest * 0.56, Math.Abs(_x.Velocity) * 0.018);
        double dh = rest * s - stretch * 0.22;
        double dw = _w.Value * s + stretch;
        var drop = new Rect(_x.Value - dw / 2, h / 2 - dh / 2, dw, dh);
        // Labels, brighter the closer the drop is to them.
        var labels = new DrawingGroup();
        using (var ldc = labels.Open())
        {
        double ppd = VisualTreeHelper.GetDpi(this).PixelsPerDip;
        for (int i = 0; i < Items.Length; i++)
        {
            double centre = SegmentCentre(i);
            double t = Math.Clamp(1 - Math.Abs(_x.Value - centre) / SegmentWidth, 0, 1);
            var colour = Color.FromRgb(
                (byte)(TextOff.R + (TextOn.R - TextOff.R) * t),
                (byte)(TextOff.G + (TextOn.G - TextOff.G) * t),
                (byte)(TextOff.B + (TextOn.B - TextOff.B) * t));
            var text = new FormattedText(Items[i], CultureInfo.CurrentUICulture, FlowDirection.LeftToRight,
                new Typeface(new FontFamily("Segoe UI Variable Text, Segoe UI"), FontStyles.Normal,
                    FontWeights.Medium, FontStretches.Normal), // one weight, so text never jumps in width
                12.5, new SolidColorBrush(colour), ppd);
            ldc.DrawText(text, new Point(centre - text.Width / 2, h / 2 - text.Height / 2));
        }
        }
        if (dw <= 1 || dh <= 1)
        {
            dc.DrawDrawing(labels);
            return;
        }
        // Remote's rule: a resting capsule bends only a little; held or moving, fully.
        double moving = Math.Clamp(Math.Abs(_x.Velocity) / 450 + (s - 1) / 0.06, 0, 1);
        // Outside the capsule the labels are drawn normally. Inside, the capsule bends a
        // copy of them like Remote's capsule bends the tab names, but that copy is
        // resampled and looks thicker, so it only shows while held or moving; at rest
        // the sharp labels sit on top instead.
        var dropShape = new RectangleGeometry(drop, dh / 2, dh / 2);
        dc.PushClip(new CombinedGeometry(GeometryCombineMode.Exclude,
            new RectangleGeometry(new Rect(-50, -50, w + 100, h + 100)), dropShape));
        dc.DrawDrawing(labels);
        dc.Pop();
        dc.PushClip(dropShape);
        dc.PushOpacity(moving);
        dc.DrawDrawing(labels);
        dc.Pop();
        dc.Pop();
        DrawLens(drop, dh / 2, (0.22 + 0.78 * moving) * RemoteBend, 1, null, 1);
        SetInk(labels, dropShape, 1 - moving);
    }
}
