// Look-ahead peak limiter at the end of the chain: a 1 ms follower let hit onsets clip (2052 clipped samples measured).
//
// The output is delayed by a fixed 64 samples so the gain can come down before
// a peak arrives instead of after it. Nothing is ever turned up: the gain is 1
// unless a sample would pass the ceiling, then it dips just enough and comes
// back over ~50 ms. With `active` false (fully bypassed, no reverb) the gain is
// forced to 1, so bypass stays bit-exact dry, only 64 samples later.
#pragma once
#include <math.h>
#include <string.h>

struct PeakLimiter {
    static const int LOOK = 64;            // ~1.45 ms at 44.1 kHz
    float ceiling = 0.98855309f;           // -0.1 dBFS
    float bufL[LOOK] = {}, bufR[LOOK] = {};
    float need[LOOK] = {};                 // gain each queued sample needs
    int pos = 0;
    float gain = 1.0f;
    float rate = 0.0f, attackStep = 0.0f, releaseCoeff = 0.0f;

    PeakLimiter() { Reset(); }

    void Reset() {
        memset(bufL, 0, sizeof(bufL));
        memset(bufR, 0, sizeof(bufR));
        for (int i = 0; i < LOOK; ++i) need[i] = 1.0f;
        pos = 0;
        gain = 1.0f;
    }

    // Returns true when this sample had to be turned down.
    inline bool Process(float& l, float& r, float sampleRate, bool active) {
        if (sampleRate != rate) {
            rate = sampleRate > 0.0f ? sampleRate : 48000.0f;
            attackStep = 1.0f / (float)LOOK;  // full dip spread over the look-ahead
            releaseCoeff = 1.0f - expf(-1.0f / (0.050f * rate));
        }
        const float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
        const float inNeed = (active && a > ceiling) ? ceiling / a : 1.0f;

        const float outL = bufL[pos], outR = bufR[pos];
        const float leavingNeed = need[pos];
        bufL[pos] = l;
        bufR[pos] = r;
        need[pos] = inNeed;
        pos = (pos + 1) % LOOK;

        // Lowest gain any sample still in the window, or the one leaving, needs.
        float target = leavingNeed;
        for (int i = 0; i < LOOK; ++i)
            if (need[i] < target) target = need[i];

        if (!active) {
            gain = 1.0f;
        } else if (target < gain) {
            // Glide down fast enough to be there when the peak leaves the buffer.
            float step = (gain - target) * attackStep * 4.0f;
            if (step < 1e-6f) step = gain - target;
            gain -= step;
            if (gain < target) gain = target;
        } else {
            // Release on the dip itself (1 - gain): plain gain steps get stuck just
            // under 1.0 by float rounding and never fully let go.
            float cut = 1.0f - gain, cutTarget = 1.0f - target;
            cut += (cutTarget - cut) * releaseCoeff;
            if (cut < 1e-3f) cut = 0.0f; // within 0.01 dB: snap back to untouched
            gain = 1.0f - cut;
        }

        if (!active) { l = outL; r = outR; return false; } // bypass: bit-exact
        l = outL * gain;
        r = outR * gain;
        bool hit = gain < 1.0f;
        // Safety net: the glide can be a hair late on a sudden huge jump.
        if (l > ceiling) { l = ceiling; hit = true; } else if (l < -ceiling) { l = -ceiling; hit = true; }
        if (r > ceiling) { r = ceiling; hit = true; } else if (r < -ceiling) { r = -ceiling; hit = true; }
        return hit;
    }
};

// The same limiter for interleaved multichannel blocks (the Atmos / WASAPI path),
// linked across channels so the image does not shift. Always active. Safe to use
// from zeroed memory: the first call resets it.
struct MultiPeakLimiter {
    static const int LOOK = 64;
    static const int MAX_CH = 16;
    float ceiling = 0.98855309f;           // -0.1 dBFS
    float buf[LOOK][MAX_CH] = {};
    float need[LOOK] = {};
    int pos = 0;
    float gain = 1.0f;
    float rate = 0.0f, releaseCoeff = 0.0f;

    MultiPeakLimiter() { Reset(); }

    void Reset() {
        memset(buf, 0, sizeof(buf));
        for (int i = 0; i < LOOK; ++i) need[i] = 1.0f;
        pos = 0;
        gain = 1.0f;
        ceiling = 0.98855309f;
    }

    // One frame of `ch` samples, in place. Returns true when it was turned down.
    inline bool Process(float* f, int ch, float sampleRate) {
        if (ch > MAX_CH) ch = MAX_CH;
        if (sampleRate != rate) {
            if (rate == 0.0f) Reset();
            rate = sampleRate > 0.0f ? sampleRate : 48000.0f;
            releaseCoeff = 1.0f - expf(-1.0f / (0.050f * rate));
        }
        float a = 0.0f;
        for (int c = 0; c < ch; ++c) if (fabsf(f[c]) > a) a = fabsf(f[c]);
        const float inNeed = a > ceiling ? ceiling / a : 1.0f;

        const float leavingNeed = need[pos];
        for (int c = 0; c < ch; ++c) {
            const float x = f[c];
            f[c] = buf[pos][c];
            buf[pos][c] = x;
        }
        need[pos] = inNeed;
        pos = (pos + 1) % LOOK;

        float target = leavingNeed;
        for (int i = 0; i < LOOK; ++i)
            if (need[i] < target) target = need[i];

        if (target < gain) {
            float step = (gain - target) * (4.0f / (float)LOOK);
            if (step < 1e-6f) step = gain - target;
            gain -= step;
            if (gain < target) gain = target;
        } else {
            float cut = 1.0f - gain, cutTarget = 1.0f - target;
            cut += (cutTarget - cut) * releaseCoeff;
            if (cut < 1e-3f) cut = 0.0f;
            gain = 1.0f - cut;
        }

        bool hit = gain < 1.0f;
        for (int c = 0; c < ch; ++c) {
            float y = f[c] * gain;
            if (y > ceiling) { y = ceiling; hit = true; } else if (y < -ceiling) { y = -ceiling; hit = true; }
            f[c] = y;
        }
        return hit;
    }
};
