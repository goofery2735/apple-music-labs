// Offline test for the Room switch (Off / Reverb / Extra) on the stereo chain: Off must be the
// untouched song, Reverb must be Extra turned down, and switching must not click.
// Build like spatial_speed_test.cpp, then run room_switch_test.exe.
#include "chain_probe.cpp"
#include <stdio.h>
#include <vector>

static const uint32_t N = 480;
static double g_phase = 0;
static int g_failed = 0;

static void Check(const char* name, bool ok) {
    printf("%-40s %s\n", name, ok ? "PASS" : "FAIL");
    if (!ok) ++g_failed;
}

struct Result { double wet = 0, step = 0, diff = 0; };

// Plays `passes` blocks of a steady tone (or silence) and reports what came out.
static Result Play(int passes, bool tone) {
    Result r;
    static float last = 0;
    std::vector<float> l(N), rr(N), in(N);
    struct { AudioBufferList list; AudioBuffer more; } abl = {};
    double sum = 0;
    for (int p = 0; p < passes; ++p) {
        for (uint32_t i = 0; i < N; ++i) {
            in[i] = tone ? 0.25f * (float)sin(g_phase) : 0.0f;
            g_phase += 2 * M_PI * 440 / 48000;
        }
        l = in; rr = in;
        abl.list.mNumberBuffers = 2;
        for (int c = 0; c < 2; ++c) {
            abl.list.mBuffers[c].mNumberChannels = 1;
            abl.list.mBuffers[c].mDataByteSize = N * 4;
            abl.list.mBuffers[c].mData = c ? rr.data() : l.data();
        }
        ProcessBuffers(&abl.list, N);
        for (uint32_t i = 0; i < N; ++i) {
            r.step = fmax(r.step, fabs(l[i] - last));
            last = l[i];
            // The end limiter delays everything by a fixed 64 samples.
            static float line[PeakLimiter::LOOK] = {};
            static int at = 0;
            r.diff = fmax(r.diff, fabs(l[i] - line[at]));
            line[at] = in[i];
            at = (at + 1) % PeakLimiter::LOOK;
            sum += (double)l[i] * l[i];
        }
    }
    r.wet = sqrt(sum / ((double)passes * N));
    return r;
}

// Level of the room alone: play a tone, stop it, measure the ring right after.
static double Tail(LONG room) {
    g_extraReverb = room;
    Play(300, true);
    Play(1, false);
    const double tail = Play(10, false).wet;
    Play(600, false);
    return tail;
}

int main() {
    InitializeCriticalSection(&g_chainLock);
    g_bufferFrames = 2048;
    g_dryLeft = (float*)calloc(2048, 4); g_dryRight = (float*)calloc(2048, 4);
    g_wetLeft = (float*)calloc(2048, 4); g_wetRight = (float*)calloc(2048, 4);

    Check("off, song untouched", Play(200, true).diff == 0.0);
    const double extra = Tail(1), soft = Tail(2);
    printf("room level: Reverb %.1f dB below Extra\n", 20 * log10(extra / soft));
    Check("reverb is quieter than extra", soft > 0 && soft < 0.6 * extra && soft > 0.3 * extra);

    g_extraReverb = 0; Play(400, true);
    double step = 0;
    for (LONG room : {2, 1, 2, 0, 1, 0}) { g_extraReverb = room; step = fmax(step, Play(150, true).step); }
    printf("biggest step while switching %.4f (plain tone %.4f)\n", step, 0.25 * 2 * M_PI * 440 / 48000);
    Check("switching does not click", step < 0.03);
    Play(600, true);
    Check("off again, song untouched", Play(200, true).diff == 0.0);
    return g_failed;
}
