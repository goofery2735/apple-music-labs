using System;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Effects;
using System.Windows.Shapes;

namespace AppleMusicLabs.Loader;

// A blurred background copy and a quiet tint. No lens or text distortion.
public sealed class FrostedTile : FrameworkElement
{
    private const double Bleed = 28;
    private readonly VisualCollection layers;
    private readonly VisualBrush copy = new() { ViewboxUnits = BrushMappingMode.Absolute, Stretch = Stretch.Fill };
    private readonly Rectangle frost;
    private readonly Border wash;
    private Rect lastBox = Rect.Empty;
    private Visual? lastSource;
    private bool watching;
    public double Radius { get; set; } = 22;

    public FrostedTile()
    {
        frost = new Rectangle { Fill = copy, Effect = new BlurEffect { Radius = 20 } };
        wash = new Border { Background = new SolidColorBrush(Color.FromArgb(0x60, 0x12, 0x12, 0x19)),
            BorderBrush = new SolidColorBrush(Color.FromArgb(0x24, 255, 255, 255)), BorderThickness = new Thickness(1) };
        layers = new VisualCollection(this) { frost, wash };
        IsHitTestVisible = false;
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
    protected override int VisualChildrenCount => layers?.Count ?? 0;
    protected override Visual GetVisualChild(int index) => layers[index];
    protected override Size ArrangeOverride(Size size)
    {
        frost.Measure(new Size(size.Width + Bleed * 2, size.Height + Bleed * 2));
        wash.Measure(size);
        frost.Arrange(new Rect(-Bleed, -Bleed, size.Width + Bleed * 2, size.Height + Bleed * 2));
        wash.CornerRadius = new CornerRadius(Radius);
        wash.Arrange(new Rect(size));
        Clip = new RectangleGeometry(new Rect(size), Radius, Radius);
        return size;
    }
    private void Tick(object? sender, EventArgs e) { if (IsVisible) Refresh(); }
    private void Refresh()
    {
        var source = GlassLens.GetSource(this);
        if (source is null || RenderSize.Width < 1 || RenderSize.Height < 1) return;
        Rect box;
        try { box = TransformToVisual(source).TransformBounds(new Rect(-Bleed, -Bleed, ActualWidth + Bleed * 2, ActualHeight + Bleed * 2)); }
        catch (InvalidOperationException) { return; }
        if (box == lastBox && source == lastSource) return;
        copy.Visual = source; copy.Viewbox = box; lastBox = box; lastSource = source;
    }
}
