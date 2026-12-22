// Separation: more space between instruments without
// changing the tone. Runs after Width and Spread, on the room side.
// Three live switches (flag present = off), loader row "Separation":
//   assets\modes\no_pansharp.flag  Pan      instruments leaning left/right lean further
//   assets\modes\no_clarity.flag   Clarity  strong slices a touch stronger than the haze between them
//   assets\modes\no_punch.flag     Punch    note/drum onsets a touch stronger than their tails
//
// How: the song is cut into 1024-sample frames (75 % overlap, sqrt-Hann both
// ways) and each of the 512 frequency slices is adjusted on its own.
//  * Pan raises only the side (L-R) of slices that lean left or right, so the
//    lean grows; the mid (L+R) is never touched, so a centred vocal or kick
//    stays exactly in the middle even when a panned guitar shares its slice.
//    Slices that are mostly room/reverb (low L/R coherence) are left alone.
//  * Clarity gains are normalised inside each 1/3 octave every frame, so the
//    band levels (the frequency response) are the same frame by frame.
//  * Punch gains are normalised per 1/3 octave over ~2 s, so the long-term
//    level of each band stays put; only onsets vs tails change.
// Latency: 1024 samples (21 ms at 48 kHz), always, even with all three off, so
// flipping a switch never jumps the timing.
#pragma once
#include <math.h>
#include <string.h>
#include <windows.h>
#include "dsp_util.h"

static const int SEP_N = 1024;
static const int SEP_H = 256;
static const int SEP_BINS = SEP_N / 2 + 1;
static const int SEP_MAX_GROUPS = 40;

static const float SEP_PAN_AMOUNT = 1.0f;     // off-centre angle x2.0 at full
static const float SEP_PAN_FROM_HZ = 200.0f;
static const float SEP_CLARITY = 0.35f;       // power-ratio exponent
static const float SEP_CLARITY_FROM_HZ = 250.0f; // below 250 Hz Clarity added bass grit when slowed
static const float SEP_PUNCH = 0.42f;         // fast/slow power-ratio exponent
static const float SEP_PUNCH_FROM_HZ = 40.0f;   // groups start here (Clarity level match uses them)
static const float SEP_PUNCH_ACTIVE_HZ = 150.0f; // punch itself only above this

static volatile LONG g_panSharpOff = 0;
static volatile LONG g_clarityOff = 0;
static volatile LONG g_punchOff = 0;

struct SepComplex { float re, im; };

// FFT tables, built once (read-only afterwards, so the Atmos streams and the
// render thread can share them): twiddles exp(-2 pi i j / N) and the bit-reversal swaps.
struct SepFFTTables {
    SepComplex tw[SEP_N / 2];
    short swapA[SEP_N / 2], swapB[SEP_N / 2];
    int swaps;
    SepFFTTables() {
        for (int j = 0; j < SEP_N / 2; ++j) {
            const double a = -2.0 * 3.14159265358979323846 * j / SEP_N;
            tw[j].re = (float)cos(a); tw[j].im = (float)sin(a);
        }
        swaps = 0;
        for (int i = 1, j = 0; i < SEP_N; ++i) {
            int bit = SEP_N >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) { swapA[swaps] = (short)i; swapB[swaps] = (short)j; ++swaps; }
        }
    }
};
static const SepFFTTables& SepTables() {
    static const SepFFTTables tables;
    return tables;
}

