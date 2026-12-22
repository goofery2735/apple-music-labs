// Integrated Nightcore / Daycore probe.
// Hooks AVCFPlayerSetRate, watches the mode file (any speed ratio from the
// loader's slider), enforces that rate, and reattaches a Varispeed AVCFAudioMix
// whenever the player item changes.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ipc_names.h"
#include "paths.h"
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "MinHook.h"

typedef int32_t (__cdecl* SetRateFn)(void* player, float rate);
typedef float (__cdecl* GetRateFn)(void* player);
typedef void* (__cdecl* CopyItemFn)(void* player);
typedef void* (__cdecl* GetAssetFn)(void* item);
typedef void* (__cdecl* CopyTracksFn)(void* asset, void* mediaType);
typedef void* (__cdecl* PlayerItemCopyTracksFn)(void* item);
typedef void* (__cdecl* PlayerItemTrackCopyAssetTrackFn)(void* track);
typedef void* (__cdecl* CreateMixFn)(void* allocator, void* unused);
typedef void* (__cdecl* CreateParamsFn)(void* allocator, void* track);
typedef void  (__cdecl* SetObjectValueFn)(void* object, void* value);
typedef void  (__cdecl* SetItemMixFn)(void* item, void* mix);
typedef void* (__cdecl* GetItemMixFn)(void* item);
typedef int64_t (__cdecl* CFArrayCountFn)(void* array);
typedef void* (__cdecl* CFArrayValueFn)(void* array, int64_t index);
typedef void* (__cdecl* CFArrayCreateMutableFn)(void* allocator, int64_t capacity, void* callbacks);
typedef void  (__cdecl* CFArrayAppendValueFn)(void* array, void* value);
typedef void  (__cdecl* CFReleaseFn)(void* object);

struct AL_CMTime {
    int64_t value;
    int32_t timescale;
    uint32_t flags;
    int64_t epoch;
};

typedef int32_t (__cdecl* SeekToTimeFn)(void* item, const AL_CMTime* time);

static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs;
static HMODULE g_main = nullptr;
static HMODULE g_avf = nullptr;
static HMODULE g_cf = nullptr;

static SetRateFn g_origSetRate = nullptr;
static GetRateFn g_getRate = nullptr;
static CopyItemFn g_copyItem = nullptr;
static GetAssetFn g_getAsset = nullptr;
static CopyTracksFn g_copyTracks = nullptr;
static PlayerItemCopyTracksFn g_itemCopyTracks = nullptr;
static PlayerItemTrackCopyAssetTrackFn g_trackCopyAssetTrack = nullptr;
static CreateMixFn g_createMix = nullptr;
static CreateParamsFn g_createParams = nullptr;
static SetObjectValueFn g_setPitch = nullptr;
static SetObjectValueFn g_setInputParams = nullptr;
static SetItemMixFn g_setItemMix = nullptr;
static GetItemMixFn g_getItemMix = nullptr;
static CFArrayCountFn g_arrayCount = nullptr;
static CFArrayValueFn g_arrayValue = nullptr;
static CFArrayCreateMutableFn g_arrayCreate = nullptr;
static CFArrayAppendValueFn g_arrayAppend = nullptr;
static CFReleaseFn g_cfRelease = nullptr;
static SeekToTimeFn g_seekToTime = nullptr;
static void* g_varispeed = nullptr;
static void* g_mediaTypeAudio = nullptr;
static void* g_arrayCallbacks = nullptr;

typedef void* (__cdecl* CFRetainFn)(void* object);
static CFRetainFn g_cfRetain = nullptr;

// The last player seen in SetRate. We hold our own CFRetain on it: the watchdog
// polls it every 500 ms, and Apple Music throws players away (track or format
// changes, e.g. switching to a Dolby Atmos song). Polling an unretained, freed
// player crashed inside AVCFPlayerGetRate.
static void* volatile g_player = nullptr;
static CRITICAL_SECTION g_playerLock;
static volatile LONG64 g_varispeedItem = 0;

