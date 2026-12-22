// Speed, pitch and the reverb room for Dolby Atmos (spatial audio objects).
//
// Atmos tracks skip AudioUnitRender. Dolby's decoder (DolbyDDPDecMft.dll, run by
// mfcore.dll) hands Windows a spatial audio stream instead: a static channel bed
// (up to 19 mono channels) plus up to 16 moving mono objects. Windows places each
// one in 3D at the very end.
//
// This file hooks that stream and runs each mono object through its own mono
// copy of the current chain (the IR's mid, (L + R) / 2). The object keeps
// its position, so Atmos stays 3D; it only picks up the room. The
// stereo widening part of the chain cannot apply (Windows places the sound).
//
// Hooks (shared vtables, so one inline hook covers every instance):
//   ISpatialAudioClient::ActivateSpatialAudioStream   -> learn format, size the pool
//   ISpatialAudioObjectRenderStream::ActivateSpatialAudioObject -> new object slot
//   ISpatialAudioObjectRenderStream::BeginUpdatingAudioObjects  -> frames per pass
//   ISpatialAudioObject::GetBuffer                    -> remember the object's buffer
//   ISpatialAudioObject::SetEndOfStream               -> object is finishing
//   ISpatialAudioObjectRenderStream::EndUpdatingAudioObjects    -> process, then submit
//
// Convolvers take a few ms each to build, so a background thread keeps a pool of
// fresh ones for the current profile and deletes used ones. The render thread
// only pops and pushes pointers. An object with no convolver yet plays dry and
// fades in once one arrives.
//
// Included by chain_probe.cpp after Log(), RootPath() and MinHook.
#pragma once

#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <spatialaudioclient.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include "signalsmith-stretch.h"
#include "sinc_resampler.h"
#include "slow_reverb.h"

static const CLSID kSpCLSID_MMDeviceEnumerator =
    {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const IID kSpIID_IMMDeviceEnumerator =
    {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const IID kSpIID_ISpatialAudioClient =
    {0xBBF8E066, 0xAAAA, 0x49BE, {0x9A, 0x4D, 0xFD, 0x2A, 0x85, 0x8E, 0xA2, 0x7F}};
static const IID kSpIID_ISpatialAudioObjectRenderStream =
    {0xBAB5F473, 0xB423, 0x477B, {0x85, 0xF5, 0xB5, 0xA3, 0x32, 0xA0, 0x41, 0x53}};

// AudioObjectType bits.
static const UINT32 SP_TYPE_DYNAMIC = 0x1;
static const UINT32 SP_TYPE_LFE = 0x10;

typedef HRESULT (STDMETHODCALLTYPE* SpActivateStreamFn)(void* self, const PROPVARIANT* params,
                                                        const IID& riid, void** out);
typedef HRESULT (STDMETHODCALLTYPE* SpActivateObjectFn)(void* self, UINT32 type, void** out);
typedef HRESULT (STDMETHODCALLTYPE* SpBeginFn)(void* self, UINT32* dynamicCount, UINT32* frames);
typedef HRESULT (STDMETHODCALLTYPE* SpEndFn)(void* self);
typedef HRESULT (STDMETHODCALLTYPE* SpGetBufferFn)(void* self, BYTE** buffer, UINT32* bytes);
typedef HRESULT (STDMETHODCALLTYPE* SpEndOfStreamFn)(void* self, UINT32 frames);
typedef ULONG (STDMETHODCALLTYPE* SpReleaseFn)(void* self);

// With Windows spatial sound on (Dolby Atmos for Headphones / Home Theater), the
// decoder asks for ISpatialAudioObjectRenderStreamForMetadata instead of the plain
// stream. Its objects (ForMetadataCommands / ForMetadataItems) hand out the same
// mono float buffers, but the code behind them lives in other classes, so every
// hook exists once per "family":
//   stream families: 0 = plain, 1 = metadata
//   object families: 0 = plain object, 1 = metadata commands, 2 = metadata items
static const IID kSpIID_ISpatialAudioObjectRenderStreamForMetadata =
    {0xBBC9C907, 0x48D5, 0x4A2E, {0xA0, 0xC7, 0xF7, 0xF0, 0xD6, 0x7C, 0x1F, 0xB1}};
static const int SP_STREAM_FAMILIES = 2;
static const int SP_OBJECT_FAMILIES = 3;

static SpActivateStreamFn g_spOrigActivateStream = nullptr;
static SpActivateObjectFn g_spOrigActivateObject[SP_OBJECT_FAMILIES] = {};
static SpBeginFn g_spOrigBegin[SP_STREAM_FAMILIES] = {};
static SpEndFn g_spOrigEnd[SP_STREAM_FAMILIES] = {};
static SpGetBufferFn g_spOrigGetBuffer[SP_OBJECT_FAMILIES] = {};
static SpEndOfStreamFn g_spOrigEndOfStream[SP_OBJECT_FAMILIES] = {};
static SpReleaseFn g_spOrigRelease[SP_OBJECT_FAMILIES] = {};
static volatile LONG g_spStreamHooked[SP_STREAM_FAMILIES] = {};
static volatile LONG g_spObjectHooked[SP_OBJECT_FAMILIES] = {};

// Two families can share one function in AUDIOSES.DLL. MinHook refuses a second
// hook on the same code, so the first trampoline is reused: the detour already
// installed handles every family the same way.
struct SpHookRec { void* target; void* orig; };
static SpHookRec g_spHookRecs[32];
static int g_spHookRecCount = 0;
static CRITICAL_SECTION g_spHookLock;

static MH_STATUS SpHook(void* target, void* detour, void** orig) {
    EnterCriticalSection(&g_spHookLock);
    for (int i = 0; i < g_spHookRecCount; ++i) {
        if (g_spHookRecs[i].target == target) {
            *orig = g_spHookRecs[i].orig;
            LeaveCriticalSection(&g_spHookLock);
            return MH_OK;
        }
    }
    MH_STATUS c = MH_CreateHook(target, detour, orig);
    if (c == MH_OK) c = MH_EnableHook(target);
    if (c == MH_OK && g_spHookRecCount < 32) {
        g_spHookRecs[g_spHookRecCount++] = {target, *orig};
    }
    LeaveCriticalSection(&g_spHookLock);
    return c;
}

// ---- Convolver pool ----------------------------------------------------------

struct SpConv {
    fftconvolver::TwoStageFFTConvolver* conv;
    LONG gen;
    float makeup;
    uint32_t irFrames;
    int kind;           // SP_KIND_MID / SP_KIND_LEFT / SP_KIND_RIGHT
};

// Which IR a convolver carries: the mid (mono objects, multichannel beds) or the
// chain's own left / right IRs (a stereo stream, same as normal songs).
static const int SP_KIND_MID = 0;
static const int SP_KIND_LEFT = 1;
static const int SP_KIND_RIGHT = 2;

static const int SP_POOL_MAX = 64;
static const int SP_RETIRED_MAX = 256;
static CRITICAL_SECTION g_spPoolLock;
static SpConv* g_spReady[SP_POOL_MAX];
static int g_spReadyCount = 0;
static SpConv* g_spRetired[SP_RETIRED_MAX];
static int g_spRetiredCount = 0;
static volatile LONG g_spGen = 0;         // bumps on every new mono IR
static volatile LONG g_spPoolTarget = 0;  // mid convolvers; 0 until an Atmos stream shows up
static volatile LONG g_spStereoTarget = 0; // left and right convolvers each
static volatile LONG g_spWantedRate = 48000;
// Playback rate the Atmos engine really runs at (micro units), set by the media
// engine hooks. The engine keeps pitch when it speeds up, so the stream is pitch
// shifted by the same factor to match the slider (speed and pitch together).
static volatile LONG g_meRateMicro = 1000000;
static HANDLE g_spPoolEvent = nullptr;

// Render thread: a fresh convolver for the current IR, or null if none is ready.
static SpConv* SpAcquire(int kind) {
    SpConv* c = nullptr;
    const LONG gen = InterlockedCompareExchange(&g_spGen, 0, 0);
    EnterCriticalSection(&g_spPoolLock);
    for (int i = g_spReadyCount - 1; i >= 0; --i) {
        SpConv* candidate = g_spReady[i];
        const bool old = candidate->gen != gen;
        if (!old && candidate->kind != kind) continue;
        g_spReady[i] = g_spReady[--g_spReadyCount];
        if (!old) { c = candidate; break; }
        if (g_spRetiredCount < SP_RETIRED_MAX) g_spRetired[g_spRetiredCount++] = candidate;
    }
    LeaveCriticalSection(&g_spPoolLock);
    SetEvent(g_spPoolEvent);
    return c;
}

// Render thread: hand a used convolver back for deletion (never deleted here).
static void SpRetire(SpConv* c) {
    if (!c) return;
    EnterCriticalSection(&g_spPoolLock);
    if (g_spRetiredCount < SP_RETIRED_MAX) {
        g_spRetired[g_spRetiredCount++] = c;
        c = nullptr;
    }
    LeaveCriticalSection(&g_spPoolLock);
    // A full retire list means the pool thread is stuck; leak rather than block.
    SetEvent(g_spPoolEvent);
}

static DWORD WINAPI SpPoolThread(LPVOID) {
    for (;;) {
        WaitForSingleObject(g_spPoolEvent, 250);

        // Delete everything the render thread handed back.
        SpConv* dead[SP_RETIRED_MAX];
        int deadCount = 0;
        EnterCriticalSection(&g_spPoolLock);
        deadCount = g_spRetiredCount;
        memcpy(dead, g_spRetired, sizeof(SpConv*) * (size_t)deadCount);
        g_spRetiredCount = 0;
        LeaveCriticalSection(&g_spPoolLock);
        for (int i = 0; i < deadCount; ++i) {
            delete dead[i]->conv;
            delete dead[i];
        }
    }
    return 0;
}

// ---- Streams and objects -----------------------------------------------------

// Base resampler whose filter tables the Atmos path shares (the normal speed
// stage's g_resampler in the DLL, a local one in tests).
static SincResampler* g_waTableSource = nullptr;

static const float SP_REVERB_WET = 0.22f;      // = REVERB_WET in chain_probe.cpp
static const float SP_REVERB_DRY_DUCK = 0.08f; // = REVERB_DRY_DUCK
static const float SP_REVERB_FULL_AT = 0.85f;  // = REVERB_FULL_AT

// Speed on spatial objects (chain 64). Windows asks for a fixed number of frames
// per object each pass (480 = 10 ms). In speed mode Begin tells the decoder a
// different count ("ask", ~480 x ratio), the decoder writes into our own buffer,
// and End resamples every object by the same ratio from one shared source
// position back to the real 480 (speed and pitch together, like the stereo speed
// path). All objects share the position, so they stay sample-aligned.
// Every object keeps a ring of its recent input indexed by the stream's source
// frame count, also outside speed mode, so switching speed on is seamless.
static const uint32_t SP_RING = 4096;          // power of two, > ask + 2 x HALF
static float g_spRing[64][SP_RING * 2];        // mirrored: any window reads contiguously
static float g_spPriv[64][8192];               // what the decoder writes in speed mode

struct SpStream {
    void* ptr;
    bool supported;     // mono float32 objects
    ULONGLONG lastUsed; // tick of the last pass, to find a dead entry when the table is full
    UINT32 rate;
    UINT32 frames;      // real frames per buffer from the current pass
    uint32_t pass;
    uint32_t logPass;
    // Speed mode.
    bool speed;         // this pass runs through the resampler
    double ratio;       // gliding ratio in use (source frames per output frame)
    double outPos;      // source position of the next output frame
    uint64_t inFed;     // source frames written into the rings so far
    UINT32 ask;         // frames the decoder was told to write this pass
    uint32_t unityPasses;
    bool exiting;       // last speed pass: crossfade into the direct signal
    HRESULT lastEndHr;
    // Extra reverb (and slowed + reverb) on the objects: one room fed by the
    // mix of all objects, returned through the front left / right bed channels.
    SlowReverb* reverb;
    float reverbMix;
    bool reverbRunning;
    uint32_t reverbQuiet;
    double dryPow;      // ~2 s average power of all objects together (the dry mix)
    double sumPow;      // ~2 s average power of the plain sum sent to the room
    float sendGain;     // keeps the room input as loud as the stereo path's
    // Room return delays for the side and back pairs (decorrelates them from the
    // front pair so the room surrounds the listener instead of sounding copied).
    float revDelay[2][2][2048];
    uint32_t revPos;
    int objFamily;      // object family the decoder uses on this stream
    bool objSeen;       // the decoder has activated (or we adopted) an object here
    int ownTries;       // attempts to open our own room-return channels (max 3)
    bool ownDone;
    bool typesLogged;
};

struct SpSlot {
    void* obj;
    void* stream;
    UINT32 type;
    bool skip;          // LFE: no room on the sub channel
    bool ended;
    bool stale;         // convolver missed input while bypassed: replace before use
    uint32_t warm;      // frames conv still needs before it is heard (stay dry until then)
    SpConv* next;       // profile change: the new room, warming up beside the old one
    uint32_t nextWarm;
    float nextMix;      // 0 = old room, 1 = new room
    SpConv* conv;
    float mix;          // 0 = dry, 1 = full room
    float* buffer;      // this pass's buffer, valid while pass == stream pass
    uint32_t frames;
    uint32_t pass;
    uint32_t quiet;     // frames of silent input since the last sound
    int kind;           // which IR this slot wants
    int family;         // object family: which original GetBuffer to call for tails
    ULONGLONG lastSeen;
    float* real;        // speed mode: the real Windows buffer behind our private one
    uint32_t realFrames;
    float* outX;        // this pass's finished output (for the reverb return)
    uint32_t outN;
    bool own;           // opened by Labs to carry the room (no decoder audio)
};

static const int SP_MAX_STREAMS = 8;
static const int SP_MAX_SLOTS = 64;
static const uint32_t SP_MAX_FRAMES = 8192;
// A fresh convolver is silent through the room's pre-delay (~32 ms) and thin until its early
// echoes are in (~200 ms). It listens that long before it is heard, as in the stereo chain.
static const uint32_t SP_WARMUP_FRAMES = 11200;
static CRITICAL_SECTION g_spLock;
static SpStream g_spStreams[SP_MAX_STREAMS];
static SpSlot g_spSlots[SP_MAX_SLOTS];
static float g_spWet[SP_MAX_FRAMES];
static float g_spWetOld[SP_MAX_FRAMES];
static float g_spZero[SP_MAX_FRAMES];
static volatile LONG g_spUnknownObjectLogged = 0;

static thread_local void* t_spCurrentStream = nullptr; // stream inside Begin..End on this thread

static void SpRaisePoolTarget(LONG target) {
    if (target > SP_POOL_MAX) target = SP_POOL_MAX;
    if (target > InterlockedCompareExchange(&g_spPoolTarget, 0, 0)) {
        InterlockedExchange(&g_spPoolTarget, target);
    }
    SetEvent(g_spPoolEvent);
}

static SpStream* SpFindStream(void* ptr) {
    for (int i = 0; i < SP_MAX_STREAMS; ++i) {
        if (g_spStreams[i].ptr == ptr) return &g_spStreams[i];
    }
    return nullptr;
}

// A place in the table: an empty one, else the stream that has been quiet the longest.
static SpStream* SpNewStreamEntry() {
    SpStream* pick = &g_spStreams[0];
    for (int i = 0; i < SP_MAX_STREAMS; ++i) {
        if (!g_spStreams[i].ptr) return &g_spStreams[i];
        if (g_spStreams[i].lastUsed < pick->lastUsed) pick = &g_spStreams[i];
    }
    return pick;
}

static void SpFreeSlot(SpSlot& s) {
    SpRetire(s.next);
    SpRetire(s.conv);
    memset(&s, 0, sizeof(s));
}

static int SpSlotIndex(const SpSlot* s) { return (int)(s - g_spSlots); }

// A new object: nothing in its past, so its ring is silence.
static void SpClearRing(SpSlot* s) {
    memset(g_spRing[SpSlotIndex(s)], 0, sizeof(g_spRing[0]));
}

static SpSlot* SpFindSlot(void* obj) {
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        if (g_spSlots[i].obj == obj) return &g_spSlots[i];
    }
    return nullptr;
}

// A stream we never saw being activated (created before the hooks, or through a
// path that skips ActivateSpatialAudioStream). Windows spatial objects are mono
// float32; assume 48 kHz until told otherwise.
static SpStream* SpAdoptStream(void* ptr) {
    SpStream* st = SpNewStreamEntry();
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        if (g_spSlots[i].obj && g_spSlots[i].stream == st->ptr) SpFreeSlot(g_spSlots[i]);
    }
    { SlowReverb* keep = st->reverb; memset(st, 0, sizeof(*st)); st->reverb = keep; }
    st->ptr = ptr;
    st->lastUsed = GetTickCount64();
    st->supported = true;
    st->rate = 48000;
    Log("SPATIAL adopted a stream that was already running (%p)", ptr);
    SpRaisePoolTarget(40); // 19 bed channels + 16 objects + spare
    return st;
}

