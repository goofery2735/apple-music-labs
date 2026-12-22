using System.Diagnostics;
using System.Runtime.CompilerServices;
using System.Windows;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;

namespace AppleMusicLabs.Loader;

// Spring presets and solver ported from apple-music-remote (client/app.js, liquid.js).
// Response is the period in seconds, ratio is the damping ratio (below 1 overshoots).
internal readonly record struct SpringPreset(double Response, double Ratio);

internal static class Springs
{
    public static readonly SpringPreset Pop = new(0.40, 0.76);
    public static readonly SpringPreset Dismiss = new(0.27, 1.0);
    public static readonly SpringPreset Press = new(0.24, 0.64);
    public static readonly SpringPreset Snappy = new(0.34, 0.84);
    public static readonly SpringPreset Sheet = new(0.44, 0.74);
    public static readonly SpringPreset Item = new(0.40, 0.66);
    public static readonly SpringPreset Jelly = new(0.42, 0.42);
    // Comet slider (apple-music-remote SPRINGS.tail / SPRINGS.press).
    public static readonly SpringPreset Tail = new(0.17, 0.85);
    public static readonly SpringPreset SliderPress = new(0.24, 0.50);
}

internal sealed class Spring
{
    private static readonly List<Spring> Live = new();
    private static readonly Stopwatch Clock = Stopwatch.StartNew();
    private static double _last;
    private static bool _hooked;

    private readonly Action<double> _onChange;
    private readonly double _eps;
    private SpringPreset _preset;

    public double Value { get; private set; }
    public double Target { get; private set; }
    public double Velocity { get; private set; }

    public Spring(double value, SpringPreset preset, Action<double> onChange, double eps = 0.001)
    {
        Value = value;
        Target = value;
        _preset = preset;
        _onChange = onChange;
        _eps = eps;
    }

    public Spring To(double target, double? velocity = null, SpringPreset? preset = null)
    {
        Target = target;
        if (velocity.HasValue) Velocity = velocity.Value;
        if (preset.HasValue) _preset = preset.Value;

        // Honour the Windows "show animations" setting.
        if (!SystemParameters.ClientAreaAnimation)
        {
            Jump(target);
            return this;
        }

        if (!Live.Contains(this)) Live.Add(this);
        if (!_hooked)
        {
            _hooked = true;
            _last = Clock.Elapsed.TotalSeconds;
            CompositionTarget.Rendering += Frame;
        }
        return this;
    }

    // Moves the current value without touching the target (for kicks like the
    // jelly landing), then the spring settles back from there.
    public Spring From(double value)
    {
        Value = value;
        return this;
    }

    public void Jump(double value)
    {
        Value = value;
        Target = value;
        Velocity = 0;
        Live.Remove(this);
        _onChange(value);
    }

    private static void Frame(object? sender, EventArgs e)
    {
        double now = Clock.Elapsed.TotalSeconds;
        double dt = Math.Clamp(now - _last, 0, 0.1);
        _last = now;

        foreach (Spring spring in Live.ToArray())
        {
            spring.Tick(dt);
        }

        if (Live.Count == 0)
        {
            CompositionTarget.Rendering -= Frame;
            _hooked = false;
        }
    }

    private void Tick(double dt)
    {
        (double x, double v) = Step(Value - Target, Velocity, _preset, dt);
        Value = Target + x;
        Velocity = v;

        bool rest = Math.Abs(x) < _eps && Math.Abs(v) < _eps * 12;
        if (rest)
        {
            Value = Target;
            Velocity = 0;
            Live.Remove(this);
        }

        _onChange(Value);
    }

    private static (double, double) Step(double x, double v, SpringPreset p, double t)
    {
        double w0 = Math.PI * 2 / p.Response;
        double z = p.Ratio;
        if (z >= 1)
        {
            double b = v + w0 * x;
            double e = Math.Exp(-w0 * t);
            return ((x + b * t) * e, (b - w0 * (x + b * t)) * e);
        }

        double a = z * w0;
        double wd = w0 * Math.Sqrt(1 - z * z);
        double bb = (v + a * x) / wd;
        double ee = Math.Exp(-a * t);
        double c = Math.Cos(wd * t);
        double s = Math.Sin(wd * t);
        return (ee * (x * c + bb * s), ee * (v * c - (a * bb + wd * x) * s));
    }
}

// Every button squashes on press and pops back with a spring, and swells slightly
// on hover. Registered once for all ButtonBase controls.
internal static class PressMotion
{
    private sealed class State
    {
        public Spring Spring = null!;
        public bool Hover;
        public bool Down;
    }

    private static readonly ConditionalWeakTable<FrameworkElement, State> States = new();

    public static void Attach()
    {
        Register(UIElement.PreviewMouseLeftButtonDownEvent, (el, st) => st.Down = true);
        Register(UIElement.PreviewMouseLeftButtonUpEvent, (el, st) => st.Down = false);
        Register(UIElement.MouseEnterEvent, (el, st) => st.Hover = true);
        Register(UIElement.MouseLeaveEvent, (el, st) => { st.Hover = false; st.Down = false; });
    }

    private static void Register(RoutedEvent routedEvent, Action<FrameworkElement, State> change)
    {
        EventManager.RegisterClassHandler(typeof(ButtonBase), routedEvent,
            new RoutedEventHandler((sender, _) =>
            {
                var element = (FrameworkElement)sender;
                State state = Get(element);
                change(element, state);
                state.Spring.To(
                    state.Down ? 0.93 : state.Hover ? 1.04 : 1.0,
                    null,
                    state.Down ? Springs.Press : Springs.Snappy);
            }));
    }

    private static State Get(FrameworkElement element)
    {
        if (States.TryGetValue(element, out State? existing)) return existing;

        var scale = new ScaleTransform(1, 1);
        element.RenderTransformOrigin = new Point(0.5, 0.5);
        element.RenderTransform = scale;

        var state = new State();
        state.Spring = new Spring(1, Springs.Press, v =>
        {
            scale.ScaleX = v;
            scale.ScaleY = v;
        });
        States.Add(element, state);
        return state;
    }
}
