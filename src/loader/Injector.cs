using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace AppleMusicLabs.Loader;

internal static class Injector
{
    private const uint ProcessAllAccess = 0x1F0FFF;
    private const uint ProcessCreateThread = 0x0002;
    private const uint ProcessQueryInformation = 0x0400;
    private const uint ProcessVmOperation = 0x0008;
    private const uint ProcessVmWrite = 0x0020;
    private const uint ProcessVmRead = 0x0010;
    private const uint MemCommit = 0x1000;
    private const uint MemReserve = 0x2000;
    private const uint MemRelease = 0x8000;
    private const uint PageReadWrite = 0x04;
    private const uint WaitTimeout = 258;

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern SafeProcessHandle OpenProcess(uint desiredAccess, bool inheritHandle, int processId);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr VirtualAllocEx(
        SafeProcessHandle process, IntPtr address, UIntPtr size, uint allocationType, uint protect);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool WriteProcessMemory(
        SafeProcessHandle process, IntPtr address, byte[] buffer, UIntPtr size, out UIntPtr written);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr GetModuleHandle(string moduleName);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr GetProcAddress(IntPtr module, string procName);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern SafeWaitHandle CreateRemoteThread(
        SafeProcessHandle process, IntPtr threadAttributes, UIntPtr stackSize,
        IntPtr startAddress, IntPtr parameter, uint creationFlags, out uint threadId);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint WaitForSingleObject(SafeWaitHandle handle, uint milliseconds);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetExitCodeThread(SafeWaitHandle thread, out uint exitCode);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool VirtualFreeEx(SafeProcessHandle process, IntPtr address, UIntPtr size, uint freeType);

    private static bool IsModuleLoaded(int processId, string dllPath)
    {
        try
        {
            using var process = Process.GetProcessById(processId);
            foreach (ProcessModule module in process.Modules)
            {
                if (string.Equals(module.FileName, dllPath, StringComparison.OrdinalIgnoreCase)) return true;
            }
        }
        catch (Exception e) when (e is InvalidOperationException or ArgumentException or System.ComponentModel.Win32Exception)
        {
        }
        return false;
    }

    public static bool Inject(int processId, string dllPath)
    {
        if (!File.Exists(dllPath))
        {
            Debug.WriteLine($"Injector: DLL not found: {dllPath}");
            return false;
        }

        var process = OpenProcess(ProcessAllAccess, false, processId);
        if (process.IsInvalid)
        {
            int error = Marshal.GetLastWin32Error();
            process.Dispose();
            process = OpenProcess(
                ProcessCreateThread | ProcessQueryInformation | ProcessVmOperation |
                ProcessVmWrite | ProcessVmRead,
                false, processId);

            if (process.IsInvalid)
            {
                Debug.WriteLine($"Injector: OpenProcess failed: {error}");
                process.Dispose();
                return false;
            }
        }
        using (process)
        {
            byte[] pathBytes = Encoding.Unicode.GetBytes(dllPath + "\0");
            IntPtr remotePath = VirtualAllocEx(
                process, IntPtr.Zero, (UIntPtr)pathBytes.Length, MemCommit | MemReserve, PageReadWrite);

            if (remotePath == IntPtr.Zero)
            {
                Debug.WriteLine($"Injector: VirtualAllocEx failed: {Marshal.GetLastWin32Error()}");
                return false;
            }

            if (!WriteProcessMemory(process, remotePath, pathBytes, (UIntPtr)pathBytes.Length, out _))
            {
                Debug.WriteLine($"Injector: WriteProcessMemory failed: {Marshal.GetLastWin32Error()}");
                VirtualFreeEx(process, remotePath, UIntPtr.Zero, MemRelease);
                return false;
            }

            IntPtr kernel32 = GetModuleHandle("kernel32.dll");
            IntPtr loadLibrary = GetProcAddress(kernel32, "LoadLibraryW");
            if (loadLibrary == IntPtr.Zero)
            {
                VirtualFreeEx(process, remotePath, UIntPtr.Zero, MemRelease);
                return false;
            }

            uint wait;
            bool ok;
            using (var thread = CreateRemoteThread(
                process, IntPtr.Zero, UIntPtr.Zero, loadLibrary, remotePath, 0, out _))
            {
                if (thread.IsInvalid)
                {
                    Debug.WriteLine($"Injector: CreateRemoteThread failed: {Marshal.GetLastWin32Error()}");
                    VirtualFreeEx(process, remotePath, UIntPtr.Zero, MemRelease);
                    return false;
                }

                wait = WaitForSingleObject(thread, 15000);
                // The exit code is only the low 32 bits of the 64-bit module
                // address, which can be 0 for a loaded module: if it is, look in
                // the module list instead.
                ok = wait != WaitTimeout &&
                     GetExitCodeThread(thread, out uint exitCode) &&
                     (exitCode != 0 || IsModuleLoaded(processId, dllPath));
            }
            // If the wait timed out, LoadLibraryW may still be reading the path in
            // Apple Music: freeing it now could crash Apple Music. Leak the few bytes.
            if (wait != WaitTimeout)
            {
                VirtualFreeEx(process, remotePath, UIntPtr.Zero, MemRelease);
            }
            return ok;
        }
    }

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern SafeWaitHandle OpenEventW(uint desiredAccess, bool inheritHandle, string name);

    private const uint Synchronize = 0x00100000;

    // What the chain module reported after loading: 1 = audio hook
    // live, -1 = setup failed, 0 = nothing yet.
    public static int EngineState(int processId)
    {
        foreach (var (name, state) in new[] { (IpcNames.ChainReady, 1), (IpcNames.ChainFailed, -1) })
        {
            using var e = OpenEventW(Synchronize, false, $"{IpcNames.Prefix}{name}.{processId}");
            if (!e.IsInvalid) return state;
        }
        return 0;
    }

    // The chain module's own reason for a failed start, from the end of its log.
    public static string? LastStartFailure()
    {
        try
        {
            string log = Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                @"Packages\AppleInc.AppleMusicWin_nzyj5cx40ttqa\LocalCache\Local\AppleMusicLabs\logs\chain.log");
            using var stream = new FileStream(log, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            long start = Math.Max(0, stream.Length - 65536);
            stream.Seek(start, SeekOrigin.Begin);
            using var reader = new StreamReader(stream);
            string tail = reader.ReadToEnd();
            int at = tail.LastIndexOf("START FAILED: ", StringComparison.Ordinal);
            if (at < 0) return null;
            int end = tail.IndexOfAny(new[] { '\r', '\n' }, at);
            return tail[(at + 14)..(end < 0 ? tail.Length : end)];
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            return null;
        }
    }
}
