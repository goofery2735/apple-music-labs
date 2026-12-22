// Stereo width for the room output. Follows the loader's Width switch
// (assets\modes\no_width.flag = off, live, 100 ms fade).
//
// Mid/side edge boost: the part both speakers share (mid: vocal, kick, bass,
// snare) is left alone, the part that differs between them (side: panned
// instruments) is raised by 45 %. No EQ or delay. The user hears it as "the
// edges get louder" and likes it.
//  * Bass stays centred: only side content above ~150 Hz is raised.
//  * Wide-song guard: songs that are already very wide get less or no boost,
//    which caps the level lift near +1 dB.
//  * The centre is never turned down: lowering the whole mix 1.5 dB to
//    level-match pulled the vocal/kick back and sounded hollow.
//
// Tried and dropped: a "wider room" that decorrelated the room
// IR's late tail between left and right. Measured on minimal_v127_48000: all
// energy after the IR's main peak (+2 ms) is only 0.2 % (-27 dB) of the room,
// so the room is essentially an instant tone filter with no tail to widen; the
// change would be inaudible. (The IR's main peak sits ~32 ms in, not at sample
// 0: anything keyed to the first non-silent sample lands before the direct
// sound.)
#pragma once
#include <math.h>
#include <windows.h>

static const float WIDTH_EXTRA = 0.45f;       // side above the crossover x1.45 (chain 58 tried x1.65: sides as loud as the vocal)
static const float WIDTH_BASS_HZ = 150.0f;    // below this the side is untouched
static const float WIDTH_GUARD_START = 0.35f; // side/mid power where the guard starts backing off
static const float WIDTH_GUARD_END = 0.70f;   // ... and where it reaches no extra width

static volatile LONG g_widthOff = 0; // set by the watcher from no_width.flag

// Plain data: a zeroed struct is valid (it sets itself up on the first sample).
struct StereoWidener {
    float rate;
    float b0, b1, b2, a1, a2; // side high-pass
    float x1, x2, y1, y2;
    float fast, rampStep;
    float pmFast, phFast;                  // guard: mid and high-side power, ~0.3 s
    float amount; // 0..1 on/off ramp
    float extra;  // side boost in use right now

    void Setup(float sampleRate) {
        rate = sampleRate;
        const float w0 = 2.0f * 3.14159265f * WIDTH_BASS_HZ / sampleRate;
        const float c = cosf(w0);
        const float alpha = sinf(w0) / (2.0f * 0.70710678f); // Butterworth
        const float a0 = 1.0f + alpha;
        b0 = (1.0f + c) * 0.5f / a0;
        b1 = -(1.0f + c) / a0;
        b2 = b0;
        a1 = -2.0f * c / a0;
        a2 = (1.0f - alpha) / a0;
        x1 = x2 = y1 = y2 = 0.0f;
        fast = 1.0f - expf(-1.0f / (0.3f * sampleRate));
        rampStep = 1.0f / (0.1f * sampleRate);
    }

    inline void Process(float& l, float& r, float sampleRate, bool on) {
        if (!(sampleRate > 0.0f)) sampleRate = 48000.0f;
        if (sampleRate != rate) Setup(sampleRate);

        const float target = on ? 1.0f : 0.0f;
        if (amount < target) {
            amount += rampStep;
            if (amount > target) amount = target;
        } else if (amount > target) {
            amount -= rampStep;
            if (amount < target) amount = target;
        }

        const float m = 0.5f * (l + r);
        const float s = 0.5f * (l - r);
        float h = b0 * s + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        if (fabsf(h) < 1e-20f) h = 0.0f; // no denormals in silence
        x2 = x1;
        x1 = s;
        y2 = y1;
        y1 = h;

        pmFast += (m * m - pmFast) * fast;
        phFast += (h * h - phFast) * fast;
        float guard = 1.0f;
        if (pmFast + phFast > 1e-10f) {
            const float ratio = phFast / (pmFast + 1e-12f);
            guard = (WIDTH_GUARD_END - ratio) / (WIDTH_GUARD_END - WIDTH_GUARD_START);
            if (guard > 1.0f) guard = 1.0f;
            if (guard < 0.0f) guard = 0.0f;
        }
        extra += (WIDTH_EXTRA * guard * amount - extra) * fast;

        if (amount <= 0.0f && extra < 1e-6f) return; // fully off: untouched

        // Centre (m) stays at unity; only the side above the crossover grows.
        const float s2 = s + extra * h;
        l = m + s2;
        r = m - s2;
    }
};