typedef HRESULT (STDMETHODCALLTYPE* SpGetTypeFn)(void* self, UINT32* type);

// An object we never saw being activated: give it a slot now.
static SpSlot* SpAdoptObject(void* obj, void* stream, int family) {
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        SpSlot& s = g_spSlots[i];
        if (s.obj) continue;
        UINT32 type = 0;
        SpGetTypeFn getType = (SpGetTypeFn)(*(void***)obj)[6]; // ISpatialAudioObjectBase::GetAudioObjectType
        if (FAILED(getType(obj, &type))) type = SP_TYPE_DYNAMIC;
        s.obj = obj;
        s.stream = stream;
        s.type = type;
        s.family = family;
        s.skip = (type & SP_TYPE_LFE) != 0;
        s.lastSeen = GetTickCount64();
        SpClearRing(&s);
        return &s;
    }
    return nullptr;
}

static HRESULT SpGetBufferCommon(int family, void* self, BYTE** buffer, UINT32* bytes) {
    HRESULT hr = g_spOrigGetBuffer[family](self, buffer, bytes);
    if (SUCCEEDED(hr) && buffer && *buffer && bytes) {
        EnterCriticalSection(&g_spLock);
        SpSlot* s = SpFindSlot(self);
        if (!s && t_spCurrentStream) {
            SpStream* cur = SpFindStream(t_spCurrentStream);
            if (cur && cur->supported) {
                s = SpAdoptObject(self, t_spCurrentStream, family);
                if (s && !cur->objSeen) { cur->objFamily = family; cur->objSeen = true; }
                if (s && InterlockedExchange(&g_spUnknownObjectLogged, 1) == 0) {
                    Log("SPATIAL adopting objects activated before the hook (first type=0x%X)", s->type);
                }
            }
        }
        if (s) {
            SpStream* st = SpFindStream(s->stream);
            if (st) {
                s->buffer = (float*)*buffer;
                s->frames = *bytes / sizeof(float);
                s->pass = st->pass;
                if (st->speed) {
                    // The decoder writes "ask" frames into our buffer; End fills the
                    // real one from the resampler.
                    s->real = s->buffer;
                    s->realFrames = s->frames;
                    s->buffer = g_spPriv[SpSlotIndex(s)];
                    s->frames = st->ask;
                    memset(s->buffer, 0, st->ask * sizeof(float));
                    *buffer = (BYTE*)s->buffer;
                    *bytes = st->ask * sizeof(float);
                }
            }
        } else if (t_spCurrentStream) {
            // No slot (table full): in speed mode the decoder writes "ask" frames,
            // which may be more than Windows' buffer holds. Let it write into a
            // throwaway buffer and leave the real one silent for this pass.
            SpStream* cur = SpFindStream(t_spCurrentStream);
            if (cur && cur->speed) {
                static float dummy[8192];
                memset(*buffer, 0, *bytes);
                *buffer = (BYTE*)dummy;
                *bytes = cur->ask * sizeof(float);
            }
        }
        LeaveCriticalSection(&g_spLock);
    }
    return hr;
}

template <int F>
static HRESULT STDMETHODCALLTYPE SpHookGetBuffer(void* self, BYTE** buffer, UINT32* bytes) {
    return SpGetBufferCommon(F, self, buffer, bytes);
}

template <int F>
static HRESULT STDMETHODCALLTYPE SpHookEndOfStream(void* self, UINT32 frames) {
    EnterCriticalSection(&g_spLock);
    SpSlot* s = SpFindSlot(self);
    if (s) s->ended = true;
    LeaveCriticalSection(&g_spLock);
    return g_spOrigEndOfStream[F](self, frames);
}

// The decoder can drop an object without SetEndOfStream. Without this hook its
// slot would keep the freed pointer for up to 10 s and the tail code below would
// call GetBuffer on freed memory. When the last reference goes, the slot goes too.
template <int F>
static ULONG STDMETHODCALLTYPE SpHookRelease(void* self) {
    bool ours = false;
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        if (g_spSlots[i].obj == self) { ours = true; break; }
    }
    if (!ours) return g_spOrigRelease[F](self); // most Release calls are not ours: no lock
    EnterCriticalSection(&g_spLock);
    const ULONG left = g_spOrigRelease[F](self);
    if (left == 0) {
        SpSlot* s = SpFindSlot(self);
        if (s) SpFreeSlot(*s);
    }
    LeaveCriticalSection(&g_spLock);
    return left;
}

template <int F>
static void SpHookObjectVtableT(void* object) {
    if (InterlockedCompareExchange(&g_spObjectHooked[F], 1, 0) != 0) return;
    void** vt = *(void***)object;
    // ISpatialAudioObjectBase: IUnknown(0-2), GetBuffer(3), SetEndOfStream(4)
    MH_STATUS c1 = SpHook(vt[3], (LPVOID)SpHookGetBuffer<F>, (LPVOID*)&g_spOrigGetBuffer[F]);
    MH_STATUS c2 = SpHook(vt[4], (LPVOID)SpHookEndOfStream<F>, (LPVOID*)&g_spOrigEndOfStream[F]);
    MH_STATUS c3 = SpHook(vt[2], (LPVOID)SpHookRelease<F>, (LPVOID*)&g_spOrigRelease[F]);
    Log("SPATIAL object hooks family=%d GetBuffer %d SetEndOfStream %d Release %d (code %p)", F,
        c1, c2, c3, vt[3]);
}

static void SpHookObjectVtable(void* object, int family) {
    if (family == 0) SpHookObjectVtableT<0>(object);
    else if (family == 1) SpHookObjectVtableT<1>(object);
    else SpHookObjectVtableT<2>(object);
}

static HRESULT SpActivateObjectCommon(int family, void* self, UINT32 type, void** out) {
    HRESULT hr = g_spOrigActivateObject[family](self, type, out);
    if (FAILED(hr) || !out || !*out) return hr;
    SpHookObjectVtable(*out, family);

    EnterCriticalSection(&g_spLock);
    SpStream* st = SpFindStream(self);
    if (st && st->supported) {
        if (!st->objSeen) { st->objFamily = family; st->objSeen = true; }
        SpSlot* s = SpFindSlot(*out); // a freed object's address can come back
        if (s) {
            SpFreeSlot(*s);
        } else {
            for (int i = 0; i < SP_MAX_SLOTS; ++i) {
                if (!g_spSlots[i].obj) { s = &g_spSlots[i]; break; }
            }
        }
        if (s) {
            s->obj = *out;
            s->stream = self;
            s->type = type;
            s->family = family;
            s->skip = (type & SP_TYPE_LFE) != 0;
            s->lastSeen = GetTickCount64();
            SpClearRing(s);
        } else {
            Log("SPATIAL slot table full, object type=0x%X stays dry", type);
        }
    }
    LeaveCriticalSection(&g_spLock);
    return hr;
}

template <int F>
static HRESULT STDMETHODCALLTYPE SpHookActivateObject(void* self, UINT32 type, void** out) {
    return SpActivateObjectCommon(F, self, type, out);
}

static double SpWantedRatio() {
    double r = (double)InterlockedCompareExchange(&g_requestedRatioMicro, 0, 0) / 1e6;
    if (r < 0.5) r = 0.5;
    if (r > 1.3) r = 1.3; // the resampler's tables end here (slider max)
    return r;
}

// Begin: decide this pass's speed and how many frames the decoder must write so
// that every output frame's filter window is filled. Caller holds g_spLock.
static void SpPlanSpeed(SpStream* st) {
    const UINT32 real = st->frames;
    const double want = SpWantedRatio();
    const bool tablesReady = g_waTableSource && g_waTableSource->Ready();
    if (!st->supported || !tablesReady || real == 0 || real > 2048) {
        st->speed = false;
        return;
    }
    if (st->exiting) {
        st->exiting = false;
        st->speed = false;
        Log("SPATIAL speed off");
    }
    if (!st->speed) {
        if (fabs(want - 1.0) < 1e-6) return;
        // Start at 1.0 right where the direct output stopped; the ring already
        // holds the recent input, so there is no gap.
        st->speed = true;
        st->ratio = 1.0;
        st->outPos = (double)st->inFed; // next frame the direct path would have played
        st->unityPasses = 0;
        Log("SPATIAL speed on: ratio=%.4f frames=%u", want, real);
    }
    // Glide ~0.3 per second, like dragging the slider.
    const double step = 0.003;
    if (st->ratio < want) st->ratio = st->ratio + step < want ? st->ratio + step : want;
    else if (st->ratio > want) st->ratio = st->ratio - step > want ? st->ratio - step : want;
    if (fabs(st->ratio - 1.0) < 1e-9 && fabs(want - 1.0) < 1e-9) {
        if (++st->unityPasses > 300) {
            // 3 s back at 1x: hand back to the direct path. The resampled signal
            // runs ~1 ms behind the direct one, so this last pass asks for exactly
            // one buffer and End crossfades from the resampled to the direct audio.
            st->exiting = true;
            st->ask = real;
            return;
        }
    } else {
        st->unityPasses = 0;
    }
    const double lastPos = st->outPos + (double)(real - 1) * st->ratio;
    const int64_t lastNeeded = (int64_t)floor(lastPos) + SincResampler::HALF;
    int64_t ask = lastNeeded + 1 - (int64_t)st->inFed;
    if (ask < 0) ask = 0;
    if (ask > (int64_t)SP_MAX_FRAMES) ask = SP_MAX_FRAMES;
    st->ask = (UINT32)ask;
}