// Returns the current player with an extra retain (caller must ReleasePlayer),
// or null. Without CFRetain there is no safe way to keep it, so return null.
static void* AcquirePlayer() {
    if (!g_cfRetain || !g_cfRelease) return nullptr;
    EnterCriticalSection(&g_playerLock);
    void* player = g_player;
    if (player) g_cfRetain(player);
    LeaveCriticalSection(&g_playerLock);
    return player;
}

static void ReleasePlayer(void* player) {
    if (player && g_cfRelease) g_cfRelease(player);
}

static void StorePlayer(void* player) {
    if (!g_cfRetain || !g_cfRelease) return;
    EnterCriticalSection(&g_playerLock);
    void* old = g_player;
    if (old != player) {
        if (player) g_cfRetain(player);
        g_player = player;
        if (old) g_cfRelease(old);
    }
    LeaveCriticalSection(&g_playerLock);
}
// Wanted player rate in millionths (1000000 = normal). mode.txt holds the loader's
// speed slider value (e.g. "0.981818") or the older "nightcore"/"daycore"/"off".
static volatile LONG g_mode = 1000000;

static wchar_t MODE_PATH[MAX_PATH] = {0};
static wchar_t SEEK_PATH[MAX_PATH] = {0};

// This DLL lives in <package>\dist. Resolve all files relative to <package>.
static void InitRoot(HINSTANCE instance) {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(instance, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wchar_t* slash = nullptr;
    for (wchar_t* p = path; *p; ++p) {
        if (*p == L'\\') slash = p;
    }
    if (!slash) return;
    *slash = 0;
    slash = nullptr;
    for (wchar_t* p = path; *p; ++p) {
        if (*p == L'\\') slash = p;
    }
    if (!slash) return;
    *slash = 0;
    lstrcpynW(g_root, path, MAX_PATH);
}

static void BuildPaths() {
    RootPath(MODE_PATH, MAX_PATH, L"assets\\modes\\mode.txt");
    RootPath(SEEK_PATH, MAX_PATH, L"assets\\modes\\seek_to.txt");
}

static const LONG NORMAL_RATE_MICRO = 1000000;

static void Log(const char* fmt, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    char buffer[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buffer, sizeof(buffer) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buffer) - 2) n = (int)sizeof(buffer) - 2;
    buffer[n++] = '\r';
    buffer[n++] = '\n';
    EnterCriticalSection(&g_cs);
    DWORD written = 0;
    WriteFile(g_log, buffer, (DWORD)n, &written, nullptr);
    LeaveCriticalSection(&g_cs);
}

