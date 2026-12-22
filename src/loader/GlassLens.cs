using System;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Effects;

namespace AppleMusicLabs.Loader;

// Shared with Wambler/src/GlassLens.cs, apart from the namespace.
// Only the background copy passes through the shader. Text and input stay sharp.
public sealed class GlassLens : FrameworkElement
{
    public static readonly DependencyProperty SourceProperty = DependencyProperty.RegisterAttached(
        "Source", typeof(Visual), typeof(GlassLens),
        new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.Inherits, Changed));
    public static Visual? GetSource(DependencyObject target) => (Visual?)target.GetValue(SourceProperty);
    public static void SetSource(DependencyObject target, Visual? value) => target.SetValue(SourceProperty, value);

    public static readonly DependencyProperty RadiusProperty = DependencyProperty.Register(
        nameof(Radius), typeof(double), typeof(GlassLens), new FrameworkPropertyMetadata(12.0, Changed));
    public double Radius { get => (double)GetValue(RadiusProperty); set => SetValue(RadiusProperty, value); }
    public static readonly DependencyProperty StrengthProperty = DependencyProperty.Register(
        nameof(Strength), typeof(double), typeof(GlassLens), new FrameworkPropertyMetadata(0.45, Changed));
    public double Strength { get => (double)GetValue(StrengthProperty); set => SetValue(StrengthProperty, value); }

    private readonly VisualBrush copy = new() { ViewboxUnits = BrushMappingMode.Absolute,
        Stretch = Stretch.Fill, AlignmentX = AlignmentX.Left, AlignmentY = AlignmentY.Top };
    public static readonly DependencyProperty LightingProperty = DependencyProperty.Register(
        nameof(Lighting), typeof(double), typeof(GlassLens), new FrameworkPropertyMetadata(0.0, Changed));
    // 1 adds the remote's lit rim to the glass itself (the capsule); 0 leaves the plain lens.
    public double Lighting { get => (double)GetValue(LightingProperty); set => SetValue(LightingProperty, value); }
    private readonly RefractionEffect lens = new();
    private Rect lastBox = Rect.Empty;
    private Visual? lastSource;
    private bool watching;

    public GlassLens()
    {
        IsHitTestVisible = false;
        Focusable = false;
        Effect = lens;
        LayoutUpdated += (_, _) => Refresh();
        // Follow the frame clock only while on screen: a Rendering handler keeps WPF ticking
        // every frame, which cost CPU and GPU while the window sat hidden in the tray.
        Loaded += (_, _) => { Watch(IsVisible); Refresh(); };
        Unloaded += (_, _) => Watch(false);
        IsVisibleChanged += (_, _) => { Watch(IsVisible && IsLoaded); if (IsVisible) Refresh(); };
    }
    private void Watch(bool on)
    {
        if (on == watching) return;
        watching = on;
        if (on) CompositionTarget.Rendering += Tick;
        else CompositionTarget.Rendering -= Tick;
    }
    private static void Changed(DependencyObject d, DependencyPropertyChangedEventArgs e)
    {
        if (d is GlassLens glass) { glass.lastBox = Rect.Empty; glass.InvalidateVisual(); }
    }
    private void Tick(object? sender, EventArgs e) { if (IsVisible) Refresh(); }
    internal void ForceRefresh() { lastBox = Rect.Empty; InvalidateVisual(); }

    // Sibling background visuals prevent the feedback loop of copying the whole window.
    private void Refresh()
    {
        var source = GetSource(this);
        if (source is null || RenderSize.Width < 1 || RenderSize.Height < 1) return;
        Rect box;
        try { box = TransformToVisual(source).TransformBounds(new Rect(RenderSize)); }
        catch (InvalidOperationException) { return; }
        if (box == lastBox && source == lastSource) return;
        lastBox = box; lastSource = source;
        copy.Visual = source;
        copy.Viewbox = box;
        lens.Size = new Point(RenderSize.Width, RenderSize.Height);
        lens.Radius = Math.Min(Radius, Math.Min(RenderSize.Width, RenderSize.Height) / 2);
        lens.Strength = Strength;
        lens.Lighting = Lighting;
        Clip = new RectangleGeometry(new Rect(RenderSize), lens.Radius, lens.Radius);
        InvalidateVisual();
    }
    protected override void OnRender(DrawingContext dc)
    {
        Refresh();
        dc.DrawRectangle(copy.Visual is null ? Brushes.Transparent : copy, null, new Rect(RenderSize));
    }

    // Custom-drawn controls use the same background sampler for their rail and labels.
    // `grow` widens the copy so a lens that swells past the control's edge still has
    // something to bend there (otherwise its rim turns ragged).
    internal static VisualBrush? CopyBehind(FrameworkElement target, double growX = 0, double growY = 0)
    {
        var source = GetSource(target);
        if (source is null) return null;
        try
        {
            var area = new Rect(-growX, -growY, target.RenderSize.Width + growX * 2, target.RenderSize.Height + growY * 2);
            return new VisualBrush(source) { ViewboxUnits = BrushMappingMode.Absolute, Stretch = Stretch.Fill,
                Viewbox = target.TransformToVisual(source).TransformBounds(area) };
        }
        catch (InvalidOperationException) { return null; }
    }
}