// In-place radix-2 FFT of SEP_N points with table twiddles (chain 60). Chain 59
// built each twiddle by repeated multiplication, which cost as much as the
// butterflies and drifted slightly; the table is exact to float precision.
static void SepFFT(SepComplex* a, bool inverse) {
    const SepFFTTables& t = SepTables();
    for (int s = 0; s < t.swaps; ++s) {
        SepComplex x = a[t.swapA[s]]; a[t.swapA[s]] = a[t.swapB[s]]; a[t.swapB[s]] = x;
    }
    // First stage: twiddle is 1.
    for (int i = 0; i < SEP_N; i += 2) {
        SepComplex& u = a[i]; SepComplex& v = a[i + 1];
        const float vr = v.re, vi = v.im;
        v.re = u.re - vr; v.im = u.im - vi;
        u.re += vr; u.im += vi;
    }
    const float sign = inverse ? -1.0f : 1.0f;
    for (int len = 4; len <= SEP_N; len <<= 1) {
        const int half = len >> 1, stride = SEP_N / len;
        for (int i = 0; i < SEP_N; i += len) {
            SepComplex* u = a + i;
            SepComplex* v = a + i + half;
            for (int k = 0; k < half; ++k) {
                const float cr = t.tw[k * stride].re, ci = sign * t.tw[k * stride].im;
                const float vr = v[k].re * cr - v[k].im * ci;
                const float vi = v[k].re * ci + v[k].im * cr;
                v[k].re = u[k].re - vr; v[k].im = u[k].im - vi;
                u[k].re += vr; u[k].im += vi;
            }
        }
    }
}

