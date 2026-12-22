// Spread: makes far-left and far-right sound further
// apart instead of only louder. Runs after the width boost, on the room side.
// Live switch: assets\modes\no_spread.flag = off (loader "Spread" switch).
//
// Rules the user set: keep the frequency response and the sound signature.
//  * Only the side (the part that differs between L and R) above ~200 Hz is
//    touched. Centre content (vocal, kick, bass) passes bit-for-bit unchanged.
//  * Every added part is level matched over the whole band, so tone stays put;
//    the measured 1/3-octave change on panned noise is checked by spread_test.
//
// The output device picks the method (checked every 2 s by the watcher):
//  * Headphones: a few short, quiet early
//    reflections of the side, with DIFFERENT timings in each ear. Panned
//    sounds get a small "room around them" on their side, which pulls them out
//    of the ear and further to the side. No reverb tail.
//  * Speakers: gentle crosstalk cancellation on the side only.
//    The right speaker also reaches the left ear about a quarter millisecond
//    later; each speaker plays a faint, timed copy that cancels that leak, so
//    hard-panned sounds can sit past the speaker edges. Works best centred.
#pragma once
#include <math.h>
#include <string.h>
#include <windows.h>
#include "dsp_util.h"
#include <mmdeviceapi.h>
#include <propsys.h>

enum SpreadMode { SPREAD_OFF = 0, SPREAD_HEADPHONES = 1, SPREAD_SPEAKERS = 2 };

static const float SPREAD_SIDE_HZ = 200.0f;  // side below this is left alone
static const float SPREAD_SHADE_HZ = 5500.0f; // added parts roll off above this
// Headphones: early reflections per ear (ms, gain). Alternating signs keep the
// average added level small and the combs fine-grained (no audible notches).
static const float SPREAD_HP_MS_L[4] = {4.3f, 7.9f, 12.7f, 19.1f};
static const float SPREAD_HP_MS_R[4] = {5.1f, 9.4f, 11.3f, 17.6f};
static const float SPREAD_HP_GAIN[4] = {0.29f, -0.22f, 0.17f, -0.13f}; // x1.3 (chain 58)
// Speakers: crosstalk path (ms) and how much of it is cancelled.
static const float SPREAD_SP_MS = 0.25f;
static const float SPREAD_SP_AMOUNT = 0.45f; // chain 58, was 0.35

static volatile LONG g_spreadOff = 0;               // no_spread.flag present
static volatile LONG g_outputKind = SPREAD_HEADPHONES; // set by the watcher

struct SpreadDelay { // power-of-two ring of the side signal
    float buf[16384]; // 19.1 ms at 384 kHz fits
    unsigned pos;
    inline void Push(float v) { buf[pos++ & 16383] = v; }
    inline float Ago(int n) const { return buf[(pos - 1 - (unsigned)n) & 16383]; }
};

// Plain data: zeroed is valid, Setup runs on the first sample.
struct SpreadProcessor {
    float rate;
    float b0, b1, b2, a1, a2, x1, x2, y1, y2; // side high-pass
    float shade;                              // one-pole low-pass coefficient
    float lpL, lpR, lpS;
    int tapL[4], tapR[4], tapS;
    float rampStep;
    float hp, sp; // 0..1 amounts of each method
    SpreadDelay ring;

    void Setup(float sampleRate) {
        rate = sampleRate;
        const float w0 = 2.0f * 3.14159265f * SPREAD_SIDE_HZ / sampleRate;
        const float c = cosf(w0);
        const float alpha = sinf(w0) / (2.0f * 0.70710678f);
        const float a0 = 1.0f + alpha;
        b0 = (1.0f + c) * 0.5f / a0;
        b1 = -(1.0f + c) / a0;
        b2 = b0;
        a1 = -2.0f * c / a0;
        a2 = (1.0f - alpha) / a0;
        x1 = x2 = y1 = y2 = 0.0f;
        shade = 1.0f - expf(-2.0f * 3.14159265f * SPREAD_SHADE_HZ / sampleRate);
        lpL = lpR = lpS = 0.0f;
        for (int i = 0; i < 4; ++i) {
            tapL[i] = (int)(SPREAD_HP_MS_L[i] * 0.001f * sampleRate + 0.5f);
            tapR[i] = (int)(SPREAD_HP_MS_R[i] * 0.001f * sampleRate + 0.5f);
        }
        tapS = (int)(SPREAD_SP_MS * 0.001f * sampleRate + 0.5f);
        if (tapS < 1) tapS = 1;
        rampStep = 1.0f / (0.2f * sampleRate);
        memset(ring.buf, 0, sizeof(ring.buf));
        ring.pos = 0;
    }