// Append n input frames (null = silence) to an object's ring at source frame "at".
static void SpRingWrite(SpSlot& s, uint64_t at, const float* in, uint32_t n) {
    float* ring = g_spRing[SpSlotIndex(&s)];
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t k = (uint32_t)((at + i) & (SP_RING - 1));
        const float v = in ? in[i] : 0.0f;
        ring[k] = v;
        ring[k + SP_RING] = v;
    }
}

// n output frames from an object's ring, starting at source position pos.
static void SpRingResample(SpSlot& s, double pos, double ratio, float* out, uint32_t n) {
    const float* ring = g_spRing[SpSlotIndex(&s)];
    const float* table = g_waTableSource->TableFor(ratio);
    const int HALF = SincResampler::HALF, TAPS = SincResampler::TAPS, PH = SincResampler::PHASES;
    for (uint32_t k = 0; k < n; ++k) {
        const double p = pos + (double)k * ratio;
        const int64_t i0 = (int64_t)floor(p);
        const double phase = (p - (double)i0) * PH;
        const int ph = (int)phase;
        const __m128 vmix = _mm_set1_ps((float)(phase - ph));
        const float* r0 = table + (size_t)ph * TAPS;
        const float* r1 = r0 + TAPS;
        const float* src = ring + (uint32_t)((uint64_t)(i0 - (HALF - 1)) & (SP_RING - 1));
        __m128 acc = _mm_setzero_ps();
        for (int j = 0; j < TAPS; j += 4) {
            const __m128 a0 = _mm_loadu_ps(r0 + j), a1 = _mm_loadu_ps(r1 + j);
            const __m128 c = _mm_add_ps(a0, _mm_mul_ps(_mm_sub_ps(a1, a0), vmix));
            acc = _mm_add_ps(acc, _mm_mul_ps(_mm_loadu_ps(src + j), c));
        }
        float v[4];
        _mm_storeu_ps(v, acc);
        out[k] = v[0] + v[1] + v[2] + v[3];
    }
}

// Extra reverb / slowed + reverb on the objects, after the room: the mix of
// all objects (LFE left out) goes through one SlowReverb; its left and right go
// back out through the front left / right bed channels. Caller holds g_spLock.
static float g_spMono[SP_MAX_FRAMES];
// Test switch (assets\modes\sp_tail.flag): stop feeding the room and silence the
// dry objects, so a loopback recording holds only the room's own decay.
static bool g_spTailTest = false;
// Extra room level on spatial objects only, in dB (assets\modes\sp_reverb_db.txt,
// re-read every 0.5 s, default +12: user tuned by ear 2026-12-16). Measured equal to stereo on paper, but Dolby's
// headphone render buries it, so the user tunes it by ear.
static float g_spReverbBoost = 3.981f; // +12 dB
static float g_spWetL[SP_MAX_FRAMES];
static float g_spWetR[SP_MAX_FRAMES];
static void SpReverb(SpStream* st, void* self, uint32_t n) {
    if (n == 0 || n > SP_MAX_FRAMES) return;
    const float rate = st->rate ? (float)st->rate : 48000.0f;
    float target = 0.0f;
    if (st->speed && st->ratio < 1.0) {
        target = (float)((1.0 - st->ratio) / (1.0 - SP_REVERB_FULL_AT));
        if (target > 1.0f) target = 1.0f;
    }
    target = fmaxf(target, RoomReverbAmount());
    if (target > 0.0f) {
        st->reverbQuiet = 0;
        if (!st->reverb) st->reverb = new SlowReverb();
        if (!st->reverbRunning || st->reverb->Rate() != rate) {
            st->reverb->Setup(rate);
            st->reverbRunning = true;
        }
    } else if (st->reverbRunning && st->reverbMix < 1e-4f) {
        st->reverbQuiet += n;
        if (st->reverbQuiet > (uint32_t)(3.0f * rate)) {
            st->reverbRunning = false;
            st->reverbMix = 0.0f;
        }
    }
    if (!st->reverbRunning) return;

    // The room comes back through three static pairs around the listener: front,
    // side and back. Through the front pair alone Dolby placed it among the music,
    // which covered its tail (measured 2026-12-16: same decay and level as the
    // stereo path, but heard as "a quick drop then hardly anything").
    static const UINT32 kPairs[3][2] = {
        {AudioObjectType_FrontLeft, AudioObjectType_FrontRight},
        {AudioObjectType_SideLeft, AudioObjectType_SideRight},
        {AudioObjectType_BackLeft, AudioObjectType_BackRight}};
    SpSlot* ret[3][2] = {};
    memset(g_spMono, 0, n * sizeof(float));
    double dry = 0.0;
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        SpSlot& s = g_spSlots[i];
        if (!s.obj || s.stream != self || !s.outX || s.outN != n) continue;
        if (s.type & SP_TYPE_LFE) continue;
        for (int pr = 0; pr < 3; ++pr)
            for (int c = 0; c < 2; ++c)
                if (s.type == kPairs[pr][c]) ret[pr][c] = &s;
        for (uint32_t k = 0; k < n; ++k) {
            g_spMono[k] += s.outX[k];
            dry += (double)s.outX[k] * s.outX[k];
        }
    }
    // This stream may have no static channels of its own (Dolby sends LFE plus
    // positioned objects only). Open the missing ones ourselves, once; they start
    // carrying the room from the next pass.
    // Wait until the decoder's own objects exist (that tells us which object
    // family this stream wants), then try up to 3 times, 1 s apart.
    if (!st->ownDone && st->objSeen && st->ownTries < 3 && g_spOrigActivateObject[st->objFamily] &&
        (st->ownTries == 0 || st->pass % 100 == 0)) {
        ++st->ownTries;
        bool allOk = true;
        for (int pr = 0; pr < 3; ++pr)
            for (int c = 0; c < 2; ++c) {
                if (ret[pr][c]) continue;
                void* obj = nullptr;
                const HRESULT hr = SpActivateObjectCommon(st->objFamily, self, kPairs[pr][c], &obj);
                SpSlot* mine = (SUCCEEDED(hr) && obj) ? SpFindSlot(obj) : nullptr;
                if (mine) { mine->own = true; mine->skip = true; }
                else allOk = false;
                Log("SPATIAL room return: opened own type=0x%X family=%d hr=0x%08lX %s",
                    kPairs[pr][c], st->objFamily, (unsigned long)hr, mine ? "ok" : "no slot");
            }
        if (allOk) st->ownDone = true;
    }
    int pairs = 0;
    for (int pr = 0; pr < 3; ++pr) if (ret[pr][0] && ret[pr][1]) ++pairs;
    if (pairs == 0) return;

    // Level match. On stereo songs the room gets L and R, whose power together is
    // the whole dry mix. Here it gets the same signal on both inputs, so that
    // signal should carry half the dry power: g = sqrt(dry / (2 x sum)). How much
    // the plain sum of objects carries varies a lot between Atmos mixes (objects
    // overlap, cancel, or sit apart), so it is measured over ~2 s and followed.
    double sum = 0.0;
    for (uint32_t k = 0; k < n; ++k) sum += (double)g_spMono[k] * g_spMono[k];
    const double a = (double)n / (2.0 * rate);
    if (st->sendGain <= 0.0f) { st->sendGain = 0.5f; st->dryPow = dry; st->sumPow = sum; }
    st->dryPow += (dry - st->dryPow) * a;
    st->sumPow += (sum - st->sumPow) * a;
    float wantGain = st->sendGain;
    if (st->dryPow > 1e-9 * n && st->sumPow > 1e-12 * n) {
        wantGain = (float)sqrt(st->dryPow / (2.0 * st->sumPow));
        if (wantGain < 0.1f) wantGain = 0.1f;
        if (wantGain > 4.0f) wantGain = 4.0f;
    }

    const float smooth = 1.0f - expf(-1.0f / (0.25f * rate));
    float mix = st->reverbMix;
    float send = st->sendGain;
    const float gainStep = (wantGain - send) / (float)n; // glide within the pass
    for (uint32_t k = 0; k < n; ++k) {
        mix += (target - mix) * smooth;
        send += gainStep;
        float wetL, wetR;
        const float in = g_spTailTest ? 0.0f : g_spMono[k] * send;
        st->reverb->Process(in, in, wetL, wetR);
        g_spMono[k] = g_spTailTest ? 0.0f : 1.0f - SP_REVERB_DRY_DUCK * mix; // duck gain
        g_spWetL[k] = wetL * SP_REVERB_WET * mix;
        g_spWetR[k] = wetR * SP_REVERB_WET * mix;
    }
    st->reverbMix = mix;
    st->sendGain = wantGain;
    // Duck the dry objects a touch, as the stereo path does, then add the room.
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        SpSlot& s = g_spSlots[i];
        if (!s.obj || s.stream != self || !s.outX || s.outN != n || (s.type & SP_TYPE_LFE)) continue;
        for (uint32_t k = 0; k < n; ++k) s.outX[k] *= g_spMono[k];
    }
    // Same total room power as one pair: each pair gets 1/sqrt(pairs).
    const float g = g_spReverbBoost / sqrtf((float)pairs);
    static const uint32_t kDelay[2] = {529, 1103}; // side 11 ms, back 23 ms at 48 kHz
    const uint32_t mask = 2047;
    uint32_t pos = st->revPos;
    for (uint32_t k = 0; k < n; ++k, ++pos) {
        const float l = g_spWetL[k] * g, r = g_spWetR[k] * g;
        if (ret[0][0] && ret[0][1]) { ret[0][0]->outX[k] += l; ret[0][1]->outX[k] += r; }
        for (int d = 0; d < 2; ++d) {
            float* dl = st->revDelay[d][0];
            float* dr = st->revDelay[d][1];
            dl[pos & mask] = l;
            dr[pos & mask] = r;
            const uint32_t at = (pos - kDelay[d]) & mask;
            SpSlot* pl = ret[d + 1][0];
            SpSlot* pr = ret[d + 1][1];
            if (pl && pr) { pl->outX[k] += dl[at]; pr->outX[k] += dr[at]; }
        }
    }
    st->revPos = pos;
}

template <int F>
static HRESULT STDMETHODCALLTYPE SpHookBegin(void* self, UINT32* dynamicCount, UINT32* frames) {
    HRESULT hr = g_spOrigBegin[F](self, dynamicCount, frames);
    if (SUCCEEDED(hr)) {
        EnterCriticalSection(&g_spLock);
        SpStream* st = SpFindStream(self);
        if (!st) st = SpAdoptStream(self);
        st->lastUsed = GetTickCount64();
        st->pass++;
        st->frames = frames ? *frames : 0;
        SpPlanSpeed(st);
        if (st->speed && frames) *frames = st->ask;
        t_spCurrentStream = self;
        LeaveCriticalSection(&g_spLock);
    }
    return hr;
}

// One object, one pass: dry/room crossfade in place.
static void SpProcessSlot(SpSlot& s, float* x, uint32_t n, bool bypass, LONG gen) {
    DenormalGuard denormals;
    float target = bypass ? 0.0f : 1.0f;
    if (!bypass) {
        if (s.stale) {
            SpRetire(s.next);
            s.next = nullptr;
            SpRetire(s.conv);
            s.conv = nullptr;
            s.mix = 0.0f;
        }
        s.stale = false;
        if (s.next && s.next->gen != gen) { // changed again before it was heard
            if (s.nextMix > 0.5f) { SpRetire(s.conv); s.conv = s.next; }
            else SpRetire(s.next);
            s.next = nullptr;
        }
        if (!s.conv) {
            s.conv = SpAcquire(s.kind);
            s.mix = 0.0f;
            s.warm = SP_WARMUP_FRAMES;
        } else if (s.conv->gen != gen && !s.next) {
            // Profile changed: the old room plays on until the new one has filled up.
            s.next = SpAcquire(s.kind);
            s.nextWarm = SP_WARMUP_FRAMES;
            s.nextMix = 0.0f;
        }
        if (!s.conv || s.warm) target = 0.0f;
    }

    bool loud = false;
    for (uint32_t i = 0; i < n; ++i) {
        if (fabsf(x[i]) > IR_SILENCE) { loud = true; break; }
    }
    s.quiet = loud ? 0 : s.quiet + n;

    if (!s.conv || (s.mix <= 0.0f && bypass)) {
        if (bypass && s.conv) s.stale = true; // its input stopped; old echoes inside
        return;
    }

    s.conv->conv->process(x, g_spWet, n);
    const float makeup = s.conv->makeup;
    for (uint32_t i = 0; i < n; ++i) g_spWet[i] *= makeup;
    s.warm = s.warm > n ? s.warm - n : 0;
    if (s.next) {
        s.next->conv->process(x, g_spWetOld, n);
        if (s.nextWarm > n) {
            s.nextWarm -= n;
        } else {
            s.nextWarm = 0;
            const float nextMakeup = s.next->makeup;
            const float fade = 1.0f / (float)BYPASS_FADE_FRAMES;
            for (uint32_t i = 0; i < n; ++i) {
                s.nextMix = s.nextMix + fade < 1.0f ? s.nextMix + fade : 1.0f;
                g_spWet[i] = g_spWet[i] * (1.0f - s.nextMix) + g_spWetOld[i] * nextMakeup * s.nextMix;
            }
            if (s.nextMix >= 1.0f) {
                SpRetire(s.conv);
                s.conv = s.next;
                s.next = nullptr;
            }
        }
    }

    const float step = 1.0f / (float)BYPASS_FADE_FRAMES;
    float mix = s.mix;
    for (uint32_t i = 0; i < n; ++i) {
        if (mix < target) { mix += step; if (mix > target) mix = target; }
        else if (mix > target) { mix -= step; if (mix < target) mix = target; }
        x[i] = x[i] * (1.0f - mix) + g_spWet[i] * mix;
    }
    s.mix = mix;
}

