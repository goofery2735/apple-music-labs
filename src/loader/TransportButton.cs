using System.Globalization;
using System.Windows;
using System.Windows.Input;
using System.Windows.Media;

namespace AppleMusicLabs.Loader;

// Playback buttons from apple-music-remote (client/app.js ICONS.prev / ICONS.next,
// PLAY_SHAPE / PAUSE_SHAPE, .tbtn styles): previous and next are plain double
// arrows; play / pause is the remote's icon (without its light circle) morphing
// between the two shapes on a spring. Pressing squeezes the button down a little, like the remote's
// pressTo(0.9), and it springs back on release.
public sealed class TransportButton : FrameworkElement
{
    public enum Kinds { Previous, PlayPause, Next }

    private static readonly Geometry NextIcon = Geometry.Parse(
        "M3 7.2v9.6c0 .9 1 1.45 1.75 1L11.4 13a1.15 1.15 0 0 0 0-1.8L4.75 6.2C4 5.75 3 6.3 3 7.2z " +
        "M12.6 7.2v9.6c0 .9 1 1.45 1.75 1L21 13a1.15 1.15 0 0 0 0-1.8l-6.65-4.8c-.75-.45-1.75.1-1.75 1z");
    private static readonly Geometry PrevIcon = Geometry.Parse(
        "M21 7.2v9.6c0 .9-1 1.45-1.75 1L12.6 13a1.15 1.15 0 0 1 0-1.8l6.65-4.8c.75-.45 1.75.1 1.75 1z " +
        "M11.4 7.2v9.6c0 .9-1 1.45-1.75 1L3 13a1.15 1.15 0 0 1 0-1.8l6.65-4.8c.75-.45 1.75.1 1.75 1z");
    private static readonly Point[] PlayShape =
    {
        new(7, 4.2), new(13, 7.6), new(13, 16.4), new(7, 19.8),
        new(13, 7.6), new(19.6, 12), new(19.6, 12), new(13, 16.4),
    };
    private static readonly Point[] PauseShape =
    {
        new(6.4, 4.6), new(10.4, 4.6), new(10.4, 19.4), new(6.4, 19.4),
        new(13.6, 4.6), new(17.6, 4.6), new(17.6, 19.4), new(13.6, 19.4),
    };

    private static readonly Brush Paper = Freeze(new SolidColorBrush(Color.FromRgb(0xF4, 0xF1, 0xEC)));
    private static readonly Brush HoverFill = Freeze(new SolidColorBrush(Color.FromArgb(0x1E, 0xFF, 0xFF, 0xFF)));
    private static readonly Pen IconPen = Freeze(new Pen(Paper, 1.6) { LineJoin = PenLineJoin.Round });

    private readonly Spring _press;   // 1 at rest, 0.9 while held
    private readonly Spring _morph;   // 0 = play icon, 1 = pause icon
    private readonly Spring _hover;
    private bool _down;

    public Kinds Kind { get; set; }
    public event Action? Click;

    public TransportButton()
    {
        Focusable = false;
        Cursor = Cursors.Hand;
        _press = new Spring(1, Springs.Press, _ => InvalidateVisual());
        _morph = new Spring(0, Springs.Snappy, _ => InvalidateVisual(), 0.002);
        _hover = new Spring(0, Springs.Snappy, _ => InvalidateVisual(), 0.01);
    }

    private static T Freeze<T>(T f) where T : Freezable
    {
        f.Freeze();
        return f;
    }

    // Shows pause while playing (the button would pause), play otherwise.
    public void SetPlaying(bool playing, bool animate = true)
    {
        if (animate && IsLoaded) _morph.To(playing ? 1 : 0);
        else _morph.Jump(playing ? 1 : 0);
    }

    protected override void OnMouseEnter(MouseEventArgs e) { base.OnMouseEnter(e); _hover.To(1); }
    protected override void OnMouseLeave(MouseEventArgs e) { base.OnMouseLeave(e); _hover.To(0); }

    protected override void OnMouseLeftButtonDown(MouseButtonEventArgs e)
    {
        base.OnMouseLeftButtonDown(e);
        CaptureMouse();
        _down = true;
        _press.To(0.9, null, Springs.Press);
        e.Handled = true;
    }

    protected override void OnMouseLeftButtonUp(MouseButtonEventArgs e)
    {
        base.OnMouseLeftButtonUp(e);
        bool inside = new Rect(RenderSize).Contains(e.GetPosition(this));
        bool wasDown = _down; // read before releasing: losing capture clears _down
        _down = false;
        ReleaseMouseCapture();
        if (wasDown && inside) Click?.Invoke();
        e.Handled = true;
    }

    protected override void OnLostMouseCapture(MouseEventArgs e)
    {
        base.OnLostMouseCapture(e);
        _down = false;
        _press.To(1, null, Springs.Pop);
    }

    protected override HitTestResult? HitTestCore(PointHitTestParameters hit) =>
        new Rect(RenderSize).Contains(hit.HitPoint) ? new PointHitTestResult(this, hit.HitPoint) : null;

    protected override void OnRender(DrawingContext dc)
    {
        double w = ActualWidth, h = ActualHeight;
        if (w <= 0 || h <= 0) return;
        var centre = new Point(w / 2, h / 2);
        double r = Math.Min(w, h) / 2;
        double s = _press.Value;
        dc.PushTransform(new ScaleTransform(s, s, centre.X, centre.Y));

        double hover = Math.Clamp(_hover.Value, 0, 1);
        if (hover > 0.01)
        {
            dc.PushOpacity(hover);
            dc.DrawEllipse(HoverFill, null, centre, r, r);
            dc.Pop();
        }

        if (Kind == Kinds.PlayPause)
        {
            // Just the icon, no circle behind it. It lives in a 24 x 24 box.
            double iconSize = r * 1.3;
            dc.PushTransform(new TranslateTransform(centre.X - iconSize / 2, centre.Y - iconSize / 2));
            dc.PushTransform(new ScaleTransform(iconSize / 24, iconSize / 24));
            double p = _morph.Value;
            var g = new StreamGeometry();
            using (var c = g.Open())
            {
                for (int half = 0; half < 2; half++)
                {
                    for (int i = 0; i < 4; i++)
                    {
                        Point a = PlayShape[half * 4 + i], b = PauseShape[half * 4 + i];
                        var pt = new Point(a.X + (b.X - a.X) * p, a.Y + (b.Y - a.Y) * p);
                        if (i == 0) c.BeginFigure(pt, true, true);
                        else c.LineTo(pt, true, true);
                    }
                }
            }
            g.Freeze();
            dc.DrawGeometry(Paper, IconPen, g);
            dc.Pop();
            dc.Pop();
        }
        else
        {
            double iconSize = r * 1.3;
            dc.PushTransform(new TranslateTransform(centre.X - iconSize / 2, centre.Y - iconSize / 2));
            dc.PushTransform(new ScaleTransform(iconSize / 24, iconSize / 24));
            dc.DrawGeometry(Paper, null, Kind == Kinds.Next ? NextIcon : PrevIcon);
            dc.Pop();
            dc.Pop();
        }
        dc.Pop();
    }
}
