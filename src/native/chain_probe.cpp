// The chain DLL: hooks Apple Music's audio and adds speed, pitch and the reverb room,
// with a safety limiter at the end.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ipc_names.h"
#include "paths.h"
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <vector>

#include "TwoStageFFTConvolver.h"
#include "MinHook.h"
#include "signalsmith-stretch.h" // pitch-only shift for tuning (keeps the song's speed)
#include "slow_reverb.h"          // slowed + reverb room below 1.0x
#include "width.h"                // mid/side width on the room output
#include "spread.h"               // headphone/speaker spread after the width
#include "separate.h"             // pan / clarity / punch slices after the spread
#include "peak_limit.h"           // look-ahead limiter at the very end

struct AudioBuffer {
    uint32_t mNumberChannels;
    uint32_t mDataByteSize;
    void* mData;
};

struct AudioBufferList {
    uint32_t mNumberBuffers;
    AudioBuffer mBuffers[1];
};

typedef int32_t (__cdecl* AudioUnitRenderFn)(void* unit, uint32_t* actionFlags,
                                              const void* timeStamp, uint32_t busNumber,
                                              uint32_t numberFrames, AudioBufferList* ioData);

static AudioUnitRenderFn g_audioUnitRender = nullptr;
static AudioUnitRenderFn g_origAudioUnitRender = nullptr;

struct AL_ASBD {
    double mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
};

typedef int32_t (__cdecl* AudioUnitGetPropertyFn)(void* unit, uint32_t propertyId,
                                                  uint32_t scope, uint32_t element,
                                                  void* outData, uint32_t* ioDataSize);

static AudioUnitGetPropertyFn g_audioGetProperty = nullptr;

static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs;
static CRITICAL_SECTION g_chainLock;

static fftconvolver::TwoStageFFTConvolver* g_convLeft = nullptr;
static fftconvolver::TwoStageFFTConvolver* g_convRight = nullptr;

// Silent frames at the start of the IR (CAP's pre-delay), for the warm-up hold.
static volatile LONG g_irLead = 0;
static const float IR_SILENCE = 1e-6f; // -120 dBFS

// Set by the render thread when it skipped the convolver because the chain is
// fully bypassed. The profile watcher then reloads the chain before un-bypassing,
// so stale echoes from before the bypass never play.
static volatile LONG g_wetSkipped = 0;
static uint32_t g_warmupLeft = 0;                    // render thread only
static const uint32_t WARMUP_EXTRA_FRAMES = 9600;    // ~200 ms of early echoes
static volatile LONG g_currentRate = 48000;
static volatile LONG g_detectedRate = 0;
static volatile LONG g_requestedPitchRate = 48000;
static volatile LONG g_pitchRateChangePending = 0;

static float* g_dryLeft = nullptr;
static float* g_dryRight = nullptr;
static float* g_wetLeft = nullptr;
static float* g_wetRight = nullptr;
static uint32_t g_bufferFrames = 0;

static float g_makeup = 2.0f;
static PeakLimiter g_finalLimiter;  // audio thread only
static LONG g_limited = 0;          // samples the final limiter turned down (log)
// Written by the profile watcher thread, read by the render thread. Keeping the
// bypass-file check off the render thread avoids disk I/O inside the audio callback.
static volatile LONG g_bypassFlag = 1; // always on: this build has no convolution room
// Room switch: no_room.flag = room off, while Width / Spread /
// Pan / Clarity / Punch keep working on the original song. Read by the watcher.
static volatile LONG g_roomOff = 0;
static volatile LONG g_irPeak = 0;        // where the IR's main hit sits (frames)
static const uint32_t ROOM_DELAY_MAX = 1 << 17;
static float g_roomDelayL[ROOM_DELAY_MAX], g_roomDelayR[ROOM_DELAY_MAX]; // audio thread only
static uint32_t g_roomDelayPos = 0;
static float g_roomMix = -1.0f;           // 1 = room, 0 = original (aligned); <0 = not set yet
static volatile LONG g_blocks = 0;
static volatile LONG g_clips = 0;
static volatile LONG g_totalClips = 0;


static wchar_t PITCH_MODE_PATH[MAX_PATH] = {0};
static wchar_t REVERB_PATH[MAX_PATH] = {0};
static wchar_t FORCE_RATE_PATH[MAX_PATH] = {0};
static wchar_t TUNE_PATH[MAX_PATH] = {0};
static wchar_t WIDTH_OFF_PATH[MAX_PATH] = {0};
static StereoWidener g_widener; // audio thread only
static wchar_t SPREAD_OFF_PATH[MAX_PATH] = {0};
static SpreadProcessor g_spread; // audio thread only
static wchar_t PANSHARP_OFF_PATH[MAX_PATH] = {0};
static wchar_t CLARITY_OFF_PATH[MAX_PATH] = {0};
static wchar_t PUNCH_OFF_PATH[MAX_PATH] = {0};
// Effects master switch: no_effects.flag turns all five effects off
// while their own flags (the per-switch choices) stay as they are.
static wchar_t EFFECTS_OFF_PATH[MAX_PATH] = {0};
static SeparationProcessor g_separate; // audio thread only

// This DLL lives in <package>\dist. Resolve all files relative to <package>
// so the same build works on any machine, drive, or folder name.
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
    RootPath(PITCH_MODE_PATH, MAX_PATH, L"assets\\modes\\mode.txt");
    RootPath(REVERB_PATH, MAX_PATH, L"assets\\modes\\reverb.txt");
    RootPath(FORCE_RATE_PATH, MAX_PATH, L"assets\\modes\\force_rate.txt");
    RootPath(TUNE_PATH, MAX_PATH, L"assets\\modes\\tune.txt");
    RootPath(WIDTH_OFF_PATH, MAX_PATH, L"assets\\modes\\no_width.flag");
    RootPath(SPREAD_OFF_PATH, MAX_PATH, L"assets\\modes\\no_spread.flag");
    RootPath(PANSHARP_OFF_PATH, MAX_PATH, L"assets\\modes\\no_pansharp.flag");
    RootPath(CLARITY_OFF_PATH, MAX_PATH, L"assets\\modes\\no_clarity.flag");
    RootPath(PUNCH_OFF_PATH, MAX_PATH, L"assets\\modes\\no_punch.flag");
    RootPath(EFFECTS_OFF_PATH, MAX_PATH, L"assets\\modes\\no_effects.flag");
}

// Concert-pitch tuning: tune.txt holds the reference A in Hz (e.g. "432.0").
// Missing or 440 = off. Pitch only, tempo unchanged, so lyrics stay in sync.
static const double TUNE_MIN_HZ = 415.0; // one semitone below 440
static const double TUNE_MAX_HZ = 466.0; // one semitone above 440
static volatile LONG g_requestedTuneMilliHz = 440000;
// A tuning-only change while the stage is already running is applied live (no
// reset, no fade), so dragging the slider glides instead of dropping out.
static volatile LONG g_tuneChangePending = 0;
static float g_tunePitch = 1.0f; // render thread only
static bool g_tune432 = false;   // render thread only: any tuning other than 440 is active
static bool ReadTextFile(const wchar_t* path, char* buffer, size_t size);

// Nightcore / Daycore speed stage.
//
// Apple Music accepts AVCFPlayerSetRate but its audio does not follow it, so the
// speed change happens here: in a speed mode the hook pulls ratio x as much source
// audio from the unit as it plays and resamples it (speed and pitch change
// together, the classic Nightcore sound). Render thread only.
// Pipeline: [Signalsmith pitch shift by p, only while tuning] -> SincResampler(r) -> FIFO.
// Net result: speed r, pitch r*p. (Replaced SoundTouch, which aliased the top end and left seams on chords.)
#include "sinc_resampler.h"
static SincResampler g_resampler;

// Spectral pitch shifter, used only while a tuning other than 440 Hz is active.
// It shifts pitch without changing length (1:1 in/out), so it has no slice seams
// the way SoundTouch's WSOLA did. splitComputation spreads each FFT over several
// callbacks so no single 10 ms block gets a CPU spike.
static signalsmith::stretch::SignalsmithStretch<float> g_stretch;
static float* g_stretchLeft = nullptr;
static float* g_stretchRight = nullptr;
static float g_pitchRatio = 1.0f;
static float* g_pitchInput = nullptr;
// Speed modes pull a varying number of source blocks per callback, so output is
// queued here and handed out in exact block sizes.
static const uint32_t PITCH_FIFO_FRAMES = 16384;
static const uint32_t PITCH_PRIME_FRAMES = 2048; // ~43 ms cushion
static const int MAX_PULLS_PER_CALLBACK = 4;
static float* g_pitchFifo = nullptr;
static uint32_t g_pitchFifoCount = 0;
// Read position inside g_pitchFifo. Consuming a block just moves this forward;
// the data is slid back to the front only when the writer runs out of room.
static uint32_t g_pitchFifoStart = 0;
static bool g_pitchPrimed = false;
// Speed from mode.txt: a ratio such as "0.981818" (the loader's slider), or the
// older words "nightcore" (1.25) / "daycore" (0.85) / "off". Millionths, 1000000 = 1.0x.
static volatile LONG g_requestedRatioMicro = 1000000;
static volatile LONG g_pitchChangePending = 0;
// The speed stage stays on while the slider moves, gliding g_pitchRatio toward the
// requested ratio a little every block (so a drag is one smooth sweep, not steps).
// Passing through 1.0x keeps it on (switching off there caused a cut-out while dragging).
// It switches off only after resting at exactly 1.0x for
// STAGE_REST_SECONDS. Render thread only.
static bool g_stageOn = false;
static uint32_t g_restFrames = 0;
static const double STAGE_REST_SECONDS = 1.5;
static const double GLIDE_SECONDS = 0.06; // time constant of the glide
static const double SPEED_MIN = 0.5;
static const double SPEED_MAX = 1.3; // the resampler's tables end here

static float* g_srcLeft = nullptr;
static float* g_srcRight = nullptr;
static bool g_speedActive = false;
static double g_srcTime = 0.0;   // our own contiguous sample clock for the pulls
static double g_srcDebt = 0.0;   // source frames owed to keep the average at ratio x
static uint32_t g_speedCalls = 0;
static uint32_t g_speedUnderruns = 0;
static uint32_t g_speedPullFailures = 0;
static int32_t g_lastPullStatus = 0;
static bool g_loggedNullBuffers = false;
static bool g_loggedNotEligible = false;