static volatile bool g_spMuteTest = false;

// The test switches and the reverb level, read every 500 ms by the profile watcher: opening
// files on the audio thread can stall the sound.
static void SpCheckTestSwitches() {
    wchar_t path[MAX_PATH];
    RootPath(path, MAX_PATH, L"assets\\modes\\sp_mute.flag");
    const bool mute = GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    if (mute != g_spMuteTest) Log("SPATIAL test mute %s", mute ? "ON" : "OFF");
    g_spMuteTest = mute;
    RootPath(path, MAX_PATH, L"assets\\modes\\sp_tail.flag");
    const bool tail = GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    if (tail != g_spTailTest) Log("SPATIAL test tail-only %s", tail ? "ON" : "OFF");
    g_spTailTest = tail;
    RootPath(path, MAX_PATH, L"assets\\modes\\sp_reverb_db.txt");
    float db = 12.0f;
    HANDLE fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        char txt[32] = {};
        DWORD got = 0;
        if (ReadFile(fh, txt, sizeof(txt) - 1, &got, nullptr) && got) {
            txt[got] = 0;
            db = (float)atof(txt);
        }
        CloseHandle(fh);
    }
    if (db < -20.0f) db = -20.0f;
    if (db > 20.0f) db = 20.0f;
    const float boost = powf(10.0f, db / 20.0f);
    if (fabsf(boost - g_spReverbBoost) > 1e-4f) Log("SPATIAL reverb boost %+.1f dB", db);
    g_spReverbBoost = boost;
}

template <int F>
static HRESULT STDMETHODCALLTYPE SpHookEnd(void* self) {
    t_spCurrentStream = nullptr;
    EnterCriticalSection(&g_spLock);
    SpStream* st = SpFindStream(self);
    if (st && st->supported) {
        const bool bypass = InterlockedCompareExchange(&g_bypassFlag, 0, 0) != 0;
        const bool roomOff = InterlockedCompareExchange(&g_roomOff, 0, 0) != 0;
        const LONG gen = InterlockedCompareExchange(&g_spGen, 0, 0);
        const ULONGLONG now = GetTickCount64();
        int active = 0, wet = 0, tails = 0;
        float inPeak = 0.0f, outPeak = 0.0f;
        const bool speed = st->speed;
        const uint32_t fed = speed ? st->ask : st->frames; // source frames this pass
        // Test switch (assets\modes\sp_mute.flag): silence every object, to prove
        // on a loopback recording that what Labs writes is what Windows renders.
        const bool spMute = g_spMuteTest;

        for (int i = 0; i < SP_MAX_SLOTS; ++i) {
            SpSlot& s = g_spSlots[i];
            if (!s.obj) continue;
            if (s.stream != self) {
                // Slots of a stream that went away without telling us.
                if (now - s.lastSeen > 10000) SpFreeSlot(s);
                continue;
            }

            if (s.own) {
                // Our room-return object: a silent buffer the room is added into.
                BYTE* b = nullptr;
                UINT32 bytes = 0;
                if (SUCCEEDED(g_spOrigGetBuffer[s.family](s.obj, &b, &bytes)) && b) {
                    uint32_t m = bytes / sizeof(float);
                    if (m > st->frames) m = st->frames;
                    memset(b, 0, bytes);
                    s.outX = m <= SP_MAX_FRAMES ? (float*)b : nullptr;
                    s.outN = s.outX ? m : 0;
                    s.lastSeen = now;
                }
                continue;
            }
            float* x = nullptr;
            uint32_t n = 0;
            const bool have = s.pass == st->pass && s.buffer;
            // Dry input into the ring first (room below works in place). An object
            // the decoder skipped this pass gets silence, so all rings stay aligned.
            {
                uint32_t got = have ? (s.frames < fed ? s.frames : fed) : 0;
                if (got) SpRingWrite(s, st->inFed, s.buffer, got);
                if (got < fed) SpRingWrite(s, st->inFed + got, nullptr, fed - got);
            }
            if (have) {
                s.lastSeen = now;
                if (speed) {
                    x = s.real;
                    n = s.realFrames < st->frames ? s.realFrames : st->frames;
                    if (x && n) SpRingResample(s, st->outPos, st->ratio, x, n);
                    if (x && n && st->exiting) {
                        const float* direct = s.buffer; // this pass's input, unshifted
                        const uint32_t m = s.frames < n ? s.frames : n;
                        for (uint32_t k = 0; k < n; ++k) {
                            const float t = (float)(k + 1) / (float)n;
                            x[k] = x[k] * (1.0f - t) + (k < m ? direct[k] : 0.0f) * t;
                        }
                    }
                } else {
                    x = s.buffer;
                    n = s.frames;
                }
            } else if (!s.ended && !s.skip && s.conv && (s.mix > 0.0f || s.warm) && st->frames &&
                       s.quiet < s.conv->irFrames) {
                // The decoder left this object out of the pass, but its room is
                // still ringing: keep the tail going in the same spot.
                BYTE* buffer = nullptr;
                UINT32 bytes = 0;
                if (SUCCEEDED(g_spOrigGetBuffer[s.family](s.obj, &buffer, &bytes)) && buffer) {
                    x = (float*)buffer;
                    n = bytes / sizeof(float);
                    if (n > st->frames) n = st->frames;
                    if (speed) SpRingResample(s, st->outPos, st->ratio, x, n);
                    else memset(x, 0, n * sizeof(float));
                    ++tails;
                }
            } else if (now - s.lastSeen > 10000) {
                SpFreeSlot(s);
                continue;
            }

            if (x && n && n <= SP_MAX_FRAMES && !s.skip) {
                ++active;
                if (st->logPass == 0 || st->pass - st->logPass >= 1000) {
                    for (uint32_t k = 0; k < n; ++k) {
                        if (fabsf(x[k]) > inPeak) inPeak = fabsf(x[k]);
                    }
                }
                SpProcessSlot(s, x, n, bypass || roomOff, gen);
                if (s.conv && s.mix > 0.0f) ++wet;
                if (st->logPass == 0 || st->pass - st->logPass >= 1000) {
                    for (uint32_t k = 0; k < n; ++k) {
                        if (fabsf(x[k]) > outPeak) outPeak = fabsf(x[k]);
                    }
                }
            }
            s.outX = (x && n && n <= SP_MAX_FRAMES) ? x : nullptr;
            s.outN = s.outX ? n : 0;
            s.buffer = nullptr;
            s.real = nullptr;
            if (s.ended) SpFreeSlot(s);
        }

        SpReverb(st, self, st->frames);
        for (int i = 0; i < SP_MAX_SLOTS; ++i) {
            SpSlot& s = g_spSlots[i];
            if (s.stream != self) continue;
            if (spMute && s.outX) memset(s.outX, 0, s.outN * sizeof(float));
            s.outX = nullptr;
            s.outN = 0;
        }
        st->inFed += fed;
        if (speed) st->outPos += (double)st->frames * st->ratio;

        if (!st->typesLogged && st->pass >= 100) {
            st->typesLogged = true;
            char list[512];
            int len = 0;
            for (int i = 0; i < SP_MAX_SLOTS && len < 480; ++i) {
                const SpSlot& s = g_spSlots[i];
                if (s.obj && s.stream == self)
                    len += snprintf(list + len, sizeof(list) - len, "%s0x%X%s", len ? " " : "",
                                    s.type, s.own ? "(own)" : "");
            }
            list[len] = 0;
            Log("SPATIAL object types: %s", list);
        }
        if (st->logPass == 0 || st->pass - st->logPass >= 1000) {
            st->logPass = st->pass ? st->pass : 1;
            EnterCriticalSection(&g_spPoolLock);
            int ready = g_spReadyCount;
            LeaveCriticalSection(&g_spPoolLock);
            Log("SPATIAL pass=%u frames=%u objects=%d withRoom=%d tails=%d bypass=%d "
                "inPeak=%.4f outPeak=%.4f poolReady=%d gen=%ld speed=%d ratio=%.4f ask=%u "
                "reverb=%.2f send=%.2f",
                st->pass, st->frames, active, wet, tails, bypass ? 1 : 0, inPeak, outPeak,
                ready, gen, speed ? 1 : 0, speed ? st->ratio : 1.0, fed, st->reverbMix,
                st->sendGain);
        }
    }
    LeaveCriticalSection(&g_spLock);
    const HRESULT hr = g_spOrigEnd[F](self);
    if (FAILED(hr) && st) {
        static volatile LONG endFails = 0;
        const LONG k = InterlockedIncrement(&endFails);
        if (k <= 5 || k % 1000 == 0)
            Log("SPATIAL End failed hr=0x%08lX (count %ld, speed=%d ask=%u)", (unsigned long)hr,
                k, st->speed ? 1 : 0, st->ask);
    }
    return hr;
}

template <int F>
static void SpHookStreamVtableT(void* stream) {
    if (InterlockedCompareExchange(&g_spStreamHooked[F], 1, 0) != 0) return;
    void** vt = *(void***)stream;
    // ISpatialAudioObjectRenderStreamBase: IUnknown(0-2), GetAvailableDynamicObjectCount(3),
    // GetService(4), Start(5), Stop(6), Reset(7), BeginUpdatingAudioObjects(8),
    // EndUpdatingAudioObjects(9).
    // Plain stream: ActivateSpatialAudioObject(10).
    // Metadata stream: ActivateSpatialAudioObjectForMetadataCommands(10),
    //                  ActivateSpatialAudioObjectForMetadataItems(11).
    MH_STATUS c1 = SpHook(vt[8], (LPVOID)SpHookBegin<F>, (LPVOID*)&g_spOrigBegin[F]);
    MH_STATUS c2 = SpHook(vt[9], (LPVOID)SpHookEnd<F>, (LPVOID*)&g_spOrigEnd[F]);
    MH_STATUS c3, c4 = MH_OK;
    if (F == 0) {
        c3 = SpHook(vt[10], (LPVOID)SpHookActivateObject<0>, (LPVOID*)&g_spOrigActivateObject[0]);
    } else {
        c3 = SpHook(vt[10], (LPVOID)SpHookActivateObject<1>, (LPVOID*)&g_spOrigActivateObject[1]);
        c4 = SpHook(vt[11], (LPVOID)SpHookActivateObject<2>, (LPVOID*)&g_spOrigActivateObject[2]);
    }
    Log("SPATIAL stream hooks family=%d Begin %d End %d ActivateObject %d/%d (code %p)", F, c1,
        c2, c3, c4, vt[8]);
}

static void SpHookStreamVtable(void* stream, bool metadata) {
    if (metadata) SpHookStreamVtableT<1>(stream);
    else SpHookStreamVtableT<0>(stream);
}