static void OpenLog() {
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        lstrcatW(path, L"\\AppleMusicLabs");
        CreateDirectoryW(path, nullptr);
        lstrcatW(path, L"\\logs");
        CreateDirectoryW(path, nullptr);
        lstrcatW(path, L"\\modes2.log");
        // Keep it from growing forever: past 2 MB at Apple Music start, the old
        // lines go to modes2.old.log (replacing the previous one).
        WIN32_FILE_ATTRIBUTE_DATA info;
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &info)
            && (((ULONGLONG)info.nFileSizeHigh << 32) | info.nFileSizeLow) > 2ULL * 1024 * 1024) {
            wchar_t old[MAX_PATH];
            lstrcpyW(old, path);
            old[lstrlenW(old) - 4] = 0; // drop ".log"
            lstrcatW(old, L".old.log");
            MoveFileExW(path, old, MOVEFILE_REPLACE_EXISTING);
        }
        g_log = CreateFileW(path, FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (g_log == INVALID_HANDLE_VALUE) {
        wchar_t fallback[MAX_PATH];
        RootPath(fallback, MAX_PATH, L"dist\\modes2.log");
        g_log = CreateFileW(fallback,
                            FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
}

static bool HookIat(HMODULE module, const char* dllName, const char* functionName,
                    void* hook, void** original) {
    if (!module) return false;
    auto base = (uint8_t*)module;
    auto dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return false;

    auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress);
    for (; imp->Name != 0; ++imp) {
        const char* dll = (const char*)(base + imp->Name);
        if (lstrcmpiA(dll, dllName) != 0) continue;

        auto nameThunk = (IMAGE_THUNK_DATA64*)(base + (imp->OriginalFirstThunk
                                                        ? imp->OriginalFirstThunk
                                                        : imp->FirstThunk));
        auto iatThunk = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
        for (; nameThunk->u1.AddressOfData != 0; ++nameThunk, ++iatThunk) {
            if (nameThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG64) continue;
            auto importName = (IMAGE_IMPORT_BY_NAME*)(base + nameThunk->u1.AddressOfData);
            if (lstrcmpA((const char*)importName->Name, functionName) != 0) continue;

            if (original) *original = (void*)iatThunk->u1.Function;
            DWORD oldProtect = 0;
            if (!VirtualProtect(&iatThunk->u1.Function, sizeof(uint64_t),
                                PAGE_READWRITE, &oldProtect)) {
                Log("VirtualProtect failed for %s!%s err=%lu",
                    dllName, functionName, GetLastError());
                return false;
            }
            iatThunk->u1.Function = (uint64_t)hook;
            VirtualProtect(&iatThunk->u1.Function, sizeof(uint64_t), oldProtect, &oldProtect);
            Log("IAT hooked %s!%s original=%p", dllName, functionName,
                original ? *original : nullptr);
            return true;
        }
    }
    Log("IAT target not found: %s!%s", dllName, functionName);
    return false;
}

// Returns -1 when the file exists but is empty (the loader is mid-rewrite).
static int ReadModeFile() {
    HANDLE file = CreateFileW(MODE_PATH, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return NORMAL_RATE_MICRO;

    char buffer[64] = {};
    DWORD read = 0;
    BOOL ok = ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
    CloseHandle(file);
    if (!ok || read == 0) return -1;

    if (strstr(buffer, "night")) return 1250000;
    if (strstr(buffer, "day") || strstr(buffer, "slow")) return 850000;
    double ratio = atof(buffer); // "off" reads as 0
    if (ratio >= 0.5 && ratio <= 1.3) return (int)llround(ratio * 1e6);
    return NORMAL_RATE_MICRO;
}

static float ModeTarget(int mode) {
    return (float)(mode / 1e6);
}

static void EnsureVarispeedLocked(void* player);

// Called from both the app's SetRate thread and the watchdog; serialise so the
// same item never gets two mixes attached at once.
static CRITICAL_SECTION g_varispeedLock;

static void EnsureVarispeed(void* player) {
    EnterCriticalSection(&g_varispeedLock);
    EnsureVarispeedLocked(player);
    LeaveCriticalSection(&g_varispeedLock);
}

static void EnsureVarispeedLocked(void* player) {
    if (!player || !g_copyItem || !g_itemCopyTracks || !g_createMix ||
        !g_createParams || !g_setPitch || !g_setInputParams || !g_setItemMix ||
        !g_arrayCreate || !g_arrayAppend || !g_cfRelease) {
        return;
    }

    void* item = g_copyItem(player);
    if (!item) return;

    // Same address as the item we last set up: only skip if it still has a mix.
    // A freed item's address can come back for a new item that has none.
    if ((LONG64)item == InterlockedCompareExchange64(&g_varispeedItem, 0, 0) &&
        (!g_getItemMix || g_getItemMix(item) != nullptr)) {
        g_cfRelease(item);
        return;
    }

    void* asset = g_getAsset ? g_getAsset(item) : nullptr;
    void* tracks = g_itemCopyTracks(item);
    bool fromItem = tracks && g_arrayCount && g_arrayCount(tracks) > 0;
    if (!fromItem) {
        if (tracks) {
            g_cfRelease(tracks);
            tracks = nullptr;
        }
        if (g_copyTracks && asset && g_mediaTypeAudio) {
            tracks = g_copyTracks(asset, g_mediaTypeAudio);
        }
    }

    int64_t count = tracks && g_arrayCount ? g_arrayCount(tracks) : 0;
    if (!tracks || count <= 0) {
        Log("Varispeed: item=%p no tracks (asset=%p count=%lld fromItem=%d)",
            item, asset, (long long)count, (int)fromItem);
        if (tracks) g_cfRelease(tracks);
        g_cfRelease(item);
        return;
    }

    void* mix = g_createMix(nullptr, nullptr);
    if (!mix) {
        Log("Varispeed: mix creation failed");
        g_cfRelease(tracks);
        g_cfRelease(item);
        return;
    }

    void* paramsArray = g_arrayCreate(nullptr, 0, g_arrayCallbacks);
    if (!paramsArray) {
        Log("Varispeed: params array creation failed");
        g_cfRelease(mix);
        g_cfRelease(tracks);
        g_cfRelease(item);
        return;
    }

    int added = 0;

    for (int64_t i = 0; i < count && added < 64; ++i) {
        void* track = g_arrayValue(tracks, i);
        if (!track) continue;

        void* assetTrack = track;
        if (fromItem && g_trackCopyAssetTrack) {
            assetTrack = g_trackCopyAssetTrack(track);
        }

        void* params = g_createParams(nullptr, assetTrack);
        if (fromItem && assetTrack) g_cfRelease(assetTrack);
        if (!params) continue;

        g_setPitch(params, g_varispeed);
        g_arrayAppend(paramsArray, params);
        added++;
        // With kCFTypeArrayCallBacks the array retains params. Without them
        // (export missing) keep the old behaviour and leak params on purpose.
        if (g_arrayCallbacks) g_cfRelease(params);
    }

    Log("Varispeed: item=%p count=%lld added=%d mix=%p", item, (long long)count, added, mix);

    if (added > 0) {
        g_setInputParams(mix, paramsArray);
        g_setItemMix(item, mix);
        void* storedMix = g_getItemMix ? g_getItemMix(item) : nullptr;
        Log("Varispeed attached: item=%p mix=%p storedMix=%p", item, mix, storedMix);
        InterlockedExchange64(&g_varispeedItem, (LONG64)item);
    }

    g_cfRelease(paramsArray);
    g_cfRelease(mix);
    g_cfRelease(tracks);
    g_cfRelease(item);
}

extern "C" int32_t HookSetRate(void* player, float rate) {
    StorePlayer(player);

    int mode = (int)InterlockedCompareExchange(&g_mode, 0, 0);
    float target = rate;
    if (rate > 0.01f && mode != NORMAL_RATE_MICRO) target = ModeTarget(mode);

    if (mode != NORMAL_RATE_MICRO) EnsureVarispeed(player);

    int32_t status = g_origSetRate ? g_origSetRate(player, target) : -1;
    float after = g_getRate ? g_getRate(player) : -1.0f;
    Log("SetRate player=%p app=%.4f target=%.4f mode=%d status=%d after=%.4f",
        player, rate, target, mode, status, after);
    return status;
}

// Backup way to learn the player: Apple Music asks for its rate often. Only used
// while no player is known (2026-11-15: a whole session went by with no SetRate
// call reaching the old import-table hook, so the rate stayed 1x while the chain
// played slower, lyrics drifted and songs ended early).
static volatile LONG g_playerFromGetRateLogged = 0;
extern "C" float HookGetRate(void* player) {
    if (player && InterlockedCompareExchangePointer(&g_player, nullptr, nullptr) == nullptr) {
        StorePlayer(player);
        if (InterlockedExchange(&g_playerFromGetRateLogged, 1) == 0)
            Log("Player found through GetRate: %p", player);
    }
    return g_getRate ? g_getRate(player) : 0.0f;
}

static void CheckSeekRequest() {
    HANDLE file = CreateFileW(SEEK_PATH, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;

    char buffer[64] = {};
    DWORD read = 0;
    ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
    CloseHandle(file);

    // An empty file means the writer has not finished yet. Leave it for the next
    // tick instead of treating it as "seek to 0:00".
    if (read == 0) return;
    DeleteFileW(SEEK_PATH);

    char* end = nullptr;
    double seconds = strtod(buffer, &end);
    // !(x <= y) also rejects "nan"; the cap keeps the int64 conversion defined.
    if (end == buffer || seconds < 0.0 || !(seconds <= 1e9)) {
        Log("Seek: ignoring invalid request '%s'", buffer);
        return;
    }
    void* player = AcquirePlayer();
    if (!player || !g_seekToTime || !g_copyItem) {
        Log("Seek: missing player/API (player=%p seek=%p copyItem=%p)",
            player, g_seekToTime, g_copyItem);
        ReleasePlayer(player);
        return;
    }

    void* item = g_copyItem(player);
    ReleasePlayer(player);
    if (!item) {
        Log("Seek: no current item");
        return;
    }

    AL_CMTime time = {};
    time.value = (int64_t)(seconds * 48000.0);
    time.timescale = 48000;
    time.flags = 1; // kCMTimeFlags_Valid
    time.epoch = 0;

    int32_t status = g_seekToTime(item, &time);
    Log("Seek seconds=%.2f item=%p value=%lld status=%d",
        seconds, item, (long long)time.value, status);
    if (g_cfRelease) g_cfRelease(item);
}

// Setting the player's rate makes Apple Music resync its audio, a short stutter.
// The chain DLL listens for this event and fades the sound down while it is set,
// so the resync happens under a brief dip instead of being heard as a stutter.
static HANDLE RateMuteEvent() {
    static HANDLE s_event = CreateEventW(nullptr, TRUE, FALSE, AML_IPC_RATE_MUTE);
    return s_event;
}

static int32_t SetRateMasked(void* player, float target) {
    HANDLE mute = RateMuteEvent();
    if (mute) {
        SetEvent(mute);
        Sleep(120); // chain saves ~140 ms of music ahead before the resync gap
    }
    // Paused during that wait? Setting a rate is also what "play" does, so leave the player
    // alone; the watchdog looks again once it plays.
    if (g_getRate && g_getRate(player) <= 0.01f) {
        if (mute) ResetEvent(mute);
        Log("SetRateMasked skipped: paused meanwhile");
        return 0;
    }
    LARGE_INTEGER before, after, freq;
    QueryPerformanceCounter(&before);
    int32_t status = g_origSetRate ? g_origSetRate(player, target) : -1;
    QueryPerformanceCounter(&after);
    QueryPerformanceFrequency(&freq);
    Log("SetRateMasked target=%.4f qpcBefore=%lld qpcAfter=%lld (%.2f ms)", target,
        (long long)before.QuadPart, (long long)after.QuadPart,
        (double)(after.QuadPart - before.QuadPart) * 1000.0 / (double)freq.QuadPart);
    if (mute) {
        Sleep(300); // the ~83 ms gap starts ~7 ms after SetRate returns
        ResetEvent(mute);
    }
    return status;
}

static DWORD WINAPI Watchdog(LPVOID parameter) {
    (void)parameter;
    for (;;) {
        Sleep(500);
        CheckSeekRequest();

        int mode = ReadModeFile();
        if (mode < 0) continue; // half-written, check again next tick
        LONG previous = InterlockedExchange(&g_mode, mode);
        if (mode != previous) {
            // Don't touch the player while the slider is still moving: every
            // SetRate makes it resync its audio, which was heard as a stutter mid-drag
            // (the chain DLL does the audible speed change on its own). Once the
            // value holds for a tick, the correction below sets the rate once.
            Log("Mode file changed: %d -> %d (applied once it settles)", previous, mode);
            continue;
        }

        void* player = AcquirePlayer();
        if (!player) continue;

        float current = g_getRate ? g_getRate(player) : 0.0f;
        if (mode != NORMAL_RATE_MICRO) {
            float target = ModeTarget(mode);
            if (current > 0.01f && fabsf(current - target) > 0.0005f) {
                int32_t status = SetRateMasked(player, target);
                Log("Watchdog corrected current=%.4f target=%.4f status=%d",
                    current, target, status);
            }
            EnsureVarispeed(player);
        } else {
            if (current > 0.01f && fabsf(current - 1.0f) > 0.0005f) {
                int32_t status = SetRateMasked(player, 1.0f);
                Log("Watchdog restored current=%.4f status=%d", current, status);
            }
        }
        ReleasePlayer(player);
    }
    return 0;
}

static DWORD WINAPI Worker(LPVOID parameter) {
    (void)parameter;
    Log("Integrated modes worker started pid=%lu", GetCurrentProcessId());
    Sleep(200);

    g_main = GetModuleHandleW(nullptr);
    g_avf = GetModuleHandleW(L"AVFoundationCF.dll");
    g_cf = GetModuleHandleW(L"CoreFoundation.dll");
    if (!g_avf) g_avf = LoadLibraryW(L"AVFoundationCF.dll");
    if (!g_cf) g_cf = LoadLibraryW(L"CoreFoundation.dll");

    Log("Modules main=%p AVFoundationCF=%p CoreFoundation=%p", g_main, g_avf, g_cf);
    if (!g_avf || !g_cf) {
        Log("Missing AVFoundationCF or CoreFoundation");
        return 0;
    }

    g_origSetRate = (SetRateFn)GetProcAddress(g_avf, "AVCFPlayerSetRate");
    g_getRate = (GetRateFn)GetProcAddress(g_avf, "AVCFPlayerGetRate");
    g_copyItem = (CopyItemFn)GetProcAddress(g_avf, "AVCFPlayerCopyCurrentItem");
    g_getAsset = (GetAssetFn)GetProcAddress(g_avf, "AVCFPlayerItemGetAsset");
    g_copyTracks = (CopyTracksFn)GetProcAddress(g_avf, "AVCFAssetCopyTracksWithMediaType");
    g_itemCopyTracks = (PlayerItemCopyTracksFn)GetProcAddress(g_avf, "AVCFPlayerItemCopyTracks");
    g_trackCopyAssetTrack = (PlayerItemTrackCopyAssetTrackFn)GetProcAddress(g_avf, "AVCFPlayerItemTrackCopyAssetTrack");
    g_createMix = (CreateMixFn)GetProcAddress(g_avf, "AVCFAudioMixCreateMutable");
    g_createParams = (CreateParamsFn)GetProcAddress(g_avf, "AVCFAudioMixInputParametersCreateMutableWithTrack");
    g_setPitch = (SetObjectValueFn)GetProcAddress(g_avf, "AVCFAudioMixInputParametersSetAudioTimePitchAlgorithm");
    g_setInputParams = (SetObjectValueFn)GetProcAddress(g_avf, "AVCFAudioMixSetInputParameters");
    g_setItemMix = (SetItemMixFn)GetProcAddress(g_avf, "AVCFPlayerItemSetAudioMix");
    g_getItemMix = (GetItemMixFn)GetProcAddress(g_avf, "AVCFPlayerItemGetAudioMix");
    g_arrayCount = (CFArrayCountFn)GetProcAddress(g_cf, "CFArrayGetCount");
    g_arrayValue = (CFArrayValueFn)GetProcAddress(g_cf, "CFArrayGetValueAtIndex");
    g_arrayCreate = (CFArrayCreateMutableFn)GetProcAddress(g_cf, "CFArrayCreateMutable");
    g_arrayAppend = (CFArrayAppendValueFn)GetProcAddress(g_cf, "CFArrayAppendValue");
    g_cfRelease = (CFReleaseFn)GetProcAddress(g_cf, "CFRelease");
    g_cfRetain = (CFRetainFn)GetProcAddress(g_cf, "CFRetain");
    if (!g_cfRetain) Log("CFRetain not found: speed watchdog disabled (cannot hold the player safely)");
    g_seekToTime = (SeekToTimeFn)GetProcAddress(g_avf, "AVCFPlayerItemSeekToTime");

    void** varispeedExport = (void**)GetProcAddress(g_avf, "AVCFAudioTimePitchAlgorithmVarispeed");
    void** mediaTypeExport = (void**)GetProcAddress(g_avf, "AVCFMediaTypeAudio");
    // kCFTypeArrayCallBacks is a CFArrayCallBacks struct, not a pointer: the array
    // wants the struct's address. (Dereferencing it read the version field, 0, so
    // arrays were created with no retain/release callbacks at all.)
    void* callbacksExport = (void*)GetProcAddress(g_cf, "kCFTypeArrayCallBacks");

    if (varispeedExport) g_varispeed = *varispeedExport;
    if (mediaTypeExport) g_mediaTypeAudio = *mediaTypeExport;
    g_arrayCallbacks = callbacksExport;

    Log("Resolved SetRate=%p GetRate=%p mix=%p params=%p setPitch=%p setInput=%p "
        "setItemMix=%p getItemMix=%p seekToTime=%p varispeed=%p mediaType=%p",
        g_origSetRate, g_getRate, g_createMix, g_createParams, g_setPitch,
        g_setInputParams, g_setItemMix, g_getItemMix, g_seekToTime,
        g_varispeed, g_mediaTypeAudio);

    // Hook the functions themselves, not one module's import table, so every caller
    // is caught. Fall back to the import table if MinHook fails.
    bool setRateHooked = false;
    MH_STATUS init = MH_Initialize();
    if (init == MH_OK || init == MH_ERROR_ALREADY_INITIALIZED) {
        void* target = (void*)g_origSetRate;
        MH_STATUS c = target ? MH_CreateHook(target, (LPVOID)HookSetRate, (LPVOID*)&g_origSetRate) : MH_ERROR_NOT_EXECUTABLE;
        MH_STATUS e = c == MH_OK ? MH_EnableHook(target) : c;
        setRateHooked = e == MH_OK;
        Log("MinHook AVCFPlayerSetRate create=%d enable=%d", (int)c, (int)e);

        void* getTarget = (void*)g_getRate;
        GetRateFn trampoline = nullptr;
        MH_STATUS gc = getTarget ? MH_CreateHook(getTarget, (LPVOID)HookGetRate, (LPVOID*)&trampoline) : MH_ERROR_NOT_EXECUTABLE;
        if (gc == MH_OK) {
            g_getRate = trampoline; // our own calls skip the hook
            MH_STATUS ge = MH_EnableHook(getTarget);
            Log("MinHook AVCFPlayerGetRate create=%d enable=%d", (int)gc, (int)ge);
        } else Log("MinHook AVCFPlayerGetRate create=%d", (int)gc);
    } else Log("MinHook init failed status=%d", (int)init);

    if (!setRateHooked && g_main) {
        HookIat(g_main, "AVFoundationCF.dll", "AVCFPlayerSetRate",
                (void*)HookSetRate, (void**)&g_origSetRate);
    }

    HANDLE thread = CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);

    Log("Integrated modes ready. mode file=%ls", MODE_PATH);
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        // Pin the DLL: its hooks and watchdog thread point into this code.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (LPCWSTR)&DllMain, &pinned);
        InitRoot(instance);
        BuildPaths();
        InitializeCriticalSection(&g_cs);
        InitializeCriticalSection(&g_varispeedLock);
        InitializeCriticalSection(&g_playerLock);
        OpenLog();
        Log("================================================================");
        Log("Integrated modes probe attach pid=%lu", GetCurrentProcessId());
        HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    // No teardown on detach: the DLL is pinned, so detach only comes at process
    // exit, when the watchdog thread and hooks are still live.
    (void)reserved;
    return TRUE;
}