// A separate scene lets a moving lens bend the rail or labels underneath it.
public abstract class GlassControl : FrameworkElement
{
    private readonly VisualCollection visuals;
    private readonly DrawingVisual scene = new();
    private readonly GlassLens glass = new();
    private readonly DrawingVisual rim = new();
    private readonly DrawingVisual ink = new();
    protected GlassControl()
    {
        visuals = new VisualCollection(this) { scene, glass, rim, ink };
        GlassLens.SetSource(glass, scene);
    }
    protected override int VisualChildrenCount => visuals.Count;
    protected override Visual GetVisualChild(int index) => visuals[index];
    protected DrawingContext OpenScene()
    {
        var dc = scene.RenderOpen();
        var backdrop = GlassLens.CopyBehind(this, 24, 4);
        if (backdrop is not null) dc.DrawRectangle(backdrop, null, new Rect(-24, -4, RenderSize.Width + 48, RenderSize.Height + 8));
        glass.Opacity = 0;
        using (rim.RenderOpen()) { }
        using (ink.RenderOpen()) { }
        ink.Clip = null;
        return dc;
    }
    // Labels, drawn on top of the lens at normal size (sharp, not resampled), optionally
    // only inside `clip` and faded.
    protected void SetInk(Drawing labels, Geometry? clip = null, double opacity = 1)
    {
        ink.Clip = clip;
        using var dc = ink.RenderOpen();
        dc.PushOpacity(opacity);
        dc.DrawDrawing(labels);
        dc.Pop();
    }
    protected void DrawLens(Rect bounds, double radius, double strength, double opacity, Pen? edge, double lighting = 0)
    {
        glass.Lighting = lighting;
        glass.Radius = radius; glass.Strength = strength; glass.Opacity = opacity;
        glass.ForceRefresh();
        glass.Measure(bounds.Size); glass.Arrange(bounds);
        using var dc = rim.RenderOpen();
        dc.PushOpacity(opacity);
        if (edge is not null) dc.DrawRoundedRectangle(null, edge, bounds, radius, radius);
        dc.Pop();
    }
}

internal sealed class RefractionEffect : ShaderEffect
{
    private static readonly PixelShader Program = new() { UriSource = new Uri(
        "/" + typeof(RefractionEffect).Assembly.GetName().Name + ";component/Shaders/LiquidGlass.ps", UriKind.Relative) };
    public static readonly DependencyProperty InputProperty = RegisterPixelShaderSamplerProperty(
        nameof(Input), typeof(RefractionEffect), 0);
    public Brush Input { get => (Brush)GetValue(InputProperty); set => SetValue(InputProperty, value); }
    public static readonly DependencyProperty SizeProperty = DependencyProperty.Register(
        nameof(Size), typeof(Point), typeof(RefractionEffect), new UIPropertyMetadata(new Point(1, 1), PixelShaderConstantCallback(0)));
    public Point Size { get => (Point)GetValue(SizeProperty); set => SetValue(SizeProperty, value); }
    public static readonly DependencyProperty RadiusProperty = DependencyProperty.Register(
        nameof(Radius), typeof(double), typeof(RefractionEffect), new UIPropertyMetadata(12.0, PixelShaderConstantCallback(1)));
    public double Radius { get => (double)GetValue(RadiusProperty); set => SetValue(RadiusProperty, value); }
    public static readonly DependencyProperty StrengthProperty = DependencyProperty.Register(
        nameof(Strength), typeof(double), typeof(RefractionEffect), new UIPropertyMetadata(0.45, PixelShaderConstantCallback(2)));
    public double Strength { get => (double)GetValue(StrengthProperty); set => SetValue(StrengthProperty, value); }
    public static readonly DependencyProperty LightingProperty = DependencyProperty.Register(
        nameof(Lighting), typeof(double), typeof(RefractionEffect), new UIPropertyMetadata(0.0, PixelShaderConstantCallback(3)));
    public double Lighting { get => (double)GetValue(LightingProperty); set => SetValue(LightingProperty, value); }
    public RefractionEffect()
    {
        PixelShader = Program;
        UpdateShaderValue(InputProperty); UpdateShaderValue(SizeProperty);
        UpdateShaderValue(RadiusProperty); UpdateShaderValue(StrengthProperty); UpdateShaderValue(LightingProperty);
    }
}
