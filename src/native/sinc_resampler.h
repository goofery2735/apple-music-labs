// High-quality sinc resampler (96 taps, Kaiser), shared by the normal speed
// stage (chain_probe.cpp) and the Atmos speed path (spatial_chain.h).
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <xmmintrin.h>

class SincResampler {
public:
    static const int HALF = 48;         // taps each side (96 total)
    static const int PHASES = 512;      // fractional positions in the table
    static const int TAPS = HALF * 2;
    static const uint32_t MAX_HIST = 16384;
    // One filter table per 0.02 of speed-up, for ratios 1.00 to 1.30 (the slider's
    // range). Built once at start (~3 MB), so dragging the speed slider only swaps a
    // pointer on the audio thread instead of computing ~50k filter taps there.
    static const int TABLES = 16;
    static constexpr double TABLE_STEP = 0.02;

    SincResampler() = default;
    SincResampler(const SincResampler&) = delete;
    SincResampler& operator=(const SincResampler&) = delete;
    // The history is always this instance's own. The tables are not freed here:
    // shared instances only borrow them, and the main one lives for the process.
    ~SincResampler() { free(hist_); }

    // A second instance can reuse another one's filter tables (read-only) and only
    // needs its own history.
    void InitShared(const SincResampler& other) {
        for (int k = 0; k < TABLES; ++k) tables_[k] = other.tables_[k];
        hist_ = (float*)calloc((size_t)MAX_HIST * 2, sizeof(float));
        SetRatio(1.0);
        Reset();
    }
    bool Ready() const { return tables_[0] != nullptr && hist_ != nullptr; }