static HRESULT STDMETHODCALLTYPE SpHookActivateStream(void* self, const PROPVARIANT* params,
                                                      const IID& riid, void** out) {
    HRESULT hr = g_spOrigActivateStream(self, params, riid, out);
    UINT32 staticMask = 0, maxDynamic = 0, rate = 0, channels = 0, bits = 0, tag = 0;
    bool isFloat = false;
    if (params && params->vt == VT_BLOB && params->blob.pBlobData &&
        params->blob.cbSize >= sizeof(SpatialAudioObjectRenderStreamActivationParams)) {
        const SpatialAudioObjectRenderStreamActivationParams* p =
            (const SpatialAudioObjectRenderStreamActivationParams*)params->blob.pBlobData;
        staticMask = (UINT32)p->StaticObjectTypeMask;
        maxDynamic = p->MaxDynamicObjectCount;
        if (p->ObjectFormat) {
            const WAVEFORMATEX* f = p->ObjectFormat;
            rate = f->nSamplesPerSec;
            channels = f->nChannels;
            bits = f->wBitsPerSample;
            tag = f->wFormatTag;
            if (tag == WAVE_FORMAT_IEEE_FLOAT) isFloat = true;
            if (tag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) {
                const WAVEFORMATEXTENSIBLE* ext = (const WAVEFORMATEXTENSIBLE*)f;
                isFloat = ext->SubFormat.Data1 == 3; // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
            }
        }
    }
    const bool isPlainStream = IsEqualIID(riid, kSpIID_ISpatialAudioObjectRenderStream) != 0;
    const bool isMetadataStream =
        IsEqualIID(riid, kSpIID_ISpatialAudioObjectRenderStreamForMetadata) != 0;
    const bool supported = SUCCEEDED(hr) && out && *out && (isPlainStream || isMetadataStream) &&
                           isFloat &&
                           bits == 32 && channels == 1;
    Log("SPATIAL ActivateSpatialAudioStream staticMask=0x%08X maxDynamic=%u rate=%u ch=%u "
        "bits=%u tag=0x%X float=%d iid=%08lX hr=0x%08lX -> %s",
        staticMask, maxDynamic, rate, channels, bits, tag, isFloat ? 1 : 0, riid.Data1,
        (unsigned long)hr, supported ? "room on" : "left alone");
    if (!supported) {
        // Remember it as "leave alone". Its functions are shared with the streams we do hook, so
        // it would otherwise look like one we missed and be treated as 48 kHz.
        if (SUCCEEDED(hr) && out && *out && (isPlainStream || isMetadataStream)) {
            EnterCriticalSection(&g_spLock);
            SpStream* st = SpFindStream(*out);
            if (!st) st = SpNewStreamEntry();
            for (int i = 0; i < SP_MAX_SLOTS; ++i) {
                if (g_spSlots[i].obj && g_spSlots[i].stream == st->ptr) SpFreeSlot(g_spSlots[i]);
            }
            { SlowReverb* keep = st->reverb; memset(st, 0, sizeof(*st)); st->reverb = keep; }
            st->ptr = *out;
            st->lastUsed = GetTickCount64();
            LeaveCriticalSection(&g_spLock);
        }
        return hr;
    }

    SpHookStreamVtable(*out, isMetadataStream);
    EnterCriticalSection(&g_spLock);
    SpStream* st = SpFindStream(*out);
    if (!st) st = SpNewStreamEntry();
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        if (g_spSlots[i].obj && g_spSlots[i].stream == st->ptr) SpFreeSlot(g_spSlots[i]);
    }
    { SlowReverb* keep = st->reverb; memset(st, 0, sizeof(*st)); st->reverb = keep; }
    st->ptr = *out;
    st->lastUsed = GetTickCount64();
    st->supported = true;
    st->rate = rate;
    LeaveCriticalSection(&g_spLock);

    UINT32 bed = staticMask & ~(SP_TYPE_DYNAMIC | SP_TYPE_LFE);
    int count = 0;
    while (bed) { count += (int)(bed & 1); bed >>= 1; }
    InterlockedExchange(&g_spWantedRate, (LONG)rate);
    SpRaisePoolTarget(count + (LONG)maxDynamic + 4);
    return hr;
}

// ---- Plain WASAPI output from Media Foundation --------------------------------
// When Windows gives no spatial objects (spatial sound off, or none free), the
// Dolby decoder's output goes to a normal shared WASAPI stream instead: stereo or
// multichannel float PCM written by Media Foundation (mfcore.dll). Each channel
// gets the same mono room as an Atmos bed channel; the LFE stays dry.
// Streams opened by CoreAudioToolbox (normal songs) are left alone, the stereo
// chain already handles those.

static const IID kSpIID_IAudioRenderClient =
    {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
static const IID kSpIID_IAudioClient =
    {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const IID kSpIID_IAudioClient3 =
    {0x7ED4EE07, 0x8E67, 0x4CD4, {0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42}};

typedef HRESULT (STDMETHODCALLTYPE* WaInitializeFn)(void* self, int shareMode, DWORD flags,
                                                    LONGLONG duration, LONGLONG periodicity,
                                                    const WAVEFORMATEX* format, const GUID* session);
typedef HRESULT (STDMETHODCALLTYPE* WaInitShared3Fn)(void* self, DWORD flags, UINT32 period,
                                                     const WAVEFORMATEX* format, const GUID* session);
typedef HRESULT (STDMETHODCALLTYPE* WaGetServiceFn)(void* self, const IID& riid, void** out);
typedef HRESULT (STDMETHODCALLTYPE* WaGetBufferFn)(void* self, UINT32 frames, BYTE** data);
typedef HRESULT (STDMETHODCALLTYPE* WaReleaseBufferFn)(void* self, UINT32 frames, DWORD flags);

static WaInitializeFn g_waOrigInitialize = nullptr;
static WaInitShared3Fn g_waOrigInitShared3 = nullptr;
static WaGetServiceFn g_waOrigGetService = nullptr;
static WaGetBufferFn g_waOrigGetBuffer = nullptr;
static WaReleaseBufferFn g_waOrigReleaseBuffer = nullptr;
static volatile LONG g_waRenderHooked = 0;
typedef HRESULT (STDMETHODCALLTYPE* WaGetPaddingFn)(void* self, UINT32* padding);
typedef HRESULT (STDMETHODCALLTYPE* WaResetFn)(void* self);
typedef HRESULT (STDMETHODCALLTYPE* WaGetBufferSizeFn)(void* self, UINT32* frames);
typedef HRESULT (STDMETHODCALLTYPE* ClkGetFrequencyFn)(void* self, UINT64* freq);
typedef HRESULT (STDMETHODCALLTYPE* ClkGetPositionFn)(void* self, UINT64* pos, UINT64* qpc);
static WaGetPaddingFn g_waOrigGetPadding = nullptr;
static WaResetFn g_waOrigReset = nullptr;
static WaGetBufferSizeFn g_waGetBufferSize = nullptr; // not hooked, called directly
static ClkGetPositionFn g_clkOrigGetPosition = nullptr;
static volatile LONG g_clkHooked = 0;
static const IID kSpIID_IAudioClock =
    {0xCD63314F, 0x3FBA, 0x4A1B, {0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7}};


struct WaStream {
    void* client;
    void* render;
    bool process;       // opened by Media Foundation, float32
    WORD channels;
    DWORD rate;
    int lfe;            // channel index of the LFE, -1 if none
    MultiPeakLimiter limiter; // look-ahead limiter, same as the normal chain (zeroed is fine)
    BYTE* data;         // from the last GetBuffer
    UINT32 calls;
    signalsmith::stretch::SignalsmithStretch<float>* stretch; // pitch shift, up to 8 channels
    float* pitchIn[8];
    float* pitchOut[8];
    bool shifting;
    uint32_t fadeIn;    // frames left of a short fade after the shifter turns on/off

    // Speed path ("virtual" stream). The engine keeps playing at 1x and writes
    // into our scratch buffer instead of the device. We resample by the slider
    // ratio (speed and pitch together, like a record played faster) into a FIFO,
    // and copy that into the real device buffer as room frees up. The engine is
    // shown a padding and a clock in its own (source) frames, so it supplies
    // ratio x as much audio and its timeline runs ratio x as fast.
    bool virt;
    UINT32 bufFrames;   // real device buffer size
    float* scratch;     // what the engine writes into (bufFrames stereo frames)
    float* fifo;        // resampled frames waiting for the device
    UINT32 fifoCap, fifoStart, fifoCount;
    SincResampler* resampler;
    double ratio;       // gliding speed ratio in use
    double srcFed;      // source frames given to the resampler
    double srcAtDev;    // source position of the last frame written to the device
    UINT64 devWritten;  // frames written to the device since start / Reset
    double lastSrcReported;
    void* clock;        // the stream's IAudioClock
    UINT64 clockFreq;
    UINT32 virtCalls;
    ULONGLONG lastUsed; // for evicting the least recently used record when the table is full

    // Slowed + reverb, same room and amounts as normal songs (chain_probe.cpp).
    SlowReverb* reverb;
    float reverbMix;
    bool reverbRunning;
    uint32_t reverbQuiet;

    StereoWidener widener; // stereo streams only, same width as normal songs
    SpreadProcessor spread;        // same Spread as normal songs
    SeparationProcessor separate;  // same Pan / Clarity / Punch

};


static volatile LONG g_waShiftOff = 0; // tests only: measure the engine without our shift

static void WaFreePitch(WaStream* w) {
    delete w->stretch;
    w->stretch = nullptr;
    for (int c = 0; c < 8; ++c) {
        free(w->pitchIn[c]);
        free(w->pitchOut[c]);
        w->pitchIn[c] = w->pitchOut[c] = nullptr;
    }
    delete w->reverb;
    w->reverb = nullptr;
    free(w->scratch);
    free(w->fifo);
    w->scratch = w->fifo = nullptr;
    if (w->resampler) {
        // The destructor frees its own history; the tables belong to g_waTableSource.
        delete w->resampler;
        w->resampler = nullptr;
    }
    w->virt = false;
}

static double WaWantedRatio() {
    double r = (double)InterlockedCompareExchange(&g_requestedRatioMicro, 0, 0) / 1e6;
    if (r < 0.5) r = 0.5;
    if (r > 1.3) r = 1.3; // the resampler's tables end here (slider max)
    return r;
}
static const int WA_MAX_STREAMS = 16;
static WaStream g_waStreams[WA_MAX_STREAMS];
static float g_waChannel[SP_MAX_FRAMES];

// Windows reuses the addresses of freed audio objects. A record whose client,
// render client or clock address shows up on a new stream belongs to a stream
// that is gone: drop it, or the next lookup talks to a dead object (crashed).
// Caller holds g_spLock.
static void WaDropStale(WaStream* keep, void* client, void* render, void* clock) {
    for (int i = 0; i < WA_MAX_STREAMS; ++i) {
        WaStream* o = &g_waStreams[i];
        if (o == keep || !o->client) continue;
        if ((client && o->client == client) || (render && o->render == render) ||
            (clock && o->clock == clock)) {
            if (o->render) {
                for (int k = 0; k < SP_MAX_SLOTS; ++k) {
                    if (g_spSlots[k].obj && g_spSlots[k].stream == o->render) SpFreeSlot(g_spSlots[k]);
                }
            }
            WaFreePitch(o);
            memset(o, 0, sizeof(*o));
        }
    }
}


static void SpCallerName(void* address, char* out, size_t size) {
    out[0] = 0;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)address, &module) || !module) {
        snprintf(out, size, "?");
        return;
    }
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* base = wcsrchr(path, L'\\');
    WideCharToMultiByte(CP_UTF8, 0, base ? base + 1 : path, -1, out, (int)size, nullptr, nullptr);
}