// Click-free transitions. Every hard cut (mode switch, speed-stage reset, FIFO
// underrun, bypass toggle) is turned into a short ramp. The ramp is applied to
// the chain INPUT, before the convolver, because the CAP stage has a ~201 ms
// pre-delay: a click fed into the convolver would come out after a fade on the
// output had already finished. Render thread only.
static const uint32_t FADE_FRAMES = 480;        // ~10 ms at 48 kHz
static const uint32_t BYPASS_FADE_FRAMES = 960; // ~20 ms
static float g_fadeGain = 1.0f;
static bool g_fadingOut = false;   // this block ramps to 0, then pending changes apply
static float g_bypassMix = -1.0f;  // 0 = wet, 1 = dry, < 0 = not initialised yet
static bool g_blockSelfFaded = false; // set by RenderAtSpeed for priming/underrun blocks

static const uint32_t kOutputIsSilence = 0x10; // kAudioUnitRenderAction_OutputIsSilence

static void ZeroStereo(AudioBufferList* ioData, uint32_t frames) {
    if (ioData->mBuffers[0].mData) memset(ioData->mBuffers[0].mData, 0, frames * sizeof(float));
    if (ioData->mBuffers[1].mData) memset(ioData->mBuffers[1].mData, 0, frames * sizeof(float));
}

// Ramps g_fadeGain toward 1 (or toward 0 when g_fadingOut) across the block.
static void ApplyFade(float* left, float* right, uint32_t frames) {
    if (!g_fadingOut && g_fadeGain >= 1.0f) return;
    float step = 1.0f / (float)FADE_FRAMES;
    if (g_fadingOut && frames > 0) {
        // Must reach silence by the end of this block.
        float needed = g_fadeGain / (float)frames;
        if (needed > step) step = needed;
    }
    for (uint32_t i = 0; i < frames; ++i) {
        if (g_fadingOut) {
            g_fadeGain -= step;
            if (g_fadeGain < 0.0f) g_fadeGain = 0.0f;
        } else {
            g_fadeGain += step;
            if (g_fadeGain > 1.0f) g_fadeGain = 1.0f;
        }
        left[i] *= g_fadeGain;
        right[i] *= g_fadeGain;
    }
}

struct AL_AudioTimeStamp {
    double mSampleTime;
    uint64_t mHostTime;
    double mRateScalar;
    uint64_t mWordClockTime;
    uint8_t mSMPTETime[24];
    uint32_t mFlags;
    uint32_t mReserved;
};
static_assert(sizeof(AL_AudioTimeStamp) == 64, "AudioTimeStamp layout");

struct AudioBufferList2 {
    uint32_t mNumberBuffers;
    AudioBuffer mBuffers[2];
};

// Log() is called from the audio render thread, so it never touches the disk:
// it only copies the line into a memory queue. LogFlusher writes the queue out
// every 250 ms. A full queue drops lines instead of blocking the audio.
static const size_t LOG_QUEUE_BYTES = 64 * 1024;
static char g_logQueue[LOG_QUEUE_BYTES];
static size_t g_logQueueLen = 0;
static volatile LONG g_logDropped = 0;
static const LONGLONG LOG_MAX_BYTES = 8LL * 1024 * 1024; // older lines go to chain.old.log

