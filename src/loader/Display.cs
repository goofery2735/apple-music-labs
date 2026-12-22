using System.Runtime.InteropServices;
using System.Windows.Media.Animation;

namespace AppleMusicLabs.Loader;

// The refresh rate Windows runs the screen at (60, 120, 144, 165 Hz...), so
// animations that benefit from it (springs, scrolling text, the background's
// colour fade) can run at full smoothness instead of WPF's default 60 fps.
internal static class Display
{
    public static int RefreshRate { get; private set; } = 60;

    // Call once at startup, before any animation is created.
    public static void Init()
    {
        RefreshRate = Read();
        // Every WPF animation (Timeline) defaults to 60 fps; make the default the screen's rate.
        Timeline.DesiredFrameRateProperty.OverrideMetadata(typeof(Timeline),
            new System.Windows.FrameworkPropertyMetadata { DefaultValue = (int?)RefreshRate });
    }

    private static int Read()
    {
        var mode = new DEVMODE { dmSize = (short)Marshal.SizeOf<DEVMODE>() };
        // Primary screen's current mode (ENUM_CURRENT_SETTINGS = -1).
        if (EnumDisplaySettings(null, -1, ref mode) && mode.dmDisplayFrequency is >= 24 and <= 500)
            return mode.dmDisplayFrequency;
        return 60;
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern bool EnumDisplaySettings(string? deviceName, int modeNum, ref DEVMODE devMode);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct DEVMODE
    {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
        public short dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
        public int dmFields;
        public int dmPositionX, dmPositionY, dmDisplayOrientation, dmDisplayFixedOutput;
        public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
        public int dmICMMethod, dmICMIntent, dmMediaType, dmDitherType, dmReserved1, dmReserved2;
        public int dmPanningWidth, dmPanningHeight;
    }
}