static void WaRecord(void* client, const char* caller, int shareMode, const WAVEFORMATEX* format,
                     HRESULT hr, const char* how) {
    WORD channels = 0, bits = 0, tag = 0;
    DWORD rate = 0, mask = 0, sub = 0;
    bool isFloat = false;
    if (format) {
        channels = format->nChannels;
        rate = format->nSamplesPerSec;
        bits = format->wBitsPerSample;
        tag = format->wFormatTag;
        isFloat = tag == WAVE_FORMAT_IEEE_FLOAT;
        if (tag == WAVE_FORMAT_EXTENSIBLE && format->cbSize >= 22) {
            const WAVEFORMATEXTENSIBLE* ext = (const WAVEFORMATEXTENSIBLE*)format;
            mask = ext->dwChannelMask;
            sub = ext->SubFormat.Data1;
            isFloat = sub == 3;
        }
    }
    const bool fromMf = _strnicmp(caller, "mf", 2) == 0;
    const bool process = SUCCEEDED(hr) && fromMf && shareMode == 0 && isFloat && bits == 32 &&
                         channels >= 1 && channels <= 16;
    int lfe = -1;
    if (process && mask & 0x8) { // SPEAKER_LOW_FREQUENCY: its index = set bits below it
        lfe = (mask & 0x1 ? 1 : 0) + (mask & 0x2 ? 1 : 0) + (mask & 0x4 ? 1 : 0);
    }
    Log("WASAPI %s client=%p caller=%s share=%s tag=0x%X sub=%lu ch=%u mask=0x%lX rate=%lu bits=%u "
        "hr=0x%08lX -> %s",
        how, client, caller, shareMode ? "exclusive" : "shared", tag, sub, channels, mask, rate,
        bits, (unsigned long)hr, process ? "room on" : "left alone");
    if (FAILED(hr)) return;

    EnterCriticalSection(&g_spLock);
    if (!process) {
        // Not ours (CoreAudioToolbox and friends): keep it out of the table, but
        // drop any old record that a freed client left at this same address.
        WaDropStale(nullptr, client, nullptr, nullptr);
        LeaveCriticalSection(&g_spLock);
        return;
    }
    WaStream* w = nullptr;
    for (int i = 0; i < WA_MAX_STREAMS; ++i) {
        if (g_waStreams[i].client == client) { w = &g_waStreams[i]; break; }
    }
    if (!w) {
        for (int i = 0; i < WA_MAX_STREAMS; ++i) {
            if (!g_waStreams[i].client) { w = &g_waStreams[i]; break; }
        }
    }
    if (!w) {
        // Table full: reuse the record that has been idle the longest.
        w = &g_waStreams[0];
        for (int i = 1; i < WA_MAX_STREAMS; ++i) {
            if (g_waStreams[i].lastUsed < w->lastUsed) w = &g_waStreams[i];
        }
        Log("WASAPI stream table full, reusing the idlest record (client=%p)", w->client);
    }
    if (w->render) {
        for (int i = 0; i < SP_MAX_SLOTS; ++i) {
            if (g_spSlots[i].obj && g_spSlots[i].stream == w->render) SpFreeSlot(g_spSlots[i]);
        }
    }
    WaFreePitch(w);
    memset(w, 0, sizeof(*w));
    WaDropStale(w, client, nullptr, nullptr);
    w->client = client;
    w->lastUsed = GetTickCount64();
    w->process = process;
    w->channels = channels;
    w->rate = rate;
    w->lfe = lfe;
    // Stereo Media Foundation output gets the speed path (see WaStream).
    if (process && channels == 2 && g_waTableSource && g_waTableSource->Ready() && g_waGetBufferSize) {
        UINT32 size = 0;
        if (SUCCEEDED(g_waGetBufferSize(client, &size)) && size > 0 && size < 1u << 20) {
            w->bufFrames = size;
            w->fifoCap = size * 3 + 4096;
            w->scratch = (float*)calloc((size_t)size * 2, sizeof(float));
            w->fifo = (float*)calloc((size_t)w->fifoCap * 2, sizeof(float));
            w->resampler = new SincResampler();
            if (w->scratch && w->fifo) {
                w->resampler->InitShared(*g_waTableSource);
                w->ratio = WaWantedRatio();
                w->resampler->SetRatio(w->ratio);
                w->reverb = new SlowReverb(); // ~0.5 MB, set up when first needed
                w->virt = true;
            }
        }
        Log("WASAPI speed path %s client=%p buffer=%u frames", w->virt ? "on" : "unavailable", client,
            w->bufFrames);
    }
    if (process && channels <= 8 && !w->virt) {
        bool ok = true;
        for (int c = 0; c < channels; ++c) {
            w->pitchIn[c] = (float*)calloc(SP_MAX_FRAMES, sizeof(float));
            w->pitchOut[c] = (float*)calloc(SP_MAX_FRAMES, sizeof(float));
            if (!w->pitchIn[c] || !w->pitchOut[c]) ok = false;
        }
        if (ok) {
            w->stretch = new signalsmith::stretch::SignalsmithStretch<float>();
            w->stretch->presetDefault(channels, (float)rate, true);
        } else {
            WaFreePitch(w);
        }
    }
    LeaveCriticalSection(&g_spLock);

    if (process) {
        InterlockedExchange(&g_spWantedRate, (LONG)rate);
        if (channels == 2) {
            if (InterlockedCompareExchange(&g_spStereoTarget, 0, 0) < 2) {
                InterlockedExchange(&g_spStereoTarget, 2);
            }
            SetEvent(g_spPoolEvent);
        } else {
            SpRaisePoolTarget(channels + 4);
        }
    }
}

static HRESULT STDMETHODCALLTYPE WaHookInitialize(void* self, int shareMode, DWORD flags,
                                                  LONGLONG duration, LONGLONG periodicity,
                                                  const WAVEFORMATEX* format, const GUID* session) {
    char caller[48];
    SpCallerName(__builtin_return_address(0), caller, sizeof(caller));
    HRESULT hr = g_waOrigInitialize(self, shareMode, flags, duration, periodicity, format, session);
    WaRecord(self, caller, shareMode, format, hr, "Initialize");
    return hr;
}

static HRESULT STDMETHODCALLTYPE WaHookInitShared3(void* self, DWORD flags, UINT32 period,
                                                   const WAVEFORMATEX* format, const GUID* session) {
    char caller[48];
    SpCallerName(__builtin_return_address(0), caller, sizeof(caller));
    HRESULT hr = g_waOrigInitShared3(self, flags, period, format, session);
    WaRecord(self, caller, 0, format, hr, "InitializeSharedAudioStream");
    return hr;
}

static HRESULT STDMETHODCALLTYPE WaHookGetBuffer(void* self, UINT32 frames, BYTE** data) {
    for (int i = 0; i < WA_MAX_STREAMS; ++i) {
        WaStream* w = &g_waStreams[i];
        if (w->render != self || !w->virt) continue;
        if (!data) return E_POINTER;
        EnterCriticalSection(&g_spLock);
        HRESULT hr = S_OK;
        if (!w->virt || w->render != self || !w->scratch) {
            hr = g_waOrigGetBuffer(self, frames, data); // switched off meanwhile
        } else if (frames > w->bufFrames) {
            hr = AUDCLNT_E_BUFFER_TOO_LARGE;
        } else {
            w->data = (BYTE*)w->scratch;
            *data = w->data;
        }
        LeaveCriticalSection(&g_spLock);
        return hr;
    }
    HRESULT hr = g_waOrigGetBuffer(self, frames, data);
    if (SUCCEEDED(hr) && data) {
        for (int i = 0; i < WA_MAX_STREAMS; ++i) {
            if (g_waStreams[i].render == self) { g_waStreams[i].data = *data; break; }
        }
    }
    return hr;
}

// room (and, outside the speed path, the pitch shift) on one block of a
// Media Foundation stream, in place. Caller holds g_spLock.
static void WaProcess(WaStream* w, void* render, float* pcm, UINT32 frames, bool silent) {
    DenormalGuard denormals;
    const bool bypass = InterlockedCompareExchange(&g_bypassFlag, 0, 0) != 0;
    const bool roomOff = InterlockedCompareExchange(&g_roomOff, 0, 0) != 0;
    const LONG gen = InterlockedCompareExchange(&g_spGen, 0, 0);
    const ULONGLONG now = GetTickCount64();
    const int ch = w->channels;
    if (silent) memset(pcm, 0, (size_t)frames * ch * sizeof(float)); // the room tail may still ring

    // Pitch up/down with the engine's speed (it keeps pitch on its own).
    const float ratio = (float)InterlockedCompareExchange(&g_meRateMicro, 0, 0) / 1e6f;
    const bool wantShift = w->stretch && fabsf(ratio - 1.0f) > 1e-4f && !g_waShiftOff;
    if (wantShift != w->shifting) {
        if (wantShift) w->stretch->reset();
        w->shifting = wantShift;
        w->fadeIn = 480;
        Log("WASAPI pitch shift %s ratio=%.4f", wantShift ? "on" : "off", ratio);
    }
    if (w->shifting) {
        w->stretch->setTransposeFactor(ratio);
        for (UINT32 done = 0; done < frames;) {
            UINT32 n = frames - done;
            if (n > SP_MAX_FRAMES) n = SP_MAX_FRAMES;
            for (int c = 0; c < ch; ++c) {
                for (UINT32 i = 0; i < n; ++i) w->pitchIn[c][i] = pcm[(size_t)(done + i) * ch + c];
            }
            w->stretch->process(w->pitchIn, (int)n, w->pitchOut, (int)n);
            for (int c = 0; c < ch; ++c) {
                for (UINT32 i = 0; i < n; ++i) pcm[(size_t)(done + i) * ch + c] = w->pitchOut[c][i];
            }
            done += n;
        }
    }
    for (UINT32 i = 0; i < frames && w->fadeIn > 0; ++i, --w->fadeIn) {
        const float g = 1.0f - (float)w->fadeIn / 480.0f;
        for (int c = 0; c < ch; ++c) pcm[(size_t)i * ch + c] *= g;
    }
    int wet = 0;
    for (int c = 0; c < ch; ++c) {
        if (c == w->lfe) continue;
        void* key = (char*)render + c; // one slot per channel
        SpSlot* s = SpFindSlot(key);
        if (!s) {
            for (int i = 0; i < SP_MAX_SLOTS; ++i) {
                if (!g_spSlots[i].obj) { s = &g_spSlots[i]; break; }
            }
            if (!s) continue;
            memset(s, 0, sizeof(*s));
            s->obj = key;
            s->stream = render;
            s->kind = ch == 2 ? (c == 0 ? SP_KIND_LEFT : SP_KIND_RIGHT) : SP_KIND_MID;
        }
        s->lastSeen = now;
        for (UINT32 done = 0; done < frames;) {
            UINT32 n = frames - done;
            if (n > SP_MAX_FRAMES) n = SP_MAX_FRAMES;
            for (UINT32 i = 0; i < n; ++i) g_waChannel[i] = pcm[(size_t)(done + i) * ch + c];
            SpProcessSlot(*s, g_waChannel, n, bypass || roomOff, gen);
            for (UINT32 i = 0; i < n; ++i) pcm[(size_t)(done + i) * ch + c] = g_waChannel[i];
            done += n;
        }
        if (s->conv && s->mix > 0.0f) ++wet;
    }
    // Same mid/side width as normal songs on a stereo stream while room is on
    // (a multichannel bed is placed by Windows, so it is left alone).
    if (ch == 2) {
        const float rate = w->rate ? (float)w->rate : 48000.0f;
        // Effects run whenever the chain is not fully bypassed, room or not.
        const bool wetOn = !bypass && (wet > 0 || roomOff);
        const bool on = wetOn && InterlockedCompareExchange(&g_widthOff, 0, 0) == 0;
        // Spread / Pan / Clarity / Punch, same as normal songs.
        const int spreadMode = !wetOn || InterlockedCompareExchange(&g_spreadOff, 0, 0)
                                   ? SPREAD_OFF
                                   : (int)InterlockedCompareExchange(&g_outputKind, 0, 0);
        const bool panOn = wetOn && InterlockedCompareExchange(&g_panSharpOff, 0, 0) == 0;
        const bool clarityOn = wetOn && InterlockedCompareExchange(&g_clarityOff, 0, 0) == 0;
        const bool punchOn = wetOn && InterlockedCompareExchange(&g_punchOff, 0, 0) == 0;
        for (UINT32 i = 0; i < frames; ++i) {
            float* f = pcm + (size_t)i * 2;
            w->widener.Process(f[0], f[1], rate, on);
            w->spread.Process(f[0], f[1], rate, spreadMode);
            w->separate.Process(f[0], f[1], rate, panOn, clarityOn, punchOn);
        }
    }
    // Slowed + reverb below 1.0x, full at 0.85x (speed path only, stereo).
    if (w->reverb && ch == 2) {
        const float rate = w->rate ? (float)w->rate : 48000.0f;
        float target = 0.0f;
        if (w->virt && w->ratio < 1.0) {
            target = (float)((1.0 - w->ratio) / (1.0 - SP_REVERB_FULL_AT));
            if (target > 1.0f) target = 1.0f;
        }
        target = fmaxf(target, RoomReverbAmount());
        if (target > 0.0f) {
            w->reverbQuiet = 0;
            if (!w->reverbRunning || w->reverb->Rate() != rate) {
                w->reverb->Setup(rate); // fresh, silent room
                w->reverbRunning = true;
            }
        } else if (w->reverbRunning && w->reverbMix < 1e-4f) {
            // Let the tail die for ~3 s, then stop spending CPU on it.
            w->reverbQuiet += frames;
            if (w->reverbQuiet > (uint32_t)(3.0f * rate)) {
                w->reverbRunning = false;
                w->reverbMix = 0.0f;
            }
        }
        if (w->reverbRunning) {
            const float smooth = 1.0f - expf(-1.0f / (0.25f * rate));
            for (UINT32 i = 0; i < frames; ++i) {
                float* f = pcm + (size_t)i * 2;
                w->reverbMix += (target - w->reverbMix) * smooth;
                float wetL, wetR;
                w->reverb->Process(f[0], f[1], wetL, wetR);
                const float duck = 1.0f - SP_REVERB_DRY_DUCK * w->reverbMix;
                f[0] = f[0] * duck + wetL * SP_REVERB_WET * w->reverbMix;
                f[1] = f[1] * duck + wetR * SP_REVERB_WET * w->reverbMix;
            }
        }
    }

    // Look-ahead peak limiter at -0.1 dBFS, linked across channels (the room adds
    // level). Same limiter as the end of the normal chain (peak_limit.h).
    {
        const float rate = w->rate ? (float)w->rate : 48000.0f;
        for (UINT32 i = 0; i < frames; ++i) w->limiter.Process(pcm + (size_t)i * ch, ch, rate);
    }
    // Free slots of WASAPI streams that went away.
    for (int i = 0; i < SP_MAX_SLOTS; ++i) {
        SpSlot& s = g_spSlots[i];
        if (s.obj && s.stream != render && now - s.lastSeen > 10000) SpFreeSlot(s);
    }
    w->calls++;
    if (w->calls == 1 || (w->calls % 2000) == 0) {
        Log("WASAPI room client=%p calls=%u frames=%u ch=%d withRoom=%d bypass=%d gen=%ld",
            w->client, w->calls, frames, ch, wet, bypass ? 1 : 0, gen);
    }
}

