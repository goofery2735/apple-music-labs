namespace AppleMusicLabs.Loader;

// Kernel object names shared with the native DLLs (src/native/ipc_names.h must match).
internal static class IpcNames
{
    public const string Prefix = @"Local\AppleMusicLabs.";
    public const string ChainReady = "ChainReady";   // + "." + Apple Music process id
    public const string ChainFailed = "ChainFailed";
    public const string LoaderMutex = Prefix + "Loader";
}
