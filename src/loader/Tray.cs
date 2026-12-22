using Drawing = System.Drawing;
using Forms = System.Windows.Forms;

namespace AppleMusicLabs.Loader;

// Notification-area icon shown while the loader keeps running in the background.
// Double-click (or "Open") brings the window back; the menu also picks a speed notch.
public sealed class Tray : IDisposable
{
    private readonly Forms.NotifyIcon _icon;
    private readonly Drawing.Icon _image;
    private readonly Forms.ToolStripMenuItem _speed;
    private readonly (double Ratio, Forms.ToolStripMenuItem Item)[] _presets;

    public Tray(Action open, (double Ratio, string Name)[] presets, Action<double> setSpeed, Action quit)
    {
        _image = DrawIcon();

        _speed = new Forms.ToolStripMenuItem("Speed: Normal");
        _presets = presets
            .Select(p => (p.Ratio, new Forms.ToolStripMenuItem(
                $"{p.Name} ({p.Ratio.ToString("0.00#", System.Globalization.CultureInfo.InvariantCulture)}x)",
                null, (_, _) => setSpeed(p.Ratio))))
            .ToArray();
        foreach (var (_, item) in _presets) _speed.DropDownItems.Add(item);

        var menu = new Forms.ContextMenuStrip();
        var openItem = new Forms.ToolStripMenuItem("Open Apple Music Labs", null, (_, _) => open());
        openItem.Font = new Drawing.Font(openItem.Font, Drawing.FontStyle.Bold);
        menu.Items.Add(openItem);
        menu.Items.Add(new Forms.ToolStripSeparator());
        menu.Items.Add(_speed);
        menu.Items.Add(new Forms.ToolStripSeparator());
        menu.Items.Add(new Forms.ToolStripMenuItem("Quit", null, (_, _) => quit()));

        _icon = new Forms.NotifyIcon
        {
            Icon = _image,
            Text = "Apple Music Labs",
            ContextMenuStrip = menu,
            Visible = false,
        };
        _icon.MouseClick += (_, e) =>
        {
            if (e.Button == Forms.MouseButtons.Left) open();
        };
    }

    public bool Visible
    {
        get => _icon.Visible;
        set => _icon.Visible = value;
    }

    public void SetSpeed(double ratio, string label)
    {
        _speed.Text = $"Speed: {label}";
        foreach (var (presetRatio, item) in _presets) item.Checked = Math.Abs(presetRatio - ratio) < 1e-6;
        _icon.Text = $"Apple Music Labs: {label}";
    }

    public void Notify(string text)
    {
        _icon.ShowBalloonTip(2500, "Apple Music Labs", text, Forms.ToolTipIcon.None);
    }

    public void Dispose()
    {
        _icon.Visible = false;
        _icon.Dispose();
        _image.Dispose();
    }

    // The same app.ico the exe and taskbar use, at the small notification-area size.
    private static Drawing.Icon DrawIcon()
    {
        var info = System.Windows.Application.GetResourceStream(new Uri("pack://application:,,,/app.ico"));
        // A copy of the stock icon, because the tray disposes the icon it gets.
        if (info is null) return new Drawing.Icon(Drawing.SystemIcons.Application, Forms.SystemInformation.SmallIconSize);
        using var stream = info.Stream;
        return new Drawing.Icon(stream, Forms.SystemInformation.SmallIconSize);
    }
}