// Speed path: move resampled frames into the real device buffer as far as it has
// room, running the room on the way. Caller holds g_spLock.
// Set while this thread is inside a real WASAPI call made by WaPump: Windows'
// own GetBuffer asks GetCurrentPadding internally, and that must not loop back
// into the pump (it deadlocked on AudioSes' internal lock).
static thread_local bool t_waInPump = false;

static void WaPump(WaStream* w) {
    if (t_waInPump) return;
    t_waInPump = true;
    struct Guard { ~Guard() { t_waInPump = false; } } guard;
    UINT32 padding = 0;
    if (FAILED(g_waOrigGetPadding(w->client, &padding))) return;
    // Fill the full device buffer: a 60 ms cushion stuttered, so up to 200 ms may play on after pause.
    UINT32 room = padding < w->bufFrames ? w->bufFrames - padding : 0;
    UINT32 k = room < w->fifoCount ? room : w->fifoCount;
    if (k == 0) return;
    BYTE* data = nullptr;
    if (FAILED(g_waOrigGetBuffer(w->render, k, &data)) || !data) return;
    float* out = (float*)data;
    memcpy(out, w->fifo + (size_t)w->fifoStart * 2, (size_t)k * 2 * sizeof(float));
    w->fifoStart += k;
    w->fifoCount -= k;
    if (w->fifoCount == 0) w->fifoStart = 0;
    WaProcess(w, w->render, out, k, false);
#ifdef SP_TEST_TAP
    SP_TEST_TAP(out, k, 2, w->rate);
#endif
    g_waOrigReleaseBuffer(w->render, k, 0);
    w->devWritten += k;
    w->srcAtDev = w->srcFed - (double)(SincResampler::HALF - 1) - (double)w->fifoCount * w->ratio;
}

// Speed path: the engine's view of how full "its" buffer is, in source frames.
static UINT32 WaFakePadding(WaStream* w, UINT32 realPadding) {
    double fake = ((double)realPadding + (double)w->fifoCount) * w->ratio;
    UINT32 p = (UINT32)ceil(fake);
    return p > w->bufFrames ? w->bufFrames : p;
}

static HRESULT STDMETHODCALLTYPE WaHookReleaseBuffer(void* self, UINT32 frames, DWORD flags) {
    WaStream* w = nullptr;
    for (int i = 0; i < WA_MAX_STREAMS; ++i) {
        if (g_waStreams[i].render == self) { w = &g_waStreams[i]; break; }
    }
    if (w && w->virt) {
        EnterCriticalSection(&g_spLock);
        if (w->render != self || !w->virt) {
            // The record changed under us (stream replaced): just pass through.
            LeaveCriticalSection(&g_spLock);
            return g_waOrigReleaseBuffer(self, frames, flags);
        }
        if (w->virt && w->data && frames) {
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            if (silent) memset(w->scratch, 0, (size_t)frames * 2 * sizeof(float));
            // Glide to the slider's ratio (60 ms time constant), like the normal path.
            const double target = WaWantedRatio();
            const double rate = w->rate ? (double)w->rate : 48000.0;
            w->ratio += (target - w->ratio) * (1.0 - exp(-(double)frames / (0.06 * rate)));
            if (fabs(target - w->ratio) < 1e-5) w->ratio = target;
            w->resampler->SetRatio(w->ratio);
            w->resampler->Process(w->scratch, frames, [w](const float* out, uint32_t n) {
                if (w->fifoStart + w->fifoCount + n > w->fifoCap && w->fifoStart > 0) {
                    memmove(w->fifo, w->fifo + (size_t)w->fifoStart * 2,
                            (size_t)w->fifoCount * 2 * sizeof(float));
                    w->fifoStart = 0;
                }
                uint32_t room = w->fifoCap - w->fifoStart - w->fifoCount;
                if (n > room) n = room; // cannot happen with the padding we report
                memcpy(w->fifo + (size_t)(w->fifoStart + w->fifoCount) * 2, out,
                       (size_t)n * 2 * sizeof(float));
                w->fifoCount += n;
            });
            w->srcFed += frames;
            WaPump(w);
            if (++w->virtCalls == 1 || (w->virtCalls % 2000) == 0) {
                Log("WASAPI speed path client=%p calls=%u in=%u ratio=%.4f fifo=%u devWritten=%llu",
                    w->client, w->virtCalls, frames, w->ratio, w->fifoCount,
                    (unsigned long long)w->devWritten);
            }
        }
        w->data = nullptr;
        w->lastUsed = GetTickCount64();
        LeaveCriticalSection(&g_spLock);
        return S_OK; // the engine's frames went through us, not to the device
    }
    if (w && w->process && w->data && frames) {
        EnterCriticalSection(&g_spLock);
        // Check again under the lock: another thread may have reused this record.
        if (w->render == self && w->process && !w->virt && w->data) {
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            WaProcess(w, self, (float*)w->data, frames, silent);
            if (silent) flags &= ~(DWORD)AUDCLNT_BUFFERFLAGS_SILENT;
            w->lastUsed = GetTickCount64();
        }
        LeaveCriticalSection(&g_spLock);
    }
#ifdef SP_TEST_TAP
    if (w && w->process && w->data && frames) SP_TEST_TAP((float*)w->data, frames, w->channels, w->rate);
#endif
    if (w) w->data = nullptr;
    return g_waOrigReleaseBuffer(self, frames, flags);
}

static HRESULT STDMETHODCALLTYPE WaHookGetPadding(void* self, UINT32* padding) {
    WaStream* w = nullptr;
    for (int i = 0; i < WA_MAX_STREAMS; ++i) {
        if (g_waStreams[i].client == self) { w = &g_waStreams[i]; break; }
    }
    if (!w || !w->virt || !padding || t_waInPump) return g_waOrigGetPadding(self, padding);
    EnterCriticalSection(&g_spLock);
    HRESULT hr = S_OK;
    if (w->virt && w->render && w->client == self) {
        WaPump(w);
        UINT32 real = 0;
        hr = g_waOrigGetPadding(self, &real);
        if (SUCCEEDED(hr)) *padding = WaFakePadding(w, real);
    } else {
        hr = g_waOrigGetPadding(self, padding);
    }
    LeaveCriticalSection(&g_spLock);
    return hr;
}

// Pause ring-out removed: MF calls Stop/Reset/Start on every song start, so it chopped playback (2026-11-23).
static HRESULT STDMETHODCALLTYPE WaHookReset(void* self) {
    HRESULT hr = g_waOrigReset(self);
    EnterCriticalSection(&g_spLock);
    for (int i = 0; i < WA_MAX_STREAMS; ++i) {
        WaStream* w = &g_waStreams[i];
        if (w->client != self || !w->virt) continue;
        // Seek / stop: the device position restarts at 0, so does ours.
        w->fifoStart = w->fifoCount = 0;
        w->resampler->Reset();
        w->srcFed = w->srcAtDev = w->lastSrcReported = 0.0;
        w->devWritten = 0;
        w->ratio = WaWantedRatio();
        w->resampler->SetRatio(w->ratio);
    }
    LeaveCriticalSection(&g_spLock);
    return hr;
}

static HRESULT STDMETHODCALLTYPE ClkHookGetPosition(void* self, UINT64* pos, UINT64* qpc) {
    HRESULT hr = g_clkOrigGetPosition(self, pos, qpc);
    if (FAILED(hr) || !pos) return hr;
    EnterCriticalSection(&g_spLock);
    for (int i = 0; i < WA_MAX_STREAMS; ++i) {
        WaStream* w = &g_waStreams[i];
        if (w->clock != self || !w->virt || !w->clockFreq || !w->rate) continue;
        // Device frames played -> source frames played.
        const double perFrame = (double)w->clockFreq / (double)w->rate;
        const double devFrames = (double)*pos / perFrame;
        double src = w->srcAtDev - ((double)w->devWritten - devFrames) * w->ratio;
        if (src < w->lastSrcReported) src = w->lastSrcReported; // never runs backwards
        if (src > w->srcFed) src = w->srcFed;
        if (src < 0.0) src = 0.0;
        w->lastSrcReported = src;
        *pos = (UINT64)(src * perFrame);
        break;
    }
    LeaveCriticalSection(&g_spLock);
    return hr;
}

static HRESULT STDMETHODCALLTYPE WaHookGetService(void* self, const IID& riid, void** out) {
    HRESULT hr = g_waOrigGetService(self, riid, out);
    if (SUCCEEDED(hr) && out && *out && IsEqualIID(riid, kSpIID_IAudioClock)) {
        void* clock = *out;
        void** vt = *(void***)clock; // IUnknown(0-2), GetFrequency(3), GetPosition(4)
        UINT64 freq = 0;
        ((ClkGetFrequencyFn)vt[3])(clock, &freq);
        EnterCriticalSection(&g_spLock);
        for (int i = 0; i < WA_MAX_STREAMS; ++i) {
            if (g_waStreams[i].client == self) {
                WaDropStale(&g_waStreams[i], nullptr, nullptr, clock);
                g_waStreams[i].clock = clock;
                g_waStreams[i].clockFreq = freq;
                break;
            }
        }
        LeaveCriticalSection(&g_spLock);
        if (InterlockedCompareExchange(&g_clkHooked, 1, 0) == 0) {
            MH_STATUS c = MH_CreateHook(vt[4], (LPVOID)ClkHookGetPosition, (LPVOID*)&g_clkOrigGetPosition);
            MH_STATUS e = c == MH_OK ? MH_EnableHook(vt[4]) : c;
            Log("WASAPI clock hook GetPosition %d/%d freq=%llu", c, e, (unsigned long long)freq);
        }
    }
    if (SUCCEEDED(hr) && out && *out && IsEqualIID(riid, kSpIID_IAudioRenderClient)) {
        void* render = *out;
        EnterCriticalSection(&g_spLock);
        WaStream* mine = nullptr;
        for (int i = 0; i < WA_MAX_STREAMS; ++i) {
            if (g_waStreams[i].client == self) { mine = &g_waStreams[i]; break; }
        }
        // A render client at an address an old record still holds: that record is dead.
        WaDropStale(mine, nullptr, render, nullptr);
        if (mine) mine->render = render;
        LeaveCriticalSection(&g_spLock);
        if (InterlockedCompareExchange(&g_waRenderHooked, 1, 0) == 0) {
            void** vt = *(void***)render; // IUnknown(0-2), GetBuffer(3), ReleaseBuffer(4)
            MH_STATUS c1 = MH_CreateHook(vt[3], (LPVOID)WaHookGetBuffer, (LPVOID*)&g_waOrigGetBuffer);
            MH_STATUS e1 = c1 == MH_OK ? MH_EnableHook(vt[3]) : c1;
            MH_STATUS c2 = MH_CreateHook(vt[4], (LPVOID)WaHookReleaseBuffer, (LPVOID*)&g_waOrigReleaseBuffer);
            MH_STATUS e2 = c2 == MH_OK ? MH_EnableHook(vt[4]) : c2;
            Log("WASAPI render hooks GetBuffer %d/%d ReleaseBuffer %d/%d", c1, e1, c2, e2);
        }
    }
    return hr;
}

static void WaInstall(IMMDevice* device) {
    IAudioClient* client = nullptr;
    HRESULT hr = device->Activate(kSpIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&client);
    if (FAILED(hr) || !client) {
        Log("WASAPI install: no IAudioClient hr=0x%08lX", (unsigned long)hr);
        return;
    }
    void** vt = *(void***)client;
    MH_STATUS c1 = MH_CreateHook(vt[3], (LPVOID)WaHookInitialize, (LPVOID*)&g_waOrigInitialize);
    MH_STATUS e1 = c1 == MH_OK ? MH_EnableHook(vt[3]) : c1;
    MH_STATUS c2 = MH_CreateHook(vt[14], (LPVOID)WaHookGetService, (LPVOID*)&g_waOrigGetService);
    MH_STATUS e2 = c2 == MH_OK ? MH_EnableHook(vt[14]) : c2;
    // IAudioClient: GetBufferSize(4), GetCurrentPadding(6), Reset(12)
    g_waGetBufferSize = (WaGetBufferSizeFn)vt[4];
    MH_STATUS c4 = MH_CreateHook(vt[6], (LPVOID)WaHookGetPadding, (LPVOID*)&g_waOrigGetPadding);
    MH_STATUS e4 = c4 == MH_OK ? MH_EnableHook(vt[6]) : c4;
    MH_STATUS c5 = MH_CreateHook(vt[12], (LPVOID)WaHookReset, (LPVOID*)&g_waOrigReset);
    MH_STATUS e5 = c5 == MH_OK ? MH_EnableHook(vt[12]) : c5;
    Log("WASAPI install: GetCurrentPadding %d/%d Reset %d/%d", c4, e4, c5, e5);
    MH_STATUS c3 = MH_UNKNOWN, e3 = MH_UNKNOWN;
    void* client3 = nullptr;
    if (SUCCEEDED(client->QueryInterface(kSpIID_IAudioClient3, &client3)) && client3) {
        void** vt3 = *(void***)client3; // ... IAudioClient3::InitializeSharedAudioStream(20)
        c3 = MH_CreateHook(vt3[20], (LPVOID)WaHookInitShared3, (LPVOID*)&g_waOrigInitShared3);
        e3 = c3 == MH_OK ? MH_EnableHook(vt3[20]) : c3;
        ((IUnknown*)client3)->Release();
    }
    Log("WASAPI install: Initialize %d/%d GetService %d/%d InitializeSharedAudioStream %d/%d",
        c1, e1, c2, e2, c3, e3);
    client->Release();
}

