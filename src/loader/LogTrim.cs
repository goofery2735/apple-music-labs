using System.IO;

namespace AppleMusicLabs.Loader;

// Keeps the DLL logs from piling up. chain.log rotates itself at 8 MB (into chain.old.log)
// and modes2.log at 2 MB, but older probe logs only ever grow. On every launch, any log
// other than chain.log over 2 MB is cut down to its newest 512 KB (lines written during
// the cut itself can be lost, which is fine for a log). The DLLs open their logs with write sharing, so this
// also works while Apple Music has them open.
internal static class LogTrim
{
    private const long MaxBytes = 2L * 1024 * 1024;
    private const int KeepBytes = 512 * 1024;

    public static void Run()
    {
        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string[] folders =
        {
            // Apple Music is a Store app, so its LOCALAPPDATA is redirected into its package.
            Path.Combine(local, "Packages", "AppleInc.AppleMusicWin_nzyj5cx40ttqa", "LocalCache", "Local", "AppleMusicLabs", "logs"),
            Path.Combine(local, "AppleMusicLabs", "logs"),
        };
        foreach (string folder in folders)
        {
            if (!Directory.Exists(folder)) continue;
            foreach (string file in Directory.GetFiles(folder, "*.log"))
            {
                string name = Path.GetFileName(file);
                if (name.Equals("chain.log", StringComparison.OrdinalIgnoreCase) ||
                    name.Equals("chain.old.log", StringComparison.OrdinalIgnoreCase)) continue; // self-rotating
                Trim(file);
            }
        }
    }

    private static void Trim(string file)
    {
        try
        {
            using var stream = new FileStream(file, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite);
            if (stream.Length <= MaxBytes) return;
            var tail = new byte[KeepBytes];
            stream.Seek(-KeepBytes, SeekOrigin.End);
            stream.ReadExactly(tail);
            // Start at the next full line so the kept part doesn't open mid-sentence.
            int start = Array.IndexOf(tail, (byte)'\n') + 1;
            stream.Seek(0, SeekOrigin.Begin);
            stream.Write(tail, start, tail.Length - start);
            stream.SetLength(tail.Length - start);
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }
}