    void Init() {
        for (int k = 0; k < TABLES; ++k) {
            tables_[k] = (float*)calloc((size_t)(PHASES + 1) * TAPS, sizeof(float));
            BuildTable(tables_[k], 0.92 / (1.0 + TABLE_STEP * k));
        }
        hist_ = (float*)calloc((size_t)MAX_HIST * 2, sizeof(float));
        SetRatio(1.0);
        Reset();
    }
    // Ratio = source frames consumed per output frame (> 1 raises pitch). Safe to
    // call on the audio thread at any time; the next output frame uses it.
    void SetRatio(double ratio) {
        ratio_ = ratio;
        // Cut off a little below the lower of the two Nyquists so neither aliasing
        // (ratio > 1) nor imaging (ratio < 1) gets through. 96 taps with Kaiser
        // beta 9 give ~-90 dB stopband and a transition of ~12% of Nyquist. Speed-ups
        // take the next table up (a slightly lower cutoff), never a higher one.
        int k = ratio <= 1.0 ? 0 : (int)ceil((ratio - 1.0) / TABLE_STEP - 1e-9);
        if (k > TABLES - 1) k = TABLES - 1;
        table_ = tables_[k];
    }
    // The filter table SetRatio would pick, for callers that run their own
    // (mono) loop with the same filters: rows of TAPS floats, PHASES + 1 rows.
    const float* TableFor(double ratio) const {
        int k = ratio <= 1.0 ? 0 : (int)ceil((ratio - 1.0) / TABLE_STEP - 1e-9);
        if (k > TABLES - 1) k = TABLES - 1;
        return tables_[k];
    }
    void Reset() {
        // HALF-1 frames of silence in front so the first output is centred on the
        // first real input frame.
        memset(hist_, 0, (size_t)(HALF - 1) * 2 * sizeof(float));
        count_ = HALF - 1;
        pos_ = HALF - 1;
    }
    // Interleaved stereo in. Emits output frames through sink(frames, count).
    template <typename Sink>
    void Process(const float* in, uint32_t frames, Sink sink) {
        while (frames > 0) {
            uint32_t room = MAX_HIST - count_;
            uint32_t n = frames < room ? frames : room;
            memcpy(hist_ + (size_t)count_ * 2, in, (size_t)n * 2 * sizeof(float));
            count_ += n;
            in += (size_t)n * 2;
            frames -= n;
            Drain(sink);
        }
    }

private:
    static double BesselI0(double x) {
        double sum = 1.0, term = 1.0, q = x * x / 4.0;
        for (int k = 1; k < 40; ++k) {
            term *= q / ((double)k * k);
            sum += term;
            if (term < sum * 1e-12) break;
        }
        return sum;
    }
    static void BuildTable(float* table, double fc) {
        const double beta = 9.0;
        const double i0b = BesselI0(beta);
        for (int p = 0; p <= PHASES; ++p) {
            double frac = (double)p / PHASES;
            float* row = table + (size_t)p * TAPS;
            double sum = 0.0;
            for (int j = 0; j < TAPS; ++j) {
                double x = (double)(j - (HALF - 1)) - frac; // distance from output time
                double t = x / HALF;
                double w = (t <= -1.0 || t >= 1.0) ? 0.0 : BesselI0(beta * sqrt(1.0 - t * t)) / i0b;
                double a = 3.14159265358979323846 * fc * x;
                double s = fabs(a) < 1e-9 ? 1.0 : sin(a) / a;
                row[j] = (float)(s * w);
                sum += s * w;
            }
            // Unity gain at DC for every phase: no level change, no phase-dependent ripple.
            for (int j = 0; j < TAPS; ++j) row[j] = (float)(row[j] / sum);
        }
    }
    template <typename Sink>
    void Drain(Sink sink) {
        float out[512 * 2];
        uint32_t made = 0;
        for (;;) {
            int i0 = (int)pos_;
            if ((uint32_t)(i0 + HALF) >= count_) break;
            double phase = (pos_ - i0) * PHASES;
            int p = (int)phase;
            float mix = (float)(phase - p);
            const float* r0 = table_ + (size_t)p * TAPS;
            const float* r1 = r0 + TAPS;
            const float* src = hist_ + (size_t)(i0 - (HALF - 1)) * 2;
            // SSE (chain 60): two taps per step, left/right side by side as the
            // history stores them, four running sums. Same filter; only the order
            // of the float additions differs (about -140 dB).
            const __m128 vmix = _mm_set1_ps(mix);
            __m128 acc0 = _mm_setzero_ps(), acc1 = _mm_setzero_ps();
            for (int j = 0; j < TAPS; j += 4) {
                const __m128 a0 = _mm_loadu_ps(r0 + j), a1 = _mm_loadu_ps(r1 + j);
                const __m128 c = _mm_add_ps(a0, _mm_mul_ps(_mm_sub_ps(a1, a0), vmix)); // c0 c1 c2 c3
                const __m128 c01 = _mm_unpacklo_ps(c, c);  // c0 c0 c1 c1
                const __m128 c23 = _mm_unpackhi_ps(c, c);  // c2 c2 c3 c3
                acc0 = _mm_add_ps(acc0, _mm_mul_ps(_mm_loadu_ps(src + j * 2), c01));
                acc1 = _mm_add_ps(acc1, _mm_mul_ps(_mm_loadu_ps(src + j * 2 + 4), c23));
            }
            const __m128 acc = _mm_add_ps(acc0, acc1);                 // L R L R
            const __m128 sum = _mm_add_ps(acc, _mm_movehl_ps(acc, acc)); // L R . .
            float lr[4];
            _mm_storeu_ps(lr, sum);
            const float l = lr[0], r = lr[1];
            out[made * 2 + 0] = l;
            out[made * 2 + 1] = r;
            if (++made == 512) { sink(out, made); made = 0; }
            pos_ += ratio_;
        }
        if (made) sink(out, made);
        // Drop history the next output no longer needs.
        int drop = (int)pos_ - (HALF - 1);
        if (drop > 0) {
            if ((uint32_t)drop > count_) drop = (int)count_;
            memmove(hist_, hist_ + (size_t)drop * 2, (size_t)(count_ - drop) * 2 * sizeof(float));
            count_ -= drop;
            pos_ -= drop;
        }
    }

    float* tables_[TABLES] = {};
    float* table_ = nullptr;
    float* hist_ = nullptr;
    uint32_t count_ = 0;
    double pos_ = 0.0;
    double ratio_ = 1.0;
};