static inline float SepSmoothStep(float a, float b, float x) {
    float t = (x - a) / (b - a);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

// Plain data: zeroed is valid, Setup runs on the first sample.
struct SeparationProcessor {
    float rate;
    float win[SEP_N];
    float inL[SEP_N], inR[SEP_N], outL[SEP_N], outR[SEP_N];
    int pos;
    SepComplex fl[SEP_N], fr[SEP_N];
    // per-slice state
    float cLR_re[SEP_BINS], cLR_im[SEP_BINS], cLL[SEP_BINS], cRR[SEP_BINS]; // coherence
    float gClar[SEP_BINS];
    float gSide[SEP_BINS]; // Pan: side gain per slice (mid is never touched)
    float sideIn[SEP_MAX_GROUPS], sideOut[SEP_MAX_GROUPS]; // Pan: ~2 s side power before/after, per 1/3 oct
    float power[SEP_BINS], prefix[SEP_BINS + 1];
    // 1/3-octave groups
    int groupOf[SEP_BINS];
    int groups, groupStart[SEP_MAX_GROUPS], groupEnd[SEP_MAX_GROUPS];
    float slow[SEP_MAX_GROUPS], ltIn[SEP_MAX_GROUPS], ltOut[SEP_MAX_GROUPS];
    float gPunch[SEP_MAX_GROUPS], groupCentre[SEP_MAX_GROUPS], fastP[SEP_MAX_GROUPS];
    float punchBin[SEP_BINS];
    int panFrom, clarFrom, punchFrom;
    float aSlow, aLong, aCoh, step;
    float pan, clar, punch; // 0..1 amounts

    void Setup(float sampleRate) {
        rate = sampleRate;
        for (int i = 0; i < SEP_N; ++i)
            win[i] = sqrtf(0.5f - 0.5f * cosf(2.0f * 3.14159265358979f * i / SEP_N));
        memset(inL, 0, sizeof(inL)); memset(inR, 0, sizeof(inR));
        memset(outL, 0, sizeof(outL)); memset(outR, 0, sizeof(outR));
        pos = 0;
        for (int k = 0; k < SEP_BINS; ++k) {
            cLR_re[k] = cLR_im[k] = cLL[k] = cRR[k] = 0.0f;
            gClar[k] = 1.0f;
            gSide[k] = 1.0f;
        }
        const float binHz = sampleRate / SEP_N;
        panFrom = (int)ceilf(SEP_PAN_FROM_HZ / binHz);
        clarFrom = (int)ceilf(SEP_CLARITY_FROM_HZ / binHz);
        punchFrom = (int)ceilf(SEP_PUNCH_FROM_HZ / binHz);
        // 1/3-octave groups from 40 Hz up; at least 2 slices each.
        groups = 0;
        int k = punchFrom;
        for (int b = 0; b < SEP_BINS; ++b) groupOf[b] = -1;
        while (k < SEP_BINS - 1 && groups < SEP_MAX_GROUPS) {
            int end = (int)(k * 1.26f + 0.5f);
            if (end < k + 2) end = k + 2;
            if (end > SEP_BINS - 1) end = SEP_BINS - 1;
            if (groups == SEP_MAX_GROUPS - 1) end = SEP_BINS - 1;
            groupStart[groups] = k; groupEnd[groups] = end;
            for (int b = k; b < end; ++b) groupOf[b] = groups;
            slow[groups] = ltIn[groups] = ltOut[groups] = 0.0f;
            sideIn[groups] = sideOut[groups] = 0.0f;
            gPunch[groups] = 1.0f;
            fastP[groups] = 0.0f;
            groupCentre[groups] = 0.5f * (k + end - 1);
            ++groups;
            k = end;
        }
        const float hopsPerSec = sampleRate / SEP_H;
        aSlow = 1.0f - expf(-1.0f / (0.12f * hopsPerSec));
        aLong = 1.0f - expf(-1.0f / (2.0f * hopsPerSec));
        aCoh = 1.0f - expf(-1.0f / (0.05f * hopsPerSec));
        step = 1.0f / (0.2f * hopsPerSec);
    }

    void Frame(bool wantPan, bool wantClar, bool wantPunch) {
        Toward(pan, wantPan ? 1.0f : 0.0f, step);
        Toward(clar, wantClar ? 1.0f : 0.0f, step);
        Toward(punch, wantPunch ? 1.0f : 0.0f, step);
        const float scale = 0.5f; // sqrt-Hann^2 at 75 % overlap sums to 2

        if (pan <= 0.0f && clar <= 0.0f && punch <= 0.0f) {
            // Identity, same delay, no FFT: window^2 overlap-add of the input.
            for (int i = 0; i < SEP_N; ++i) {
                const float w2 = win[i] * win[i] * scale;
                outL[i] += inL[i] * w2;
                outR[i] += inR[i] * w2;
            }
            // keep the trackers warm-ish: decay coherence toward neutral
            return;
        }

        // Both channels in one complex FFT (left = real part, right = imaginary
        // part), then split by symmetry: half the FFT work of two real FFTs.
        for (int i = 0; i < SEP_N; ++i) {
            fl[i].re = inL[i] * win[i];
            fl[i].im = inR[i] * win[i];
        }
        SepFFT(fl, false);
        for (int k = 0; k <= SEP_N / 2; ++k) {
            const SepComplex z = fl[k], m = fl[(SEP_N - k) & (SEP_N - 1)];
            // L = (Z[k] + conj Z[N-k]) / 2, R = (Z[k] - conj Z[N-k]) / 2i
            fl[k].re = 0.5f * (z.re + m.re); fl[k].im = 0.5f * (z.im - m.im);
            fr[k].re = 0.5f * (z.im + m.im); fr[k].im = 0.5f * (m.re - z.re);
        }

        for (int k = 0; k < SEP_BINS; ++k) {
            const float pl = fl[k].re * fl[k].re + fl[k].im * fl[k].im;
            const float pr = fr[k].re * fr[k].re + fr[k].im * fr[k].im;
            power[k] = pl + pr;
            // coherence trackers
            const float xr = fl[k].re * fr[k].re + fl[k].im * fr[k].im;
            const float xi = fl[k].im * fr[k].re - fl[k].re * fr[k].im;
            cLR_re[k] += (xr - cLR_re[k]) * aCoh;
            cLR_im[k] += (xi - cLR_im[k]) * aCoh;
            cLL[k] += (pl - cLL[k]) * aCoh;
            cRR[k] += (pr - cRR[k]) * aCoh;
        }

        // --- Pan (chain 58): push leaning slices further out by raising their
        // side only. Chain 51-57 re-balanced the whole slice (mid included),
        // so a centred vocal sharing a slice with a panned guitar was flung
        // left and right frame by frame: the "hollow, no centre" sound.
        // For a slice panned at angle d off centre, |side|/|mid| = tan|d|, so
        // pushing d to d2 = d * (1 + amount) means side gain tan|d2| / tan|d|.
        // Chain 59: the side lift is level matched per 1/3 octave over ~2 s
        // (chain 58 raised the sides up to the vocal's level: "compressed").
        // Leaning slices still get pushed out, but the band's total side stays
        // where it was, so the vocal keeps its lead over the instruments.
        float gRaw[SEP_BINS], sidePow[SEP_BINS];
        for (int k = 0; k < SEP_BINS; ++k) {
            float g = 1.0f;
            {
                const float dre = fl[k].re - fr[k].re, dim = fl[k].im - fr[k].im;
                sidePow[k] = dre * dre + dim * dim;
            }
            if (pan > 0.0f && k >= panFrom && k < SEP_BINS - 1 && power[k] > 1e-14f) {
                const float mre = fl[k].re + fr[k].re, mim = fl[k].im + fr[k].im;
                const float sre = fl[k].re - fr[k].re, sim = fl[k].im - fr[k].im;
                const float pm = mre * mre + mim * mim, ps = sre * sre + sim * sim;
                if (ps < pm && pm > 1e-20f) { // leaning, not wider than hard-panned
                    const float r = sqrtf(ps / pm); // = tan|d|
                    const float d = atanf(r);
                    const float cross = cLR_re[k] * cLR_re[k] + cLR_im[k] * cLR_im[k];
                    const float coh = cross / (cLL[k] * cRR[k] + 1e-30f); // 0..1
                    const float weight = SepSmoothStep(0.04f, 0.20f, d) * (coh > 1.0f ? 1.0f : coh);
                    float d2 = d * (1.0f + SEP_PAN_AMOUNT * pan * weight);
                    if (d2 > 0.78539816f) d2 = 0.78539816f;
                    if (r > 1e-6f) g = tanf(d2) / r;
                    if (g > 2.5f) g = 2.5f;
                }
            }
            gRaw[k] = g;
        }
        float sideComp[SEP_MAX_GROUPS];
        for (int gi = 0; gi < groups; ++gi) {
            float in = 0.0f, out = 0.0f;
            for (int k = groupStart[gi]; k < groupEnd[gi]; ++k) {
                in += sidePow[k];
                out += gRaw[k] * gRaw[k] * sidePow[k];
            }
            sideIn[gi] += (in - sideIn[gi]) * aLong;
            sideOut[gi] += (out - sideOut[gi]) * aLong;
            float c = sideOut[gi] > 1e-14f ? sqrtf(sideIn[gi] / sideOut[gi]) : 1.0f;
            if (c < 0.6f) c = 0.6f;
            if (c > 1.0f) c = 1.0f;
            sideComp[gi] = c;
        }
        for (int k = 0; k < SEP_BINS; ++k) {
            const int gi = groupOf[k];
            const float g = (gi >= 0 && k >= panFrom) ? gRaw[k] * sideComp[gi] : gRaw[k];
            gSide[k] += (g - gSide[k]) * 0.5f; // ~10 ms smoothing against flutter
        }

        // --- Clarity: slices above their local average up, below down, then
        // each 1/3 octave is brought back to its own level.
        prefix[0] = 0.0f;
        for (int k = 0; k < SEP_BINS; ++k) prefix[k + 1] = prefix[k] + power[k];
        // Gains are worked out as logs straight away (chain 60): one logf per
        // slice instead of powf then logf, and slices with no gain cost nothing.
        float clarG[SEP_BINS];
        float lg[SEP_BINS];
        static const float kClarLo = logf(0.75f), kClarHi = logf(1.33f);
        for (int k = 0; k < SEP_BINS; ++k) {
            float l = 0.0f;
            if (clar > 0.0f && k >= clarFrom && k < SEP_BINS - 1) {
                int span = (int)(k * 0.12f); // about +/- 1/6 octave
                if (span < 2) span = 2;
                int a = k - span, b = k + span + 1;
                if (a < 0) a = 0;
                if (b > SEP_BINS) b = SEP_BINS;
                const float local = (prefix[b] - prefix[a]) / (b - a);
                if (local > 1e-14f && power[k] > 1e-16f) {
                    l = 0.5f * SEP_CLARITY * clar * logf(power[k] / local);
                    if (l < kClarLo) l = kClarLo;
                    if (l > kClarHi) l = kClarHi;
                }
            }
            lg[k] = l;
        }
        // Smooth the gains across neighbouring slices (5-tap, in dB).
        // Sharp slice-to-slice jumps act like a very steep filter that rings
        // around each frame: that ringing was the crunch on slowed songs.
        for (int k = 0; k < SEP_BINS; ++k) {
            const bool edge = k < 2 || k >= SEP_BINS - 2;
            const float s = edge ? lg[k]
                : (lg[k - 2] + 2.0f * lg[k - 1] + 3.0f * lg[k] + 2.0f * lg[k + 1] + lg[k + 2]) / 9.0f;
            clarG[k] = s == 0.0f ? 1.0f : expf(s);
        }
        for (int gi = 0; gi < groups; ++gi) {
            float before = 0.0f, after = 0.0f;
            for (int k = groupStart[gi]; k < groupEnd[gi]; ++k) {
                before += power[k];
                after += clarG[k] * clarG[k] * power[k];
            }
            const float norm = after > 1e-14f ? sqrtf(before / after) : 1.0f;
            for (int k = groupStart[gi]; k < groupEnd[gi]; ++k) clarG[k] *= norm;
        }
        for (int k = 0; k < SEP_BINS; ++k) {
            // fast up, a bit slower down: less "musical noise"
            const float a = clarG[k] > gClar[k] ? 0.3f : 0.12f; // ~15 / 40 ms
            gClar[k] += (clarG[k] - gClar[k]) * a;
        }

        // --- Punch: per 1/3 octave, onsets (power above its 120 ms average)
        // up, tails down a little, long-term level matched over 2 s.
        float punchG[SEP_MAX_GROUPS];
        for (int gi = 0; gi < groups; ++gi) {
            float pg = 0.0f;
            for (int k = groupStart[gi]; k < groupEnd[gi]; ++k) pg += power[k];
            fastP[gi] += (pg - fastP[gi]) * 0.6f;
            float g = 1.0f;
            if (slow[gi] > 1e-14f && punch > 0.0f && groupCentre[gi] * rate / SEP_N >= SEP_PUNCH_ACTIVE_HZ) {
                // Compare a ~10 ms average (not one frame) and ignore
                // swings under 2 dB, so held notes that merely beat are left alone.
                float ratio = (fastP[gi] + 1e-14f) / slow[gi];
                const float dead = 1.585f; // 2 dB in power
                ratio = ratio > dead ? ratio / dead : ratio < 1.0f / dead ? ratio * dead : 1.0f;
                g = powf(ratio, 0.5f * SEP_PUNCH * punch);
                if (g < 0.87f) g = 0.87f;
                if (g > 1.45f) g = 1.45f;
            }
            // Glide gains: fast-ish up, slower down.
            gPunch[gi] += (g - gPunch[gi]) * (g > gPunch[gi] ? 0.45f : 0.12f);
            g = gPunch[gi];
            slow[gi] += (pg - slow[gi]) * aSlow;
            ltIn[gi] += (pg - ltIn[gi]) * aLong;
            ltOut[gi] += (g * g * pg - ltOut[gi]) * aLong;
            float comp = ltOut[gi] > 1e-14f ? sqrtf(ltIn[gi] / ltOut[gi]) : 1.0f;
            if (comp < 0.7f) comp = 0.7f;
            if (comp > 1.15f) comp = 1.15f;
            punchG[gi] = punch > 0.0f ? g * comp : 1.0f;
        }
        // Per slice, blend between neighbouring groups' gains (no steps
        // at group edges).
        for (int k = 0; k < SEP_BINS; ++k) {
            const int gi = groupOf[k];
            if (gi < 0) { punchBin[k] = 1.0f; continue; }
            int gj = (k >= groupCentre[gi]) ? gi + 1 : gi - 1;
            if (gj < 0 || gj >= groups) { punchBin[k] = punchG[gi]; continue; }
            const float span = groupCentre[gj] - groupCentre[gi];
            const float t = span != 0.0f ? (k - groupCentre[gi]) / span : 0.0f;
            punchBin[k] = punchG[gi] + (punchG[gj] - punchG[gi]) * (t < 0 ? 0 : t > 1 ? 1 : t);
        }

        for (int k = 0; k < SEP_BINS; ++k) {
            float common = gClar[k];
            common *= punchBin[k];
            // mid untouched, side x gSide
            const float a = 0.5f * (1.0f + gSide[k]) * common;
            const float c = 0.5f * (1.0f - gSide[k]) * common;
            const float lre = fl[k].re, lim = fl[k].im;
            fl[k].re = a * lre + c * fr[k].re; fl[k].im = a * lim + c * fr[k].im;
            fr[k].re = c * lre + a * fr[k].re; fr[k].im = c * lim + a * fr[k].im;
        }
        // Back to sound in one complex inverse FFT: W = L + i R with L and R
        // mirrored for a real result, so left comes out as the real part and
        // right as the imaginary part. DC and Nyquist keep only their real
        // parts, exactly as taking the real part of two inverse FFTs did.
        fl[0].im = fr[0].re;
        {
            const int n2 = SEP_N / 2;
            const float lr = fl[n2].re, rr = fr[n2].re;
            fl[n2].re = lr; fl[n2].im = rr;
        }
        for (int k = 1; k < SEP_N / 2; ++k) {
            const SepComplex l = fl[k], r = fr[k];
            fl[k].re = l.re - r.im;          fl[k].im = l.im + r.re;          // L + iR
            fl[SEP_N - k].re = l.re + r.im;  fl[SEP_N - k].im = -l.im + r.re; // conj L + i conj R
        }
        SepFFT(fl, true);
        const float norm = scale / SEP_N;
        for (int i = 0; i < SEP_N; ++i) {
            outL[i] += fl[i].re * win[i] * norm;
            outR[i] += fl[i].im * win[i] * norm;
        }
    }

    // One sample in, one sample out, SEP_N samples later.
    inline void Process(float& l, float& r, float sampleRate, bool wantPan, bool wantClar, bool wantPunch) {
        if (!(sampleRate > 0.0f)) sampleRate = 48000.0f;
        if (sampleRate != rate) Setup(sampleRate);
        inL[SEP_N - SEP_H + pos] = l;
        inR[SEP_N - SEP_H + pos] = r;
        l = outL[pos];
        r = outR[pos];
        if (++pos == SEP_H) {
            pos = 0;
            memmove(outL, outL + SEP_H, (SEP_N - SEP_H) * sizeof(float));
            memmove(outR, outR + SEP_H, (SEP_N - SEP_H) * sizeof(float));
            memset(outL + SEP_N - SEP_H, 0, SEP_H * sizeof(float));
            memset(outR + SEP_N - SEP_H, 0, SEP_H * sizeof(float));
            Frame(wantPan, wantClar, wantPunch);
            memmove(inL, inL + SEP_H, (SEP_N - SEP_H) * sizeof(float));
            memmove(inR, inR + SEP_H, (SEP_N - SEP_H) * sizeof(float));
        }
    }
};