    inline void Process(float& l, float& r, float sampleRate, int mode) {
        if (!(sampleRate > 0.0f)) sampleRate = 48000.0f;
        if (sampleRate != rate) Setup(sampleRate);

        Toward(hp, mode == SPREAD_HEADPHONES ? 1.0f : 0.0f, rampStep);
        Toward(sp, mode == SPREAD_SPEAKERS ? 1.0f : 0.0f, rampStep);

        const float s = 0.5f * (l - r);
        float h = b0 * s + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        if (fabsf(h) < 1e-20f) h = 0.0f;
        x2 = x1; x1 = s; y2 = y1; y1 = h;
        ring.Push(h);

        if (hp <= 0.0f && sp <= 0.0f) return; // off: untouched

        // Each added part has the same average power as (gain^2 * side), so
        // the side above 200 Hz is scaled down by that to keep the level.
        float addL = 0.0f, addR = 0.0f, power = 0.0f;
        if (hp > 0.0f) {
            float eL = 0.0f, eR = 0.0f;
            for (int i = 0; i < 4; ++i) {
                eL += SPREAD_HP_GAIN[i] * ring.Ago(tapL[i]);
                eR += SPREAD_HP_GAIN[i] * ring.Ago(tapR[i]);
                power += SPREAD_HP_GAIN[i] * SPREAD_HP_GAIN[i] * hp * hp;
            }
            lpL += (eL - lpL) * shade;
            lpR += (eR - lpR) * shade;
            addL += hp * lpL;
            addR -= hp * lpR; // side: right gets the opposite sign
        }
        if (sp > 0.0f) {
            float x = ring.Ago(tapS);
            lpS += (x - lpS) * shade;
            const float k = SPREAD_SP_AMOUNT * sp;
            addL += k * lpS;
            addR -= k * lpS;
            power += k * k;
        }
        const float keep = 1.0f / sqrtf(1.0f + power) - 1.0f; // < 0: trims the high side
        l += keep * h + addL;
        r -= keep * h;
        r += addR;
    }
};

// Which kind of device is Windows' default output right now?
// Only a device that says it is speakers (form factor 1, and nothing like
// "headphone" in its name) gets the speaker method: crosstalk cancellation is
// wrong on headphones, while the headphone method is harmless on speakers. Many
// USB DACs and dongles report "speakers", so their name is checked too.
static const CLSID kSprCLSID_MMDeviceEnumerator =
    {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const IID kSprIID_IMMDeviceEnumerator =
    {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const PROPERTYKEY kSprPKEY_FriendlyName =
    {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
static const PROPERTYKEY kSprPKEY_FormFactor =
    {{0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0};

static int DetectOutputKind(wchar_t* name, int nameLen) {
    if (name && nameLen > 0) name[0] = 0;
    int kind = -1;
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IPropertyStore* store = nullptr;
    if (FAILED(CoCreateInstance(kSprCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                kSprIID_IMMDeviceEnumerator, (void**)&en)) || !en)
        return -1;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev &&
        SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
        kind = SPREAD_HEADPHONES;
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(store->GetValue(kSprPKEY_FormFactor, &v)) && v.vt == VT_UI4 &&
            v.ulVal == 1) // Speakers
            kind = SPREAD_SPEAKERS;
        PropVariantClear(&v);
        PropVariantInit(&v);
        if (SUCCEEDED(store->GetValue(kSprPKEY_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) {
            if (name) lstrcpynW(name, v.pwszVal, nameLen);
            wchar_t lower[256];
            lstrcpynW(lower, v.pwszVal, 256);
            CharLowerW(lower);
            static const wchar_t* const kHeadphoneWords[] = {
                L"headphone", L"headset", L"earphone", L"earbud", L"buds", L"airpods", L"iem"};
            for (const wchar_t* word : kHeadphoneWords) {
                if (wcsstr(lower, word)) { kind = SPREAD_HEADPHONES; break; }
            }
        }
        PropVariantClear(&v);
    }
    if (store) store->Release();
    if (dev) dev->Release();
    en->Release();
    return kind;
}