static void Log(const char* fmt, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    char buffer[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buffer, sizeof(buffer) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    // Truncated: vsnprintf's NUL sits at sizeof - 3, so stop before it.
    if (n > (int)sizeof(buffer) - 3) n = (int)sizeof(buffer) - 3;
    buffer[n++] = '\r';
    buffer[n++] = '\n';
    EnterCriticalSection(&g_cs);
    if (g_logQueueLen + (size_t)n <= LOG_QUEUE_BYTES) {
        memcpy(g_logQueue + g_logQueueLen, buffer, (size_t)n);
        g_logQueueLen += (size_t)n;
    } else {
        InterlockedIncrement(&g_logDropped);
    }
    LeaveCriticalSection(&g_cs);
}

static wchar_t g_logPath[MAX_PATH] = {};
static wchar_t g_logOldPath[MAX_PATH] = {};

// Past LOG_MAX_BYTES, chain.log becomes chain.old.log and a fresh log starts.
// Only the flusher writes to the file, so it can swap the handle safely.
static void RotateLogIfBig() {
    if (!g_logPath[0] || g_log == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(g_log, &size) || size.QuadPart <= LOG_MAX_BYTES) return;
    HANDLE old = g_log;
    g_log = INVALID_HANDLE_VALUE;
    CloseHandle(old);
    MoveFileExW(g_logPath, g_logOldPath, MOVEFILE_REPLACE_EXISTING);
    g_log = CreateFileW(g_logPath, FILE_APPEND_DATA,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

static DWORD WINAPI LogFlusher(LPVOID) {
    static char local[LOG_QUEUE_BYTES];
    for (unsigned tick = 1;; ++tick) {
        Sleep(250);
        if (tick % 40 == 0) RotateLogIfBig(); // every ~10 s
        EnterCriticalSection(&g_cs);
        size_t len = g_logQueueLen;
        if (len) memcpy(local, g_logQueue, len);
        g_logQueueLen = 0;
        LeaveCriticalSection(&g_cs);
        DWORD written = 0;
        if (g_log == INVALID_HANDLE_VALUE) continue;
        if (len) WriteFile(g_log, local, (DWORD)len, &written, nullptr);
        LONG dropped = InterlockedExchange(&g_logDropped, 0);
        if (dropped) {
            char note[96];
            int n = snprintf(note, sizeof(note), "(log queue full, %ld lines dropped)\r\n", dropped);
            if (n > 0) WriteFile(g_log, note, (DWORD)n, &written, nullptr);
        }
    }
    return 0;
}

static void OpenLog() {
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        lstrcatW(path, L"\\AppleMusicLabs");
        CreateDirectoryW(path, nullptr);
        lstrcatW(path, L"\\logs");
        CreateDirectoryW(path, nullptr);
        wchar_t oldPath[MAX_PATH];
        lstrcpyW(oldPath, path);
        lstrcatW(oldPath, L"\\chain.old.log");
        lstrcatW(path, L"\\chain.log");
        // Keep the log from growing forever: past 8 MB the current log becomes
        // chain.old.log (replacing the previous one) and a fresh log starts.
        WIN32_FILE_ATTRIBUTE_DATA info = {};
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &info)) {
            LONGLONG size = ((LONGLONG)info.nFileSizeHigh << 32) | info.nFileSizeLow;
            if (size > LOG_MAX_BYTES) MoveFileExW(path, oldPath, MOVEFILE_REPLACE_EXISTING);
        }
        lstrcpyW(g_logPath, path);
        lstrcpyW(g_logOldPath, oldPath);
        g_log = CreateFileW(path, FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (g_log == INVALID_HANDLE_VALUE) {
        wchar_t fallback[MAX_PATH];
        RootPath(fallback, MAX_PATH, L"dist\\chain.log");
        g_log = CreateFileW(fallback,
                            FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
}

static bool FileExists(const wchar_t* path) {
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Follows the song's sample rate (the pitch stage is set up per rate).
static void SetChainRate(int rate) {
    LONG previousRate = InterlockedExchange(&g_currentRate, rate);
    // Reset the pitch shifter only when the rate really changed.
    if (previousRate != rate) {
        InterlockedExchange(&g_requestedPitchRate, rate);
        InterlockedExchange(&g_pitchRateChangePending, 1);
    }
    Log("Chain rate %d", rate);
}

static void ResetSpeedState() {
    g_stretch.reset();
    g_resampler.Reset();
    g_pitchFifoCount = 0;
    g_pitchFifoStart = 0;
    g_pitchPrimed = false;
    g_speedActive = false;
    g_srcDebt = 0.0;
}

// Render thread: apply mode / sample-rate changes requested by the watcher threads.
static void ApplyPendingSpeedChanges() {
    if (InterlockedExchange(&g_pitchRateChangePending, 0)) {
        int pitchRate = (int)InterlockedCompareExchange(&g_requestedPitchRate, 0, 0); // plain atomic read
        if (pitchRate > 0) {
            g_stretch.presetDefault(2, (float)pitchRate, true);
            ResetSpeedState();
            Log("Speed stage sample rate=%d", pitchRate);
        }
    }

    if (InterlockedExchange(&g_pitchChangePending, 0)) {
        LONG micro = InterlockedCompareExchange(&g_requestedRatioMicro, 0, 0);
        double tuneHz = InterlockedCompareExchange(&g_requestedTuneMilliHz, 0, 0) / 1000.0;
        float tunePitch = (float)(tuneHz / 440.0);
        bool tune = fabsf(tunePitch - 1.0f) > 1e-5f;
        InterlockedExchange(&g_tuneChangePending, 0); // folded into this full apply
        float ratio = (float)(micro / 1e6);
        // setRate changes speed and pitch together (Nightcore/Daycore). setPitch on
        // top shifts pitch only, so 432 Hz keeps the song's speed (and its lyrics
        // timing). Source consumption stays at `ratio` either way.
        g_stretch.setTransposeFactor(tune ? tunePitch : 1.0f);
        g_resampler.SetRatio(ratio);
        ResetSpeedState();
        g_pitchRatio = ratio;
        g_tune432 = tune;
        g_tunePitch = tune ? tunePitch : 1.0f;
        g_stageOn = ratio != 1.0f || tune;
        g_restFrames = 0;
        Log("Speed stage %s, ratio=%.4f (speed and pitch x%.4f, %.4f semitones) tune=%.2f Hz",
            g_stageOn ? "on" : "off", ratio, ratio, 12.0f * log2f(ratio), tuneHz);
    }
}

// Run one block of source audio through the pitch stages and into the FIFO.
static void FeedSpeedStage(const float* left, const float* right, uint32_t frames) {
    DenormalGuard denormals;
    if (g_tune432) {
        const float* in[2] = {left, right};
        float* out[2] = {g_stretchLeft, g_stretchRight};
        g_stretch.process(in, static_cast<int>(frames), out, static_cast<int>(frames));
        left = g_stretchLeft;
        right = g_stretchRight;
    }
    for (uint32_t i = 0; i < frames; ++i) {
        g_pitchInput[i * 2 + 0] = left[i];
        g_pitchInput[i * 2 + 1] = right[i];
    }
    g_resampler.Process(g_pitchInput, frames, [](const float* data, uint32_t got) {
        if (g_pitchFifoStart > 0 && g_pitchFifoStart + g_pitchFifoCount + got > PITCH_FIFO_FRAMES) {
            memmove(g_pitchFifo, g_pitchFifo + (size_t)g_pitchFifoStart * 2,
                    (size_t)g_pitchFifoCount * 2 * sizeof(float));
            g_pitchFifoStart = 0;
        }
        uint32_t room = PITCH_FIFO_FRAMES - g_pitchFifoStart - g_pitchFifoCount;
        uint32_t take = got < room ? got : room;
        memcpy(g_pitchFifo + (size_t)(g_pitchFifoStart + g_pitchFifoCount) * 2, data,
               (size_t)take * 2 * sizeof(float));
        g_pitchFifoCount += take;
    });
}

// Speed-mode render: pull source at ratio x the output rate, resample, and write
// exactly numberFrames of output into the caller's buffers.
static HANDLE g_rateMuteEvent = nullptr; // raised by the modes DLL around each rate change

static int64_t QpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// Locally uploaded files do not reach AudioUnitRender. Apple's player hands the
// output unit ONE interleaved stereo float buffer through an app-side render
// callback instead. HookLocalCallback turns that into the planar pair the chain
// works on, and PullSource is how the chain (and the speed stage) asks for source
// audio in either case. Render thread only.
static AudioUnitRenderFn g_origLocalCb = nullptr; // same shape, first arg is the refcon
static bool g_localMode = false;
static void* g_localRefcon = nullptr;
static volatile LONGLONG g_lastUnitRenderQpc = 0;
static float* g_localIn = nullptr;  // interleaved scratch, 2 * g_bufferFrames
static float* g_localL = nullptr;   // planar scratch the chain processes in place
static float* g_localR = nullptr;

static int32_t PullSource(void* unit, uint32_t* flags, const void* ts, uint32_t bus,
                          uint32_t frames, AudioBufferList* io) {
    if (!g_localMode) return g_origAudioUnitRender(unit, flags, ts, bus, frames, io);
    if (!g_origLocalCb || !g_localIn || frames == 0 || frames > g_bufferFrames ||
        io->mNumberBuffers < 2 || !io->mBuffers[0].mData || !io->mBuffers[1].mData) {
        return -1;
    }
    AudioBufferList il = {};
    il.mNumberBuffers = 1;
    il.mBuffers[0].mNumberChannels = 2;
    il.mBuffers[0].mDataByteSize = frames * 2 * (uint32_t)sizeof(float);
    il.mBuffers[0].mData = g_localIn;
    int32_t status = g_origLocalCb(g_localRefcon, flags, ts, bus, frames, &il);
    if (status != 0) return status;
    // A render callback may point the list at its own memory instead of ours.
    const float* src = (const float*)il.mBuffers[0].mData;
    float* l = (float*)io->mBuffers[0].mData;
    float* r = (float*)io->mBuffers[1].mData;
    if (!src) {
        memset(l, 0, frames * sizeof(float));
        memset(r, 0, frames * sizeof(float));
    } else {
        for (uint32_t i = 0; i < frames; ++i) {
            l[i] = src[i * 2];
            r[i] = src[i * 2 + 1];
        }
    }
    return 0;
}

// Gap bridge. When Apple Music's player gets a new rate it resyncs and hands
// over ~83 ms of silence (measured), heard as a stutter.
// The modes DLL raises the RateMute event ~120 ms before it sets the rate. Here
// that event makes the speed stage pull ahead, saving ~140 ms of music in the
// FIFO, and while it is raised silent pulls are dropped instead of played, so the
// saved music plays straight through the gap. Afterwards the FIFO is eased back
// to its usual level by pulling slightly less (nothing is skipped).
static bool g_bridging = false;
static bool g_lastPullSilent = false;   // source is paused / between songs
static uint32_t g_bridgeDropped = 0;    // silent frames dropped in this bridge
static const double BRIDGE_SECONDS = 0.14;
// The player also fades out over ~8 ms just before the gap and back in over ~8 ms
// after it. While bridging, each pulled block is held back one pull: when the gap
// starts, the held (fading-out) block is dropped; the first block after the gap
// (fading in) is dropped too; and the music either side is joined with a short
// equal-power crossfade inside the FIFO, so no dip and no click remain.
static const uint32_t BRIDGE_MAX_BLOCK = 4096;
static float g_bridgeHeldL[BRIDGE_MAX_BLOCK];
static float g_bridgeHeldR[BRIDGE_MAX_BLOCK];
static uint32_t g_bridgeHeldFrames = 0;  // 0 = nothing held
static bool g_bridgeInGap = false;       // inside the silent gap
static bool g_bridgeDropNext = false;    // next audible block is the fade-in: drop it
static bool g_bridgeJoinNext = false;    // next fed block gets crossfaded onto the FIFO tail
static const uint32_t BRIDGE_XFADE = 256; // frames (~5.8 ms at 44.1 kHz)

// Feeds a block; when a join is due, crossfades its start over the FIFO's tail.
static void BridgeFeed(const float* l, const float* r, uint32_t frames) {
    const uint32_t before = g_pitchFifoCount;
    FeedSpeedStage(l, r, frames);
    if (!g_bridgeJoinNext) return;
    g_bridgeJoinNext = false;
    const uint32_t added = g_pitchFifoCount - before;
    uint32_t x = BRIDGE_XFADE;
    if (x > before) x = before;
    if (x > added) x = added;
    if (x == 0) return;
    float* tail = g_pitchFifo + (size_t)(g_pitchFifoStart + before - x) * 2;
    const float* head = g_pitchFifo + (size_t)(g_pitchFifoStart + before) * 2;
    for (uint32_t j = 0; j < x; ++j) {
        const float t = ((float)j + 0.5f) / (float)x;
        const float fadeIn = sinf(t * 1.5707963f);
        const float fadeOut = cosf(t * 1.5707963f);
        tail[j * 2 + 0] = tail[j * 2 + 0] * fadeOut + head[j * 2 + 0] * fadeIn;
        tail[j * 2 + 1] = tail[j * 2 + 1] * fadeOut + head[j * 2 + 1] * fadeIn;
    }
    // Close up the overlap: the rest of the new block moves back by x frames.
    memmove(g_pitchFifo + (size_t)(g_pitchFifoStart + before) * 2,
            g_pitchFifo + (size_t)(g_pitchFifoStart + before + x) * 2,
            (size_t)(added - x) * 2 * sizeof(float));
    g_pitchFifoCount -= x;
}

static int32_t RenderAtSpeed(void* unit, uint32_t* actionFlags, const void* timeStamp,
                             uint32_t busNumber, uint32_t numberFrames,
                             AudioBufferList* ioData) {
    const AL_AudioTimeStamp* callerTs = (const AL_AudioTimeStamp*)timeStamp;
    static bool s_rateMuteTried = false; // one try: do not retry on every callback
    if (!g_rateMuteEvent && !s_rateMuteTried) {
        s_rateMuteTried = true;
        g_rateMuteEvent = CreateEventW(nullptr, TRUE, FALSE, AML_IPC_RATE_MUTE);
    }
    const bool bridgeEvent = g_rateMuteEvent && WaitForSingleObject(g_rateMuteEvent, 0) == WAIT_OBJECT_0;
    if (!g_speedActive) {
        g_srcTime = callerTs ? callerTs->mSampleTime : 0.0;
        g_srcDebt = 0.0;
        g_speedActive = true;
        Log("Speed stage engaged ratio=%.3f startSampleTime=%.0f", g_pitchRatio, g_srcTime);
    }

    AL_AudioTimeStamp ts = {};
    if (callerTs) ts = *callerTs;
    else ts.mFlags = 1; // kAudioTimeStampSampleTimeValid

    g_srcDebt += (double)numberFrames * g_pitchRatio;
    int pulls = 0;

    if (bridgeEvent && !g_bridging) {
        g_bridging = true;
        g_bridgeDropped = 0;
        g_bridgeHeldFrames = 0;
        g_bridgeInGap = false;
        g_bridgeDropNext = false;
        g_bridgeJoinNext = false;
        LONG rate = InterlockedCompareExchange(&g_detectedRate, 0, 0);
        if (rate <= 0) rate = 48000;
        double cushion = BRIDGE_SECONDS * rate;
        double room = (double)PITCH_FIFO_FRAMES - g_pitchFifoCount - 8.0 * numberFrames;
        if (cushion > room) cushion = room > 0 ? room : 0;
        g_srcDebt += cushion * g_pitchRatio;
        Log("Bridge: saving %.0f frames ahead of the player rate change (fifo=%u)", cushion, g_pitchFifoCount);
    } else if (!bridgeEvent && g_bridging) {
        g_bridging = false;
        if (g_bridgeHeldFrames) {
            BridgeFeed(g_bridgeHeldL, g_bridgeHeldR, g_bridgeHeldFrames);
            g_bridgeHeldFrames = 0;
        }
        g_bridgeJoinNext = false;
        Log("Bridge: done, dropped %u silent frames (fifo=%u)", g_bridgeDropped, g_pitchFifoCount);
    }
    // Ease any extra cushion away by pulling a little less (nothing is skipped).
    if (!g_bridging && g_pitchPrimed && g_pitchFifoCount > PITCH_PRIME_FRAMES + 2 * numberFrames) {
        g_srcDebt -= numberFrames * 0.15 * g_pitchRatio;
    }

    // The caller normally supplies its own buffers. If it does not, the unit has to
    // render into the caller's list once so we have somewhere to write the output.
    if (!ioData->mBuffers[0].mData || !ioData->mBuffers[1].mData) {
        if (!g_loggedNullBuffers) {
            g_loggedNullBuffers = true;
            Log("Speed stage: caller passed null buffers, pulling into caller list (Daycore cannot fully slow down)");
        }
        ts.mSampleTime = g_srcTime;
        int32_t status = PullSource(unit, actionFlags, &ts, busNumber, numberFrames, ioData);
        if (status != 0 || !ioData->mBuffers[0].mData || !ioData->mBuffers[1].mData) return status;
        if (actionFlags && (*actionFlags & kOutputIsSilence)) ZeroStereo(ioData, numberFrames);
        FeedSpeedStage((float*)ioData->mBuffers[0].mData, (float*)ioData->mBuffers[1].mData, numberFrames);
        g_srcTime += numberFrames;
        g_srcDebt -= numberFrames;
        pulls++;
    }

    while (g_srcDebt >= (double)numberFrames && pulls < MAX_PULLS_PER_CALLBACK) {
        AudioBufferList2 local = {};
        local.mNumberBuffers = 2;
        local.mBuffers[0].mNumberChannels = 1;
        local.mBuffers[0].mDataByteSize = numberFrames * sizeof(float);
        local.mBuffers[0].mData = g_srcLeft;
        local.mBuffers[1].mNumberChannels = 1;
        local.mBuffers[1].mDataByteSize = numberFrames * sizeof(float);
        local.mBuffers[1].mData = g_srcRight;

        ts.mSampleTime = g_srcTime;
        uint32_t flags = 0;
        int32_t status = PullSource(unit, &flags, &ts, busNumber, numberFrames,
                                    (AudioBufferList*)&local);
        if (status != 0) {
            g_lastPullStatus = status;
            if (g_speedPullFailures++ < 5) Log("Speed stage pull failed status=%d", status);
            g_srcDebt = 0.0;
            break;
        }

        // A source that has nothing to play (song ended, skip, pause) sets the
        // silence flag and may leave the buffer untouched, which would feed the
        // previous pull into the speed stage a second time (an audible stutter).
        if (flags & kOutputIsSilence) {
            memset(g_srcLeft, 0, numberFrames * sizeof(float));
            memset(g_srcRight, 0, numberFrames * sizeof(float));
        }
        const bool silent = (flags & kOutputIsSilence) != 0;

        const float* pl = (const float*)local.mBuffers[0].mData;
        const float* pr = (const float*)local.mBuffers[1].mData;
        if (!g_bridging || g_lastPullSilent || numberFrames > BRIDGE_MAX_BLOCK) {
            FeedSpeedStage(pl, pr, numberFrames);
        } else if (silent) {
            // The resync gap: drop it, and the held block that fades into it.
            // Ask for the same source time again next pull, in case the player
            // hands back the music for that time once it has resynced.
            g_srcTime -= numberFrames;
            g_bridgeDropped += numberFrames;
            if (g_bridgeHeldFrames) {
                g_bridgeDropped += g_bridgeHeldFrames;
                g_bridgeHeldFrames = 0;
            }
            if (!g_bridgeInGap) {
                g_bridgeInGap = true;
                g_bridgeDropNext = true;
                g_bridgeJoinNext = true;
            }
        } else if (g_bridgeDropNext) {
            g_bridgeDropped += numberFrames; // the player's fade back in
            g_bridgeDropNext = false;
            g_bridgeInGap = false;
        } else {
            if (g_bridgeHeldFrames) BridgeFeed(g_bridgeHeldL, g_bridgeHeldR, g_bridgeHeldFrames);
            memcpy(g_bridgeHeldL, pl, numberFrames * sizeof(float));
            memcpy(g_bridgeHeldR, pr, numberFrames * sizeof(float));
            g_bridgeHeldFrames = numberFrames;
        }
        if (!(silent && g_bridging)) g_lastPullSilent = silent;
        g_srcTime += numberFrames;
        g_srcDebt -= numberFrames;
        pulls++;
    }
    if (!g_bridging && g_srcDebt > (double)numberFrames * 2) g_srcDebt = (double)numberFrames * 2;

    // Hold back output until there is a cushion, so uneven pulls never leave
    // a block short.
    if (!g_pitchPrimed && g_pitchFifoCount >= PITCH_PRIME_FRAMES) g_pitchPrimed = true;
    bool haveBlock = g_pitchPrimed && g_pitchFifoCount >= numberFrames;
    // On an underrun, play what is left with a ramp down instead of cutting to
    // silence mid-waveform.
    uint32_t available = haveBlock ? numberFrames : 0;
    float tailStep = 0.0f;
    if (g_pitchPrimed && !haveBlock) {
        g_pitchPrimed = false;
        g_speedUnderruns++;
        Log("Speed stage underrun, re-priming (fifo=%u needed=%u)", g_pitchFifoCount, numberFrames);
        available = g_pitchFifoCount;
        if (available > 0) tailStep = g_fadeGain / (float)available;
    }

    float* left = (float*)ioData->mBuffers[0].mData;
    float* right = (float*)ioData->mBuffers[1].mData;
    const float* fifo = g_pitchFifo + (size_t)g_pitchFifoStart * 2;
    float tailGain = g_fadeGain;
    for (uint32_t i = 0; i < numberFrames; ++i) {
        if (i < available) {
            float g = 1.0f;
            if (!haveBlock) {
                tailGain -= tailStep;
                if (tailGain < 0.0f) tailGain = 0.0f;
                g = tailGain;
            }
            left[i] = fifo[i * 2 + 0] * g;
            right[i] = fifo[i * 2 + 1] * g;
        } else {
            left[i] = 0.0f;
            right[i] = 0.0f;
        }
    }
    if (available > 0) {
        g_pitchFifoCount -= available;
        g_pitchFifoStart = g_pitchFifoCount ? g_pitchFifoStart + available : 0;
    }
    // Whenever this block ended in silence (priming or underrun), the next real
    // audio has to ramp in from zero. The block already shaped its own tail, so
    // the hook must not fade it a second time.
    if (!haveBlock) {
        g_fadeGain = 0.0f;
        g_blockSelfFaded = true;
    }

    ioData->mBuffers[0].mDataByteSize = numberFrames * sizeof(float);
    ioData->mBuffers[1].mDataByteSize = numberFrames * sizeof(float);
    if (actionFlags) *actionFlags &= ~0x10u; // clear kAudioUnitRenderAction_OutputIsSilence

    if ((++g_speedCalls % 1000) == 1) {
        Log("SPEED calls=%u ratio=%.3f pulls=%d fifo=%u debt=%.1f underruns=%u pullFailures=%u lastStatus=%d",
            g_speedCalls, g_pitchRatio, pulls, g_pitchFifoCount, g_srcDebt,
            g_speedUnderruns, g_speedPullFailures, g_lastPullStatus);
    }
    return 0;
}

// Slowed + reverb: below 1.0x a room reverb fades in, full at 0.85x and slower
// (REVERB_WET of the reverb's own loudness, dry turned down a touch to make room).
// Above 1.0x it fades out and its tail rings down. Render thread only.
static SlowReverb g_slowReverb;
static float g_reverbMix = 0.0f;
static bool g_reverbRunning = false;
static const float REVERB_WET = 0.22f;
static const float REVERB_DRY_DUCK = 0.08f;
static const float REVERB_FULL_AT = 0.85f;
// Room switch (assets\modes\reverb.txt: 0 = off, 1 = Extra, 2 = Reverb, the same room turned down): the slowed + reverb room at a set amount
// at any speed, including 1.0x. Set by PitchModeWatcher, read by the render threads.
static volatile LONG g_extraReverb = 0;
static const float REVERB_SOFT = 0.45f; // about 7 dB below Extra
// Amount the Room switch asks for; slowed songs can still ask for more.
static float RoomReverbAmount() {
    const LONG room = InterlockedCompareExchange(&g_extraReverb, 0, 0);
    return room == 1 ? 1.0f : room == 2 ? REVERB_SOFT : 0.0f;
}

// Returns true when the processed block contains any non-zero sample (for
// example the reverb tail after the source has gone silent).
// The room (convolution) keeps the last ~0.7 s of sound ringing inside it.
// When playback stops and something new starts (shuffle, skip, resume after a
// pause), that stored tail of the old song would play over the new one. Flushing
// pushes silence through it so it starts empty. Set from the render hook.
static bool g_convFlushPending = false;

static void FlushConvolvers() {
    static float s_zero[1024];
    static float s_sink[1024];
    EnterCriticalSection(&g_chainLock);
    if (g_convLeft && g_convRight) {
        uint32_t left = 4096;
        while (left > 0) {
            uint32_t n = left < 1024 ? left : 1024;
            g_convLeft->process(s_zero, s_sink, n);
            g_convRight->process(s_zero, s_sink, n);
            left -= n;
        }
    }
    LeaveCriticalSection(&g_chainLock);
    g_reverbRunning = false;
    g_reverbMix = 0.0f;
}

static bool ProcessBuffers(AudioBufferList* ioData, uint32_t numberFrames) {
    if (!ioData || ioData->mNumberBuffers < 2) return false;
    DenormalGuard denormals;
    if (g_convFlushPending) {
        g_convFlushPending = false;
        FlushConvolvers();
    }

    uint32_t frames = ioData->mBuffers[0].mDataByteSize / sizeof(float);
    if (frames == 0 || frames > numberFrames) frames = numberFrames;
    if (frames > g_bufferFrames) return false;

    float* left = (float*)ioData->mBuffers[0].mData;
    float* right = (float*)ioData->mBuffers[1].mData;
    if (!left || !right) return false;

    memcpy(g_dryLeft, left, frames * sizeof(float));
    memcpy(g_dryRight, right, frames * sizeof(float));

    const bool bypass = InterlockedCompareExchange(&g_bypassFlag, 0, 0) != 0;
    if (g_bypassMix < 0.0f) g_bypassMix = bypass ? 1.0f : 0.0f; // no fade on the very first block
    // Fully bypassed (crossfade finished): the wet signal is not heard, so skip
    // the convolution entirely. The watcher reloads the chain before un-bypassing.
    const bool skipWet = bypass && g_bypassMix >= 1.0f;
    // A freshly reloaded chain is silent until its pre-delay and early echoes
    // fill in. After a skip, stay on dry while it warms up, then crossfade.
    static bool s_wasSkipping = false;
    if (!skipWet && s_wasSkipping) {
        uint32_t lead = (uint32_t)InterlockedCompareExchange(&g_irLead, 0, 0);
        g_warmupLeft = lead + WARMUP_EXTRA_FRAMES;
    }
    s_wasSkipping = skipWet;
    const float bypassTarget = (bypass || g_warmupLeft > 0) ? 1.0f : 0.0f;

    float makeup = 1.0f;
    if (skipWet) {
        memset(g_wetLeft, 0, frames * sizeof(float));
        memset(g_wetRight, 0, frames * sizeof(float));
        InterlockedExchange(&g_wetSkipped, 1);
    } else {
        EnterCriticalSection(&g_chainLock);
        if (g_convLeft && g_convRight) {
            g_convLeft->process(left, g_wetLeft, frames);
            g_convRight->process(right, g_wetRight, frames);
            makeup = g_makeup;
        } else {
            memset(g_wetLeft, 0, frames * sizeof(float));
            memset(g_wetRight, 0, frames * sizeof(float));
        }
        LeaveCriticalSection(&g_chainLock);
    }

    double drySum = 0.0;
    double convSum = 0.0;
    double outSum = 0.0;
    double diffSum = 0.0;
    float peak = 0.0f;
    LONG clips = 0;
    LONG limited = 0;
    const float bypassStep = 1.0f / (float)BYPASS_FADE_FRAMES;
    float outPeak = 0.0f;
    // The limiter runs at the real output rate; the IR rate can differ (88.2 kHz
    // playback uses the 96 kHz IR, a forced rate overrides both).
    LONG rateForLimiter = InterlockedCompareExchange(&g_detectedRate, 0, 0);
    if (rateForLimiter <= 0) rateForLimiter = InterlockedCompareExchange(&g_currentRate, 0, 0);
    const float sampleRate = (float)rateForLimiter;
    // Level statistics only feed the log, which writes every 100th block.
    const LONG block = InterlockedIncrement(&g_blocks);
    const bool stats = block <= 5 || (block % 100) == 0;

    // Slowed + reverb amount from the (gliding) speed ratio.
    float reverbTarget = 0.0f;
    if (g_stageOn && g_pitchRatio < 1.0f) {
        reverbTarget = (1.0f - g_pitchRatio) / (1.0f - REVERB_FULL_AT);
        if (reverbTarget > 1.0f) reverbTarget = 1.0f;
    }
    reverbTarget = fmaxf(reverbTarget, RoomReverbAmount());
    // Keep running until the mix has faded out and the tail has had ~3 s to die.
    static uint32_t s_reverbQuietFrames = 0;
    if (reverbTarget > 0.0f) {
        s_reverbQuietFrames = 0;
        if (!g_reverbRunning || g_slowReverb.Rate() != sampleRate) {
            g_slowReverb.Setup(sampleRate > 0.0f ? sampleRate : 48000.0f); // fresh, silent room
            g_reverbRunning = true;
        }
    } else if (g_reverbRunning && g_reverbMix < 1e-4f) {
        s_reverbQuietFrames += frames;
        if (s_reverbQuietFrames > (uint32_t)(3.0f * (sampleRate > 0.0f ? sampleRate : 48000.0f))) {
            g_reverbRunning = false;
            g_reverbMix = 0.0f;
        }
    }
    const bool widthOn = InterlockedCompareExchange(&g_widthOff, 0, 0) == 0;
    const float roomTarget = InterlockedCompareExchange(&g_roomOff, 0, 0) ? 0.0f : 1.0f;
    const float roomStep = 1.0f / (0.040f * (sampleRate > 0.0f ? sampleRate : 48000.0f));
    const uint32_t roomDelay = (uint32_t)InterlockedCompareExchange(&g_irPeak, 0, 0);
    const int spreadMode = InterlockedCompareExchange(&g_spreadOff, 0, 0) ? SPREAD_OFF
                         : (int)InterlockedCompareExchange(&g_outputKind, 0, 0);
    const bool panOn = InterlockedCompareExchange(&g_panSharpOff, 0, 0) == 0;
    const bool clarityOn = InterlockedCompareExchange(&g_clarityOff, 0, 0) == 0;
    const bool punchOn = InterlockedCompareExchange(&g_punchOff, 0, 0) == 0;
    const float reverbSmooth =1.0f - expf(-1.0f / (0.25f * (sampleRate > 0.0f ? sampleRate : 48000.0f)));

    for (uint32_t i = 0; i < frames; ++i) {
        float dryL = g_dryLeft[i];
        float dryR = g_dryRight[i];
        float convL = g_wetLeft[i] * makeup;
        float convR = g_wetRight[i] * makeup;
        if (!skipWet) {
        // Room off: the original song, delayed to line up with the room's main
        // hit, so switching glides (40 ms) without a jump in time. The effects
        // below then work on it exactly as they do on the room.
        {
            g_roomDelayL[g_roomDelayPos] = dryL;
            g_roomDelayR[g_roomDelayPos] = dryR;
            const uint32_t back = (g_roomDelayPos + ROOM_DELAY_MAX - roomDelay) & (ROOM_DELAY_MAX - 1);
            g_roomDelayPos = (g_roomDelayPos + 1) & (ROOM_DELAY_MAX - 1);
            if (g_roomMix < 0.0f) g_roomMix = roomTarget;
            if (g_roomMix < roomTarget) { g_roomMix += roomStep; if (g_roomMix > roomTarget) g_roomMix = roomTarget; }
            else if (g_roomMix > roomTarget) { g_roomMix -= roomStep; if (g_roomMix < roomTarget) g_roomMix = roomTarget; }
            if (g_roomMix < 1.0f) {
                convL = convL * g_roomMix + g_roomDelayL[back] * (1.0f - g_roomMix);
                convR = convR * g_roomMix + g_roomDelayR[back] * (1.0f - g_roomMix);
            }
        }
        // Width on the room side only (bypass stays bit-exact dry), before the
        // limiter so it sees the final level.
        g_widener.Process(convL, convR, sampleRate, widthOn);
        g_spread.Process(convL, convR, sampleRate, spreadMode);
        g_separate.Process(convL, convR, sampleRate, panOn, clarityOn, punchOn);
        }

        float absolute = fabsf(convL);
        if (fabsf(convR) > absolute) absolute = fabsf(convR);
        if (absolute > peak) peak = absolute;

        // No gain riding here: the look-ahead limiter at the end of the chain
        // (g_finalLimiter) handles every peak, and it does it cleanly.
        const float gain = 1.0f;

        // Crossfade between wet and dry instead of switching hard: the wet path is
        // ~201 ms behind the dry one, so a hard switch is a jump in the music.
        if (g_bypassMix < bypassTarget) {
            g_bypassMix += bypassStep;
            if (g_bypassMix > bypassTarget) g_bypassMix = bypassTarget;
        } else if (g_bypassMix > bypassTarget) {
            g_bypassMix -= bypassStep;
            if (g_bypassMix < bypassTarget) g_bypassMix = bypassTarget;
        }

        float outL;
        float outR;
        if (g_bypassMix >= 1.0f) {        // fully bypassed: bit-exact dry
            outL = dryL;
            outR = dryR;
        } else if (g_bypassMix <= 0.0f) { // fully wet
            outL = convL * gain;
            outR = convR * gain;
        } else {
            outL = convL * gain * (1.0f - g_bypassMix) + dryL * g_bypassMix;
            outR = convR * gain * (1.0f - g_bypassMix) + dryR * g_bypassMix;
        }

        if (g_reverbRunning) {
            g_reverbMix += (reverbTarget - g_reverbMix) * reverbSmooth;
            float wetL, wetR;
            g_slowReverb.Process(outL, outR, wetL, wetR);
            const float duck = 1.0f - REVERB_DRY_DUCK * g_reverbMix;
            outL = outL * duck + wetL * REVERB_WET * g_reverbMix;
            outR = outR * duck + wetR * REVERB_WET * g_reverbMix;
        }


        // Final look-ahead limiter: catches peaks from the room, width, punch and
        // Extra Reverb alike. Off (gain 1) when fully bypassed with no reverb.
        const bool limitActive = g_bypassMix < 1.0f || g_reverbRunning;
        if (g_finalLimiter.Process(outL, outR, sampleRate, limitActive)) limited++;
        if (fabsf(outL) > 1.0f || fabsf(outR) > 1.0f) clips++; // should stay 0

        if (stats) {
            drySum += (double)dryL * dryL + (double)dryR * dryR;
            convSum += (double)convL * convL + (double)convR * convR;
            outSum += (double)outL * outL + (double)outR * outR;
            double dl = (double)(outL - dryL);
            double dr = (double)(outR - dryR);
            diffSum += dl * dl + dr * dr;
        }

        left[i] = outL;
        right[i] = outR;
        if (fabsf(outL) > outPeak) outPeak = fabsf(outL);
        if (fabsf(outR) > outPeak) outPeak = fabsf(outR);
    }

    if (g_warmupLeft) g_warmupLeft = g_warmupLeft > frames ? g_warmupLeft - frames : 0;
    InterlockedExchangeAdd(&g_clips, clips);
    if (limited) InterlockedExchangeAdd(&g_limited, limited);
    if (clips) InterlockedExchangeAdd(&g_totalClips, clips);

    if (stats) {
        double divisor = (double)frames * 2.0;
        double dryRms = sqrt(drySum / divisor);
        double convRms = sqrt(convSum / divisor);
        double outRms = sqrt(outSum / divisor);
        double diffRms = sqrt(diffSum / divisor);
        Log("CHAIN block=%ld bypass=%d frames=%u dryRms=%.8f convRms=%.8f outRms=%.8f "
            "diffRms=%.8f peak=%.8f clips=%ld totalClips=%ld totalLimited=%ld",
            block, (int)bypass, frames, dryRms, convRms, outRms, diffRms,
            peak, clips,
            (LONG)InterlockedCompareExchange(&g_totalClips, 0, 0),
            (LONG)InterlockedCompareExchange(&g_limited, 0, 0));
    }

    return outPeak > 0.0f;
}

// Dolby Atmos and other multichannel streams arrive in a different buffer layout
// than the stereo one this chain handles, so they pass through untouched. Log
// each distinct layout once so the Atmos path can be identified from chain.log.
static void LogUnhandledLayout(const AudioBufferList* ioData, uint32_t numberFrames) {
    static uint32_t seen[8];
    static int seenCount = 0;
    if (!ioData || seenCount >= 8) return;
    uint32_t buffers = ioData->mNumberBuffers;
    uint32_t channels0 = buffers > 0 ? ioData->mBuffers[0].mNumberChannels : 0;
    uint32_t bytes0 = buffers > 0 ? ioData->mBuffers[0].mDataByteSize : 0;
    uint32_t signature = (buffers & 0xFF) | ((channels0 & 0xFF) << 8) |
                         ((numberFrames > g_bufferFrames ? 1u : 0u) << 16);
    for (int i = 0; i < seenCount; ++i) {
        if (seen[i] == signature) return;
    }
    seen[seenCount++] = signature;
    Log("Unhandled render layout (passed through): buffers=%u channels0=%u bytes0=%u frames=%u",
        buffers, channels0, bytes0, numberFrames);
}

extern "C" int32_t HookAudioUnitRender(void* unit, uint32_t* actionFlags,
                                       const void* timeStamp, uint32_t busNumber,
                                       uint32_t numberFrames, AudioBufferList* ioData) {
    if (!g_origAudioUnitRender) return -1;

    // The stereo float layout this probe handles, checked before rendering so the
    // speed stage can decide how much source to pull.
    const bool stereoLayout =
        ioData && numberFrames > 0 && numberFrames <= g_bufferFrames &&
        ioData->mNumberBuffers == 2 &&
        ioData->mBuffers[0].mNumberChannels == 1 &&
        ioData->mBuffers[1].mNumberChannels == 1;

    // Streamed songs come through here; the local-file callback hook stands down
    // while this is active so audio is never processed twice.
    if (stereoLayout && !g_localMode) g_lastUnitRenderQpc = QpcNow();

    if (!stereoLayout) {
        LogUnhandledLayout(ioData, numberFrames);
    } else {
        // A mode or sample-rate change resets the speed stage, which would cut the
        // waveform mid-cycle. Spend one block fading out with the old settings,
        // then apply the change on the next block and fade back in.
        if (InterlockedCompareExchange(&g_tuneChangePending, 0, 0) != 0 &&
            InterlockedCompareExchange(&g_pitchChangePending, 0, 0) == 0 && !g_fadingOut) {
            double tuneHz = InterlockedCompareExchange(&g_requestedTuneMilliHz, 0, 0) / 1000.0;
            float tunePitch = (float)(tuneHz / 440.0);
            bool tuneOn = fabsf(tunePitch - 1.0f) > 1e-5f;
            const bool stageWas = g_stageOn;
            const bool stageNow = g_stageOn || tuneOn;
            InterlockedExchange(&g_tuneChangePending, 0);
            // Moving between two tunings retunes live. Turning tuning on or off
            // adds or removes the pitch shifter, which needs the faded reset.
            if (stageWas && stageNow && g_tune432 && tuneOn) {
                g_stretch.setTransposeFactor(tunePitch);
                g_tune432 = tuneOn;
                g_tunePitch = tuneOn ? tunePitch : 1.0f;
            } else {
                // The stage switches on or off: needs the full fade + reset path.
                InterlockedExchange(&g_pitchChangePending, 1);
            }
        }
        // Speed slider: glide while the stage runs; switch it on (faded, below)
        // when a speed is asked for; switch it off only after resting at 1.0x.
        if (!g_fadingOut && InterlockedCompareExchange(&g_pitchChangePending, 0, 0) == 0) {
            const float target = (float)(InterlockedCompareExchange(&g_requestedRatioMicro, 0, 0) / 1e6);
            if (g_stageOn) {
                LONG rate = InterlockedCompareExchange(&g_detectedRate, 0, 0);
                if (rate <= 0) rate = 48000;
                const float k = 1.0f - expf(-(float)numberFrames / (float)(GLIDE_SECONDS * rate));
                float next = g_pitchRatio + (target - g_pitchRatio) * k;
                if (fabsf(target - next) < 2e-5f) next = target;
                if (next != g_pitchRatio) {
                    g_pitchRatio = next;
                    g_resampler.SetRatio(next);
                }
                // Switching the stage off is a faded reset, an audible dip, so it
                // waits until the music is paused (silent source) at 1.0x.
                if (target == 1.0f && g_pitchRatio == 1.0f && !g_tune432 && g_lastPullSilent && !g_bridging) {
                    g_restFrames += numberFrames;
                    if (g_restFrames >= (uint32_t)(STAGE_REST_SECONDS * rate)) {
                        InterlockedExchange(&g_pitchChangePending, 1);
                    }
                } else {
                    g_restFrames = 0;
                }
            } else if (target != 1.0f) {
                InterlockedExchange(&g_pitchChangePending, 1);
            }
        }
        const bool pending =
            InterlockedCompareExchange(&g_pitchChangePending, 0, 0) != 0 ||
            InterlockedCompareExchange(&g_pitchRateChangePending, 0, 0) != 0;
        if (g_fadingOut) {
            ApplyPendingSpeedChanges();
            g_fadingOut = false;
            g_fadeGain = 0.0f;
        } else if (pending) {
            if (g_fadeGain <= 0.0f) {
                ApplyPendingSpeedChanges(); // already silent, nothing to fade
            } else {
                g_fadingOut = true;
            }
        }
    }
    g_blockSelfFaded = false;

    int32_t status;
    if (stereoLayout && g_stageOn && g_pitchFifo && g_srcLeft && g_srcRight) {
        if (ioData->mBuffers[0].mDataByteSize == numberFrames * sizeof(float)) {
            status = RenderAtSpeed(unit, actionFlags, timeStamp, busNumber, numberFrames, ioData);
        } else {
            if (!g_loggedNotEligible) {
                g_loggedNotEligible = true;
                Log("Speed stage skipped: pre-render byteSize=%u frames=%u",
                    ioData->mBuffers[0].mDataByteSize, numberFrames);
            }
            status = PullSource(unit, actionFlags, timeStamp, busNumber, numberFrames, ioData);
        }
    } else {
        if (stereoLayout && g_speedActive) ResetSpeedState();
        status = PullSource(unit, actionFlags, timeStamp, busNumber, numberFrames, ioData);
    }

    static void* outputUnit = nullptr;
    if (status == 0 && ioData && numberFrames > 0 && numberFrames <= g_bufferFrames &&
        ioData->mNumberBuffers == 2 &&
        ioData->mBuffers[0].mNumberChannels == 1 &&
        ioData->mBuffers[1].mNumberChannels == 1 &&
        ioData->mBuffers[0].mDataByteSize == numberFrames * sizeof(float)) {
        // Re-check the output format every ~512 callbacks (about 5 s) so a track
        // at a different sample rate on the same unit still gets the right IR.
        static uint32_t callsSinceRateCheck = 0;
        const bool newUnit = unit != outputUnit;
        // A pause in the render calls (stop, loading the next song) also leaves the
        // room effect holding the old sound: flush it before the next sound.
        {
            static int64_t s_lastCallQpc = 0;
            static int64_t s_qpcFreq = 0;
            if (!s_qpcFreq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpcFreq = f.QuadPart; }
            const int64_t nowQpc = QpcNow();
            if (s_lastCallQpc && nowQpc - s_lastCallQpc > s_qpcFreq * 3 / 10) g_convFlushPending = true;
            s_lastCallQpc = nowQpc;
        }
        // Local files: the block size alone is ambiguous (960 frames is 20 ms at
        // 48 kHz or 10 ms at 96 kHz), so measure the real rate from how many frames
        // arrive per second of wall clock, then re-check the format right away.
        static LONG s_localMeasuredRate = 0;
        bool rateJustMeasured = false;
        if (g_localMode) {
            static int64_t s_rateT0 = 0;
            static uint64_t s_rateFrames = 0;
            static int s_rateCalls = 0;
            if (newUnit) { s_rateCalls = 0; s_rateFrames = 0; s_localMeasuredRate = 0; }
            if (!s_localMeasuredRate) {
                LARGE_INTEGER freq;
                QueryPerformanceFrequency(&freq);
                const int64_t now = QpcNow();
                if (s_rateCalls < 50) {
                    // Skip the start-up burst that fills the player's buffers.
                    if (++s_rateCalls == 50) { s_rateT0 = now; s_rateFrames = 0; }
                } else {
                    s_rateFrames += numberFrames;
                    const double secs = (double)(now - s_rateT0) / (double)freq.QuadPart;
                    if (secs >= 2.0) {
                        const double measured = (double)s_rateFrames / secs;
                        static const LONG kRates[] = {44100, 48000, 88200, 96000, 176400, 192000};
                        for (LONG r : kRates) {
                            if (fabs(measured - (double)r) < (double)r * 0.03) { s_localMeasuredRate = r; break; }
                        }
                        if (s_localMeasuredRate) {
                            Log("Local-file sample rate measured: %.0f frames/s -> %ld Hz", measured,
                                (long)s_localMeasuredRate);
                            rateJustMeasured = true;
                        } else {
                            s_rateT0 = now; // paused or stalled meanwhile: measure again
                            s_rateFrames = 0;
                        }
                    }
                }
            }
        }
        const bool recheck = !newUnit && ((++callsSinceRateCheck % 512) == 0 || rateJustMeasured);
        if (newUnit || recheck) {
            if (newUnit) {
                outputUnit = unit;
                callsSinceRateCheck = 0;
            }

            if (g_localMode) {
                // No real AudioUnit here (the "unit" is the callback's refcon). Use
                // the measured rate (see above); until then, guess from the block size.
                LONG detected = s_localMeasuredRate ? s_localMeasuredRate
                              : (numberFrames == 441 || numberFrames == 882) ? 44100
                              : (numberFrames == 480 || numberFrames == 960) ? 48000 : 0;
                if (detected) {
                    LONG previous = InterlockedExchange(&g_detectedRate, detected);
                    if (newUnit || previous != detected) {
                        Log("Output sample rate (local files, from block size): %ld Hz", (long)detected);
                    }
                }
            } else if (g_audioGetProperty) {
                AL_ASBD format = {};
                uint32_t size = sizeof(format);
                int32_t getStatus = g_audioGetProperty(unit, 8, 2, 0, &format, &size);
                if (getStatus == 0 && format.mSampleRate > 0.0) {
                    LONG detected = (LONG)llround(format.mSampleRate);
                    LONG previous = InterlockedExchange(&g_detectedRate, detected);
                    if (newUnit || previous != detected) {
                        Log("Output sample rate detected: %.0f Hz", format.mSampleRate);
                    }
                } else if (newUnit) {
                    Log("Output sample rate query failed status=%d", getStatus);
                }
            }

            if (newUnit) {
                Log("Chain output unit locked to %p (stage=%d fifo=%u)", unit, (int)g_stageOn, g_pitchFifoCount);
                // A new unit is a new song (shuffle, skip): drop the speed stage's
                // buffered audio so the previous song can't play on the new one.
                // At 1.0x the stage also goes off here (no dip: the song is new),
                // so a new song at normal speed plays straight through as before.
                ResetSpeedState();
                g_convFlushPending = true;
                if (InterlockedCompareExchange(&g_requestedRatioMicro, 0, 0) == 1000000 && !g_tune432) {
                    g_stageOn = false;
                    g_pitchRatio = 1.0f;
                    g_restFrames = 0;
                }
                g_bridgeHeldFrames = 0;
                g_bridgeInGap = false;
                g_bridgeDropNext = false;
                g_bridgeJoinNext = false;
            }
        }

        {
            float* inLeft = (float*)ioData->mBuffers[0].mData;
            float* inRight = (float*)ioData->mBuffers[1].mData;
            if (inLeft && inRight) {
                // A silent block may still hold the previous block's samples (which
                // here would be our own processed output). Use real zeros instead.
                const bool silentIn = actionFlags && (*actionFlags & kOutputIsSilence);
                if (silentIn) ZeroStereo(ioData, numberFrames);
                if (!g_blockSelfFaded) ApplyFade(inLeft, inRight, numberFrames);

                // The chain keeps ringing after the source stops (reverb tail plus
                // the CAP pre-delay). Clear the silence flag while it does, so the
                // end of a song is not chopped off.
                const bool audible = ProcessBuffers(ioData, numberFrames);
                if (silentIn && audible) *actionFlags &= ~kOutputIsSilence;
            }
        }
    }

    return status;
}

// Render callback Apple's player gives the output unit for locally uploaded files:
// one interleaved stereo float buffer. Rebuild left/right, run the same chain as
// streamed songs, write the result back interleaved.
extern "C" int32_t HookLocalCallback(void* refcon, uint32_t* actionFlags,
                                     const void* timeStamp, uint32_t busNumber,
                                     uint32_t numberFrames, AudioBufferList* ioData) {
    if (!g_origLocalCb) return -1;
    static int64_t s_freq = 0;
    if (!s_freq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart; }

    const bool layoutOk =
        ioData && ioData->mNumberBuffers == 1 && ioData->mBuffers[0].mNumberChannels == 2 &&
        numberFrames > 0 && numberFrames <= g_bufferFrames &&
        ioData->mBuffers[0].mDataByteSize == numberFrames * 2 * sizeof(float) &&
        ioData->mBuffers[0].mData && g_localIn && g_localL && g_localR;
    const bool streamActive = (QpcNow() - g_lastUnitRenderQpc) < s_freq / 5;
    if (!layoutOk || streamActive || g_localMode) {
        static bool logged = false;
        if (!layoutOk && !logged) {
            logged = true;
            Log("Local callback: unexpected layout, passed through (buffers=%u frames=%u)",
                ioData ? ioData->mNumberBuffers : 0, numberFrames);
        }
        return g_origLocalCb(refcon, actionFlags, timeStamp, busNumber, numberFrames, ioData);
    }

    AudioBufferList2 planar = {};
    planar.mNumberBuffers = 2;
    planar.mBuffers[0].mNumberChannels = 1;
    planar.mBuffers[0].mDataByteSize = numberFrames * sizeof(float);
    planar.mBuffers[0].mData = g_localL;
    planar.mBuffers[1].mNumberChannels = 1;
    planar.mBuffers[1].mDataByteSize = numberFrames * sizeof(float);
    planar.mBuffers[1].mData = g_localR;

    g_localMode = true;
    g_localRefcon = refcon;
    int32_t status = HookAudioUnitRender(refcon, actionFlags, timeStamp, busNumber,
                                         numberFrames, (AudioBufferList*)&planar);
    g_localMode = false;
    if (status != 0) return status;

    float* out = (float*)ioData->mBuffers[0].mData;
    const float* l = (const float*)planar.mBuffers[0].mData;
    const float* r = (const float*)planar.mBuffers[1].mData;
    for (uint32_t i = 0; i < numberFrames; ++i) {
        out[i * 2] = l[i];
        out[i * 2 + 1] = r[i];
    }
    return 0;
}

// Finds the local-file render callback in the host exe by its code shape instead
// of a fixed address, so it survives Apple Music updates that move it:
//   sub rsp,48h; mov rax,[rsp+78h]; test rcx,rcx; jz; cmp dword [rcx+8],'geneae'
//   (0x61656E67); jnz; mov r9d,[rsp+70h]; mov [rsp+20h],rax; call rel32; add rsp,48h; ret
// The match is the callback's entry point: same signature as AudioUnitRender,
// with the refcon as the first argument.
using LocalCallbackFn = AudioUnitRenderFn;
static LocalCallbackFn FindLocalCallback() {
    static const unsigned char pat[] = {
        0x48,0x83,0xEC,0x48, 0x48,0x8B,0x44,0x24,0x78, 0x48,0x85,0xC9, 0x74,0x1D,
        0x81,0x79,0x08,0x67,0x6E,0x65,0x61, 0x75,0x14, 0x44,0x8B,0x4C,0x24,0x70,
        0x48,0x89,0x44,0x24,0x20, 0xE8,0,0,0,0, 0x48,0x83,0xC4,0x48, 0xC3 };
    static const bool wild[sizeof(pat)] = {
        0,0,0,0, 0,0,0,0,0, 0,0,0, 0,0, 0,0,0,0,0,0,0, 0,0, 0,0,0,0,0,
        0,0,0,0,0, 0,1,1,1,1, 0,0,0,0, 0 };
    const unsigned char* base = (const unsigned char*)GetModuleHandleW(nullptr);
    if (!base) return nullptr;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    void* found = nullptr;
    int matches = 0;
    for (unsigned s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
        if (!(sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const unsigned char* p = base + sec[s].VirtualAddress;
        size_t size = sec[s].Misc.VirtualSize;
        for (size_t i = 0; i + sizeof(pat) <= size; ++i) {
            if (p[i] != pat[0]) continue;
            bool ok = true;
            for (size_t k = 1; k < sizeof(pat); ++k) {
                if (!wild[k] && p[i + k] != pat[k]) { ok = false; break; }
            }
            if (ok) { ++matches; if (!found) found = (void*)(p + i); }
        }
    }
    Log("Local-file callback scan: %d match(es), first at exe+0x%llx", matches,
        found ? (unsigned long long)((const unsigned char*)found - base) : 0ull);
    return matches == 1 ? (LocalCallbackFn)found : nullptr;
}

static DWORD WINAPI PitchModeWatcher(LPVOID parameter) {
    (void)parameter;
    LONG last = -1;
    LONG lastTune = 440000;
    LONG lastReverb = -1;
    for (;;) {
        // 100 ms so the tuning slider responds while dragging (two tiny file reads).
        Sleep(100);

        char revText[16] = {};
        if (ReadTextFile(REVERB_PATH, revText, sizeof(revText)) && revText[0]) {
            LONG on = revText[0] == '1' ? 1 : revText[0] == '2' ? 2 : 0;
            if (on != lastReverb) {
                lastReverb = on;
                InterlockedExchange(&g_extraReverb, on);
                Log("Room %s", on == 1 ? "Extra" : on == 2 ? "Reverb" : "off");
            }
        } else if (lastReverb != 0 && !revText[0] && GetFileAttributesW(REVERB_PATH) == INVALID_FILE_ATTRIBUTES) {
            lastReverb = 0;
            InterlockedExchange(&g_extraReverb, 0);
        }

        char tuneText[32] = {};
        bool tuneExists = ReadTextFile(TUNE_PATH, tuneText, sizeof(tuneText));
        if (!tuneExists || tuneText[0]) { // empty = being rewritten, keep the last value
            double hz = tuneExists ? atof(tuneText) : 440.0;
            if (!(hz >= TUNE_MIN_HZ && hz <= TUNE_MAX_HZ)) hz = 440.0;
            LONG milli = (LONG)llround(hz * 1000.0);
            if (milli != lastTune) {
                lastTune = milli;
                InterlockedExchange(&g_requestedTuneMilliHz, milli);
                InterlockedExchange(&g_tuneChangePending, 1);
                Log("Tuning changed to %.2f Hz", hz);
            }
        }

        LONG micro = 1000000;
        HANDLE file = CreateFileW(PITCH_MODE_PATH, GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            char buffer[64] = {};
            DWORD read = 0;
            BOOL ok = ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
            CloseHandle(file);
            // The loader rewrites the file in place, so a read can land between the
            // truncate and the write. An empty file is "not written yet", not "off".
            if (!ok || read == 0) continue;
            if (strstr(buffer, "night")) micro = 1250000;
            else if (strstr(buffer, "day") || strstr(buffer, "slow")) micro = 850000;
            else {
                double ratio = atof(buffer); // "off" reads as 0 and stays 1.0x
                if (ratio >= SPEED_MIN && ratio <= SPEED_MAX) micro = (LONG)llround(ratio * 1e6);
            }
        }

        if (micro != last) {
            // The render thread glides to it (and switches the stage on or off).
            last = micro;
            InterlockedExchange(&g_requestedRatioMicro, micro);
            Log("Speed changed to %.4fx", micro / 1e6);
        }

    }
    return 0;
}

// Returns false when the file does not exist; true otherwise, with the trimmed
// contents in buffer (which can be empty while a writer is mid-rewrite).
static bool ReadTextFile(const wchar_t* path, char* buffer, size_t size) {
    if (!buffer || size == 0) return false;
    buffer[0] = 0;

    HANDLE file = CreateFileW(path, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    DWORD read = 0;
    ReadFile(file, buffer, (DWORD)(size - 1), &read, nullptr);
    buffer[read] = 0;
    CloseHandle(file);

    char* start = buffer;
    while (*start == ' ' || *start == '\r' || *start == '\n' || *start == '\t') ++start;
    if (start != buffer) memmove(buffer, start, strlen(start) + 1);

    size_t length = strlen(buffer);
    while (length > 0 &&
           (buffer[length - 1] == ' ' || buffer[length - 1] == '\r' ||
            buffer[length - 1] == '\n' || buffer[length - 1] == '\t')) {
        buffer[--length] = 0;
    }
    return true;
}

static int NearestSupportedRate(int rate) {
    if (rate >= 88200) return 96000;
    if (rate >= 48000) return 48000;
    return 44100;
}

static void SpCheckTestSwitches(); // spatial_chain.h
static DWORD WINAPI ProfileWatcher(LPVOID parameter) {
    (void)parameter;
    int lastRate = 48000;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); // for the output device check
    int deviceTick = 0;
    int loggedKind = 0;

    for (;;) {
        Sleep(500);
        SpCheckTestSwitches();

        if (deviceTick-- <= 0) {
            deviceTick = 3; // every 2 s
            wchar_t name[128];
            const int kind = DetectOutputKind(name, 128);
            if (kind > 0) InterlockedExchange(&g_outputKind, kind);
            if (kind > 0 && kind != loggedKind) {
                loggedKind = kind;
                Log("Spread: output is %ls -> %s method", name,
                    kind == SPREAD_HEADPHONES ? "headphones" : "speakers");
            }
        }
        const LONG effectsOff = FileExists(EFFECTS_OFF_PATH) ? 1 : 0;
        static LONG s_lastEffectsOff = -1;
        if (effectsOff != s_lastEffectsOff) {
            s_lastEffectsOff = effectsOff;
            Log("Effects master %s (no_effects.flag %s)", effectsOff ? "OFF" : "ON", effectsOff ? "present" : "gone");
        }
        struct { const wchar_t* path; volatile LONG* flag; const char* name; } seps[] = {
            {PANSHARP_OFF_PATH, &g_panSharpOff, "Pan sharpen"},
            {CLARITY_OFF_PATH, &g_clarityOff, "Clarity"},
            {PUNCH_OFF_PATH, &g_punchOff, "Punch"},
        };
        for (auto& s : seps) {
            LONG off = (effectsOff || FileExists(s.path)) ? 1 : 0;
            if (InterlockedExchange(s.flag, off) != off) Log("%s %s", s.name, off ? "OFF" : "ON");
        }
        LONG spreadOff = (effectsOff || FileExists(SPREAD_OFF_PATH)) ? 1 : 0;
        if (InterlockedExchange(&g_spreadOff, spreadOff) != spreadOff) {
            Log("Spread %s (no_spread.flag %s)", spreadOff ? "OFF" : "ON", spreadOff ? "present" : "gone");
        }

        LONG widthOff = (effectsOff || FileExists(WIDTH_OFF_PATH)) ? 1 : 0;
        if (InterlockedExchange(&g_widthOff, widthOff) != widthOff) {
            Log("Width %s (no_width.flag %s)", widthOff ? "OFF" : "ON", widthOff ? "present" : "gone");
        }

        char rateText[32] = {};
        ReadTextFile(FORCE_RATE_PATH, rateText, sizeof(rateText));
        int forceRate = rateText[0] ? atoi(rateText) : 0;
        int rate = forceRate > 0
                       ? forceRate
                       : (int)InterlockedCompareExchange(&g_detectedRate, 0, 0);
        if (rate <= 0) rate = 48000;
        rate = NearestSupportedRate(rate);

        if (rate != lastRate) {
            SetChainRate(rate);
            lastRate = rate;
        }
    }
    return 0;
}

#include "spatial_chain.h" // room on Dolby Atmos objects

// Tells the loader whether the audio engine really started. The
// loader only shows "Injected" once Ready exists; Failed + the log's last
// "START FAILED" line explain a problem. Handles stay open for the process.
static void ReportStart(bool ok, const char* why) {
    wchar_t name[96];
    wsprintfW(name, ok ? AML_IPC_CHAIN_READY_FMT : AML_IPC_CHAIN_FAILED_FMT,
              GetCurrentProcessId());
    HANDLE e = CreateEventW(nullptr, TRUE, TRUE, name);
    if (e) SetEvent(e); // never closed: the name must outlive this call
    if (!ok) Log("START FAILED: %s", why);
    else Log("START OK: audio hook live");
}

static DWORD WINAPI Worker(LPVOID parameter) {
    (void)parameter;
    Log("Chain probe worker started pid=%lu", GetCurrentProcessId());
    Sleep(200);

    g_bufferFrames = 2048;
    g_dryLeft = (float*)calloc(g_bufferFrames, sizeof(float));
    g_dryRight = (float*)calloc(g_bufferFrames, sizeof(float));
    g_wetLeft = (float*)calloc(g_bufferFrames, sizeof(float));
    g_wetRight = (float*)calloc(g_bufferFrames, sizeof(float));
    if (!g_dryLeft || !g_dryRight || !g_wetLeft || !g_wetRight) {
        ReportStart(false, "chain buffer allocation failed");
        return 0;
    }

    HMODULE coreAudio = GetModuleHandleW(L"CoreAudioToolbox.dll");
    if (!coreAudio) coreAudio = LoadLibraryW(L"CoreAudioToolbox.dll");
    if (!coreAudio) {
        ReportStart(false, "CoreAudioToolbox.dll not loaded");
        return 0;
    }

    g_audioUnitRender = (AudioUnitRenderFn)GetProcAddress(coreAudio, "AudioUnitRender");
    g_audioGetProperty = (AudioUnitGetPropertyFn)GetProcAddress(coreAudio, "AudioUnitGetProperty");
    if (!g_audioUnitRender) {
        ReportStart(false, "AudioUnitRender not found in CoreAudioToolbox");
        return 0;
    }
    Log("Resolved AudioUnitGetProperty=%p", g_audioGetProperty);

    g_resampler.Init();
    g_stretch.presetDefault(2, 48000.0f, true);
    g_pitchInput = (float*)calloc((size_t)g_bufferFrames * 2, sizeof(float));
    g_stretchLeft = (float*)calloc(g_bufferFrames, sizeof(float));
    g_stretchRight = (float*)calloc(g_bufferFrames, sizeof(float));
    g_pitchFifo = (float*)calloc((size_t)PITCH_FIFO_FRAMES * 2, sizeof(float));
    g_srcLeft = (float*)calloc(g_bufferFrames, sizeof(float));
    g_srcRight = (float*)calloc(g_bufferFrames, sizeof(float));
    if (!g_pitchInput || !g_stretchLeft || !g_stretchRight || !g_pitchFifo || !g_srcLeft || !g_srcRight) {
        ReportStart(false, "pitch shifter buffer allocation failed");
        return 0;
    }

    HANDLE pitchThread = CreateThread(nullptr, 0, PitchModeWatcher, nullptr, 0, nullptr);
    if (pitchThread) CloseHandle(pitchThread);

    HANDLE profileThread = CreateThread(nullptr, 0, ProfileWatcher, nullptr, 0, nullptr);
    if (profileThread) CloseHandle(profileThread);

    MH_STATUS initStatus = MH_Initialize();
    Log("MinHook init status=%d", initStatus);
    if (initStatus == MH_OK) {
        MH_STATUS createStatus = MH_CreateHook(
            (LPVOID)g_audioUnitRender,
            (LPVOID)HookAudioUnitRender,
            (LPVOID*)&g_origAudioUnitRender);
        MH_STATUS enableStatus = MH_EnableHook((LPVOID)g_audioUnitRender);
        Log("MinHook AudioUnitRender create=%d enable=%d target=%p trampoline=%p",
            createStatus, enableStatus, g_audioUnitRender, g_origAudioUnitRender);
        if (createStatus == MH_OK && enableStatus == MH_OK) ReportStart(true, nullptr);
        else ReportStart(false, "could not hook AudioUnitRender");

        // Locally uploaded files: hook Apple's own render callback too.
        g_localIn = (float*)calloc((size_t)g_bufferFrames * 2, sizeof(float));
        g_localL = (float*)calloc(g_bufferFrames, sizeof(float));
        g_localR = (float*)calloc(g_bufferFrames, sizeof(float));
        LocalCallbackFn localCb = (g_localIn && g_localL && g_localR) ? FindLocalCallback() : nullptr;
        if (localCb) {
            MH_STATUS lc = MH_CreateHook((LPVOID)localCb, (LPVOID)HookLocalCallback, (LPVOID*)&g_origLocalCb);
            MH_STATUS le = lc == MH_OK ? MH_EnableHook((LPVOID)localCb) : lc;
            Log("MinHook local-file callback create=%d enable=%d target=%p", lc, le, (void*)localCb);
        } else {
            Log("Local-file callback not hooked (pattern not found or ambiguous)");
        }

        // Dolby Atmos: per-object room on the Windows spatial audio stream.
        g_waTableSource = &g_resampler; // Atmos speed path shares its filter tables
        HANDLE spatialThread = CreateThread(nullptr, 0, InstallSpatialChain, nullptr, 0, nullptr);
        if (spatialThread) CloseHandle(spatialThread);
    } else {
        ReportStart(false, "MinHook failed to initialise");
    }

    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        // Pin the DLL: its hooks and threads point into this code, so it must
        // never be unloaded while Apple Music runs.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (LPCWSTR)&DllMain, &pinned);
        InitRoot(instance);
        BuildPaths();
        InitializeCriticalSection(&g_cs);
        InitializeCriticalSection(&g_chainLock);
        OpenLog();
        if (g_log != INVALID_HANDLE_VALUE) {
            HANDLE flusher = CreateThread(nullptr, 0, LogFlusher, nullptr, 0, nullptr);
            if (flusher) CloseHandle(flusher);
        }
        Log("================================================================");
        Log("Chain probe attach pid=%lu", GetCurrentProcessId());
        HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    // No teardown on DLL_PROCESS_DETACH: the DLL is pinned, so detach only happens
    // at process exit, when other threads and the hooks are still alive and
    // deleting the locks under them would crash.
    (void)reserved;
    return TRUE;
}
