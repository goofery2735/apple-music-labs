using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Animation;

namespace AppleMusicLabs.Loader;

// Scrolling text for titles too long to fit, ported from apple-music-remote's
// marquee (client/app.js measureMarquee, styles.css @keyframes marquee): rest at
// the start, ease along until the end shows, rest, ease back, forever. Speed is
// ~22 px a second with at least 4 s per pass, and while it scrolls the edges fade
// out over 8 px. Text that fits stays still.
//
// Usage: wrap the TextBlock in a Border (the visible strip) and call Attach once.
internal static class Marquee
{
    private const double Edge = 8;

    public static void Attach(Border host, TextBlock text)
    {
        host.ClipToBounds = true;
        // The text sits on a Canvas inside the strip: a Canvas lets it be as wide as
        // it likes, so the part past the edge is really there to scroll into view
        // (a Border would cut it off at its own width before it ever moved).
        if (host.Child == text)
        {
            host.Child = null;
            var canvas = new Canvas();
            canvas.Children.Add(text);
            host.Child = canvas;
            text.SizeChanged += (_, _) => canvas.Height = text.ActualHeight;
            // The strip reaches 8 px further left than the text starts, so the left
            // edge fade sits in empty space while the text rests at the start, so
            // the left fade never covers the first letter at rest.
            host.Margin = new Thickness(host.Margin.Left - Edge, host.Margin.Top, host.Margin.Right, host.Margin.Bottom);
            Canvas.SetLeft(text, Edge);
        }
        text.HorizontalAlignment = HorizontalAlignment.Left;
        text.TextTrimming = TextTrimming.None;
        text.TextWrapping = TextWrapping.NoWrap;
        host.SizeChanged += (_, _) => Update(host, text);
        // A forever animation keeps WPF drawing every frame, so it only runs while the
        // strip is on screen (not while the window waits in the tray).
        host.IsVisibleChanged += (_, _) => Update(host, text);
        var descriptor = System.ComponentModel.DependencyPropertyDescriptor.FromProperty(TextBlock.TextProperty, typeof(TextBlock));
        descriptor.AddValueChanged(text, (_, _) => host.Dispatcher.BeginInvoke(() => Update(host, text)));
    }

    private static void Update(Border host, TextBlock text)
    {
        text.Width = double.NaN;
        text.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
        double full = text.DesiredSize.Width;
        double room = host.ActualWidth;
        if (text.RenderTransform is not TranslateTransform shift || shift.IsFrozen)
        {
            shift = new TranslateTransform();
            text.RenderTransform = shift;
        }
        shift.BeginAnimation(TranslateTransform.XProperty, null);
        shift.X = 0;
        if (!host.IsVisible) return;

        double overflow = full - (room - Edge);
        if (room <= 0 || overflow <= 4)
        {
            host.OpacityMask = null;
            return;
        }

        double distance = -(overflow + 8);
        double seconds = Math.Max(4, (overflow + 8) / 22 + 1.2);
        // One pass: hold 12%, ease 12% -> 88%, hold to 100%; then the same backwards.
        var ease = new SineEase { EasingMode = EasingMode.EaseInOut };
        var anim = new DoubleAnimationUsingKeyFrames
        {
            Duration = TimeSpan.FromSeconds(seconds),
            AutoReverse = true,
            RepeatBehavior = RepeatBehavior.Forever,
        };
        anim.KeyFrames.Add(new LinearDoubleKeyFrame(0, KeyTime.FromPercent(0.12)));
        anim.KeyFrames.Add(new EasingDoubleKeyFrame(distance, KeyTime.FromPercent(0.88), ease));
        anim.KeyFrames.Add(new LinearDoubleKeyFrame(distance, KeyTime.FromPercent(1)));
        Timeline.SetDesiredFrameRate(anim, Display.RefreshRate);
        shift.BeginAnimation(TranslateTransform.XProperty, anim);

        // Fade both edges over 8 px while it scrolls.
        double edge = Math.Min(0.5, Edge / room);
        host.OpacityMask = new LinearGradientBrush(new GradientStopCollection
        {
            new(Colors.Transparent, 0),
            new(Colors.Black, edge),
            new(Colors.Black, 1 - edge),
            new(Colors.Transparent, 1),
        }, new Point(0, 0), new Point(room, 0))
        {
            // Measured in pixels across the strip itself. The default (relative to
            // the content's bounds) stretched the fade over the whole, partly hidden
            // line, so it faded the text's far ends instead of the strip's edges.
            MappingMode = BrushMappingMode.Absolute,
        };
    }
}
