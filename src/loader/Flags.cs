namespace AppleMusicLabs.Loader;

// Switch files the chain DLL polls (flag present = that stage off). The names
// must match src/native/chain_probe.cpp; tests/glass checks both lists agree.
internal static class Flags
{
    public const string NoWidth = "no_width.flag";      // all in assets\modes
    public const string NoSpread = "no_spread.flag";
    public const string NoPanSharp = "no_pansharp.flag";
    public const string NoClarity = "no_clarity.flag";
    public const string NoPunch = "no_punch.flag";
    public const string NoEffects = "no_effects.flag";

    public static readonly string[] All = { NoWidth, NoSpread, NoPanSharp, NoClarity, NoPunch, NoEffects };
}