static void SpLogModule(const char* what, void* address) {
    char name[64];
    name[0] = 0;
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)address, &module) && module) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(module, path, MAX_PATH);
        const wchar_t* base = wcsrchr(path, L'\\');
        WideCharToMultiByte(CP_UTF8, 0, base ? base + 1 : path, -1, name, sizeof(name), nullptr, nullptr);
    }
    Log("SPATIAL %s at %p in %s", what, address, name[0] ? name : "?");
}

// ---- Speed on Atmos: Media Foundation playback rate ---------------------------
// Atmos songs play through an IMFMediaEngine, not the AVCF player the modes DLL
// drives. The engine is kept at 1x (see MeHookSetPlaybackRate): stereo output
// gets its speed from the WASAPI speed path instead. Multichannel output (no
// speed path) therefore plays at 1x whatever the slider says; the per-stream
// pitch shift in WaProcess would only engage if the engine ever ran at another
// rate. The hooks below only record the engine's rate, on Apple Music's own
// thread, so no engine pointer is ever kept around (no use-after-free risk).

typedef double (STDMETHODCALLTYPE* MeGetTimeFn)(void* self);
typedef BOOL (STDMETHODCALLTYPE* MeIsPausedFn)(void* self);
typedef double (STDMETHODCALLTYPE* MeGetRateFn)(void* self);
typedef HRESULT (STDMETHODCALLTYPE* MeSetRateFn)(void* self, double rate);
static MeGetTimeFn g_meOrigGetCurrentTime = nullptr;
static MeIsPausedFn g_meOrigIsPaused = nullptr;
static MeGetRateFn g_meOrigGetPlaybackRate = nullptr;
static MeSetRateFn g_meOrigSetPlaybackRate = nullptr;

struct MeEngine {
    void* engine;
    double applied;      // last slider value set on this engine
    ULONGLONG lastApply; // when it was last set
    ULONGLONG lastCheck; // when its rate was last read
    int tries;           // sets of the current value (max 3)
};
static MeEngine g_meEngines[8];
static CRITICAL_SECTION g_meLock;
static volatile LONG g_meSeenGetTime = 0, g_meSeenIsPaused = 0;

static const double ME_TOLERANCE = 1e-4;

// The engine stays at its normal rate: speed is done by the stereo speed path
// (resampling between the engine and the device, see WaStream). Letting the
// engine change speed itself uses Windows' time-stretch, which measured 26 dB
// tone purity vs 81 dB at 1x (it sounded "low quality"). This only records the
// rate the engine runs at, which still drives the pitch shift for any
// non-stereo stream that is not on the speed path.
static void MeMaybeApply(void* engine) {
    const ULONGLONG now = GetTickCount64();
    EnterCriticalSection(&g_meLock);
    MeEngine* e = nullptr;
    for (int i = 0; i < 8; ++i) {
        if (g_meEngines[i].engine == engine) { e = &g_meEngines[i]; break; }
    }
    if (!e) {
        int oldest = 0;
        for (int i = 1; i < 8; ++i) {
            if (g_meEngines[i].lastCheck < g_meEngines[oldest].lastCheck) oldest = i;
        }
        e = &g_meEngines[oldest];
        memset(e, 0, sizeof(*e));
        e->engine = engine;
        e->applied = -1.0;
        Log("MEDIAENGINE seen engine=%p", engine);
    }
    const bool due = now - e->lastCheck >= 250;
    if (due) e->lastCheck = now;
    LeaveCriticalSection(&g_meLock);
    if (!due) return;
    const double rate = g_meOrigGetPlaybackRate(engine);
    if (rate <= 0.0) return;
    InterlockedExchange(&g_meRateMicro, (LONG)(rate * 1e6 + 0.5));
    if (fabs(rate - e->applied) > 1e-6) {
        Log("MEDIAENGINE engine=%p plays at %.4f", engine, rate);
        e->applied = rate;
    }
}

static double STDMETHODCALLTYPE MeHookGetCurrentTime(void* self) {
    if (InterlockedExchange(&g_meSeenGetTime, 1) == 0) Log("MEDIAENGINE GetCurrentTime called");
    MeMaybeApply(self);
    return g_meOrigGetCurrentTime(self);
}

static BOOL STDMETHODCALLTYPE MeHookIsPaused(void* self) {
    if (InterlockedExchange(&g_meSeenIsPaused, 1) == 0) Log("MEDIAENGINE IsPaused called");
    MeMaybeApply(self);
    return g_meOrigIsPaused(self);
}

static HRESULT STDMETHODCALLTYPE MeHookSetPlaybackRate(void* self, double rate) {
    // Keep the engine at 1x: the speed path does the slowing. Apple Music forwards
    // the AVCF player rate here (the modes DLL sets it to the slider ratio so the
    // song timeline matches), and passing it on slowed the song twice, partly with
    // Windows' low-quality time-stretch (heard as warble).
    if (rate > 0.0) rate = 1.0;
    // Apple Music re-sends the current rate after each stream restart; a repeat
    // would restart the stream again, so skip it.
    const double current = g_meOrigGetPlaybackRate(self);
    if (rate > 0.0 && fabs(current - rate) <= ME_TOLERANCE) return S_OK;
    HRESULT hr = g_meOrigSetPlaybackRate(self, rate);
    if (SUCCEEDED(hr) && rate > 0.0) InterlockedExchange(&g_meRateMicro, (LONG)(rate * 1e6 + 0.5));
    Log("MEDIAENGINE app SetPlaybackRate %.6f -> %.6f hr=0x%08lX", current, rate, (unsigned long)hr);
    return hr;
}

// Minimal callback; the engine insists on one.
class MeNotify : public IMFMediaEngineNotify {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *out = static_cast<IMFMediaEngineNotify*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP EventNotify(DWORD, DWORD_PTR, DWORD) override { return S_OK; }
};
static MeNotify g_meNotify;

static void MeInstall() {
    InitializeCriticalSection(&g_meLock);
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    IMFMediaEngineClassFactory* factory = nullptr;
    IMFAttributes* attrs = nullptr;
    IMFMediaEngine* engine = nullptr;
    if (SUCCEEDED(hr)) hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
                                             IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attrs, 1);
    if (SUCCEEDED(hr)) hr = attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, &g_meNotify);
    if (SUCCEEDED(hr)) hr = factory->CreateInstance(MF_MEDIA_ENGINE_AUDIOONLY, attrs, &engine);
    if (SUCCEEDED(hr) && engine) {
        void** vt = *(void***)engine;
        // IMFMediaEngine: IsPaused(20), GetPlaybackRate(23), SetPlaybackRate(24), GetCurrentTime(16)
        g_meOrigGetPlaybackRate = (MeGetRateFn)vt[23];
        SpLogModule("media engine code", vt[16]);
        MH_STATUS c1 = MH_CreateHook(vt[16], (LPVOID)MeHookGetCurrentTime, (LPVOID*)&g_meOrigGetCurrentTime);
        MH_STATUS e1 = c1 == MH_OK ? MH_EnableHook(vt[16]) : c1;
        MH_STATUS c2 = MH_CreateHook(vt[20], (LPVOID)MeHookIsPaused, (LPVOID*)&g_meOrigIsPaused);
        MH_STATUS e2 = c2 == MH_OK ? MH_EnableHook(vt[20]) : c2;
        MH_STATUS c3 = MH_CreateHook(vt[24], (LPVOID)MeHookSetPlaybackRate, (LPVOID*)&g_meOrigSetPlaybackRate);
        MH_STATUS e3 = c3 == MH_OK ? MH_EnableHook(vt[24]) : c3;
        Log("MEDIAENGINE hooks GetCurrentTime %d/%d IsPaused %d/%d SetPlaybackRate %d/%d",
            c1, e1, c2, e2, c3, e3);
        engine->Shutdown();
        engine->Release();
    } else {
        Log("MEDIAENGINE install failed hr=0x%08lX", (unsigned long)hr);
    }
    if (attrs) attrs->Release();
    if (factory) factory->Release();
}


// Opens (never starts) one tiny stream of our own just to reach the stream and
// object code, and hooks it. Streams that already exist, or that are created by a
// path we do not see, then still pass through Begin/GetBuffer/End.
static void SpHookViaThrowawayStream(ISpatialAudioClient* spatial) {
    WAVEFORMATEX fmt = {};
    fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    fmt.nChannels = 1;
    fmt.nSamplesPerSec = 48000;
    fmt.wBitsPerSample = 32;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = 48000 * 4;
    IAudioFormatEnumerator* formats = nullptr;
    WAVEFORMATEX* supported = nullptr;
    if (SUCCEEDED(spatial->GetSupportedAudioObjectFormatEnumerator(&formats)) && formats) {
        if (SUCCEEDED(formats->GetFormat(0, &supported)) && supported) {
            fmt = *supported;
            fmt.cbSize = 0;
        }
        formats->Release();
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    SpatialAudioObjectRenderStreamActivationParams p = {};
    p.ObjectFormat = &fmt;
    p.StaticObjectTypeMask = AudioObjectType_FrontLeft;
    p.MinDynamicObjectCount = 0;
    p.MaxDynamicObjectCount = 0;
    p.Category = AudioCategory_Other;
    p.EventHandle = event;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(p);
    pv.blob.pBlobData = (BYTE*)&p;
    ISpatialAudioObjectRenderStream* stream = nullptr;
    HRESULT hr = spatial->ActivateSpatialAudioStream(&pv, kSpIID_ISpatialAudioObjectRenderStream,
                                                     (void**)&stream);
    if (SUCCEEDED(hr) && stream) {
        SpLogModule("stream code", (*(void***)stream)[8]);
        SpHookStreamVtable(stream, false);
        ISpatialAudioObject* object = nullptr;
        if (SUCCEEDED(stream->ActivateSpatialAudioObject(AudioObjectType_FrontLeft, &object)) && object) {
            SpLogModule("object code", (*(void***)object)[3]);
            SpHookObjectVtable(object, 0);
            object->Release();
        }
        stream->Release();
    } else {
        Log("SPATIAL throwaway stream failed hr=0x%08lX", (unsigned long)hr);
    }
    if (event) CloseHandle(event);
}

// Runs on its own thread with its own COM apartment. Needs MH_Initialize first.
static DWORD WINAPI InstallSpatialChain(LPVOID) {
    InitializeCriticalSection(&g_spLock);
    InitializeCriticalSection(&g_spHookLock);
    InitializeCriticalSection(&g_spPoolLock);
    g_spPoolEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE pool = CreateThread(nullptr, 0, SpPoolThread, nullptr, 0, nullptr);
    if (pool) CloseHandle(pool);

    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    HRESULT hr = CoCreateInstance(kSpCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kSpIID_IMMDeviceEnumerator, (void**)&enumerator);
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        Log("SPATIAL install: no default render device hr=0x%08lX", (unsigned long)hr);
        if (enumerator) enumerator->Release();
        if (SUCCEEDED(co)) CoUninitialize();
        return 0;
    }

    ISpatialAudioClient* spatial = nullptr;
    hr = device->Activate(kSpIID_ISpatialAudioClient, CLSCTX_ALL, nullptr, (void**)&spatial);
    if (SUCCEEDED(hr) && spatial) {
        SpHookViaThrowawayStream(spatial);
        void* activate = (*(void***)spatial)[10]; // IUnknown(3) + 7 methods before it
        SpLogModule("client code", activate);
        MH_STATUS c = MH_CreateHook(activate, (LPVOID)SpHookActivateStream,
                                    (LPVOID*)&g_spOrigActivateStream);
        MH_STATUS e = c == MH_OK ? MH_EnableHook(activate) : c;
        HRESULT available =
            spatial->IsSpatialAudioStreamAvailable(kSpIID_ISpatialAudioObjectRenderStream, nullptr);
        Log("SPATIAL install: stream hook %d/%d, spatial sound on this device=%s (hr=0x%08lX)",
            c, e, available == S_OK ? "yes" : "no", (unsigned long)available);
        spatial->Release();
    } else {
        Log("SPATIAL install: no spatial audio client hr=0x%08lX", (unsigned long)hr);
    }
    WaInstall(device);
    MeInstall();
    device->Release();
    enumerator->Release();
    // The apartment stays alive so the hooked objects are never torn down under us.
    return 0;
}
