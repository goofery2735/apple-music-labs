// Offline test for speed on spatial objects (chain 64). Runs the real hook code
// from chain_probe.cpp / spatial_chain.h against a fake decoder and a fake
// Windows stream: two objects get the same 1 kHz sine, the slider moves
// 1.0 -> 1.25 -> 0.85 -> 1.0, and we check pitch, continuity and alignment.
// Build: zig c++ ... -o spatial_speed_test.exe src/native/spatial_speed_test.cpp <same objs/libs>
#include "chain_probe.cpp"
#include <stdio.h>
#include <vector>

static const UINT32 REAL = 480;
static float g_real[4][REAL];
struct FakeObj { void** vt; int id; UINT32 type; };
static HRESULT STDMETHODCALLTYPE FakeGetType(void* self, UINT32* t) { *t = ((FakeObj*)self)->type; return S_OK; }
static void* g_fakeVt[8] = {};
static HRESULT STDMETHODCALLTYPE StubBegin(void*, UINT32* dyn, UINT32* frames) { if (dyn) *dyn = 0; *frames = REAL; return S_OK; }
static HRESULT STDMETHODCALLTYPE StubEnd(void*) { return S_OK; }
static HRESULT STDMETHODCALLTYPE StubGetBuffer(void* self, BYTE** b, UINT32* bytes) {
    *b = (BYTE*)g_real[((FakeObj*)self)->id]; *bytes = REAL * sizeof(float); return S_OK;
}

int main() {
    InitializeCriticalSection(&g_spLock);
    InitializeCriticalSection(&g_spPoolLock);
    InitializeCriticalSection(&g_spHookLock);
    g_spPoolEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    static SincResampler tables;
    tables.Init();
    g_waTableSource = &tables;
    InterlockedExchange(&g_bypassFlag, 1); // no room: test the speed path alone
    g_spOrigBegin[0] = StubBegin;
    g_spOrigEnd[0] = StubEnd;
    g_spOrigGetBuffer[0] = StubGetBuffer;
    g_fakeVt[6] = (void*)FakeGetType;

    int streamTag = 0;
    void* stream = &streamTag;
    SpStream* st = &g_spStreams[0];
    st->ptr = stream; st->supported = true; st->rate = 48000;
    FakeObj objs[2] = {{g_fakeVt, 0, 0x8}, {g_fakeVt, 1, 0x1}}; // centre + one moving object (no reverb return)

    std::vector<float> out0, out1, ratioAt;
    double srcPhase = 0.0;
    uint64_t srcFrames = 0;
    const double f = 700.0, fs = 48000.0;
    struct Seg { double ratio; int passes; } segs[] = {{1.0, 100}, {1.25, 400}, {0.85, 400}, {1.0, 600}};
    for (const Seg& sg : segs) {
        InterlockedExchange(&g_requestedRatioMicro, (LONG)(sg.ratio * 1e6));
        for (int p = 0; p < sg.passes; ++p) {
            UINT32 dyn = 0, frames = 0;
            SpHookBegin<0>(stream, &dyn, &frames);
            for (FakeObj& o : objs) {
                BYTE* b = nullptr; UINT32 bytes = 0;
                SpHookGetBuffer<0>(&o, &b, &bytes);
                float* x = (float*)b;
                for (UINT32 i = 0; i < frames; ++i)
                    x[i] = 0.5f * (float)sin(2 * 3.14159265358979 * f * (double)(srcFrames + i) / fs);
            }
            srcFrames += frames;
            SpHookEnd<0>(stream);
            for (UINT32 i = 0; i < REAL; ++i) {
                out0.push_back(g_real[0][i]);
                out1.push_back(g_real[1][i]);
                ratioAt.push_back((float)(st->speed ? st->ratio : 1.0));
            }
        }
    }
    (void)srcPhase;

    // 1) Objects stay sample-aligned.
    double maxDiff = 0;
    for (size_t i = 0; i < out0.size(); ++i) maxDiff = fmax(maxDiff, fabs(out0[i] - out1[i]));
    printf("objects identical: max diff %.3g -> %s\n", maxDiff, maxDiff == 0 ? "PASS" : "FAIL");
    { int shown = 0; for (size_t i = 0; i < out0.size() && shown < 5; ++i) if (out0[i] != out1[i]) {
        printf("  diff at frame %zu (pass %zu, offset %zu): %.4f vs %.4f\n", i, i / REAL, i % REAL, out0[i], out1[i]); ++shown; } }

    // 2) Pitch in steady parts (zero-crossing count over 0.5 s windows).
    auto freqAt = [&](size_t start) {
        int zc = 0;
        for (size_t i = start + 1; i < start + 24000; ++i) if (out0[i - 1] < 0 && out0[i] >= 0) ++zc;
        return zc / 0.5;
    };
    const size_t passLen = REAL;
    struct Check { const char* name; size_t at; double want; } checks[] = {
        {"1.00x start", 10 * passLen, 700}, {"1.25x", 300 * passLen, 875},
        {"0.85x", 700 * passLen, 595}, {"1.00x end", 1400 * passLen, 700}};
    for (auto& c : checks) {
        double got = freqAt(c.at);
        printf("%-12s %.0f Hz (want %.0f) -> %s\n", c.name, got, c.want, fabs(got - c.want) <= 4 ? "PASS" : "FAIL");
    }

    // 3) Continuity: second difference of a 0.5 amplitude sine at up to 1.3 kHz is
    // at most 0.5 * (2 pi 1300 / 48000)^2 = 0.0145. Flag anything well above.
    double worst = 0; size_t worstAt = 0;
    for (size_t i = 2; i < out0.size(); ++i) {
        double d2 = fabs(out0[i] - 2 * out0[i - 1] + out0[i - 2]);
        if (d2 > worst) { worst = d2; worstAt = i; }
    }
    printf("worst 2nd difference %.4f at %.3f s (ratio %.3f) -> %s\n", worst, worstAt / fs,
           ratioAt[worstAt], worst < 0.03 ? "PASS" : "FAIL (click)");

    // 4) Amplitude in steady parts.
    double peak = 0;
    for (size_t i = 300 * passLen; i < 320 * passLen; ++i) peak = fmax(peak, fabs(out0[i]));
    printf("peak at 1.25x %.4f (want ~0.5) -> %s\n", peak, fabs(peak - 0.5) < 0.01 ? "PASS" : "FAIL");
    printf("source frames used %llu for %zu output frames\n", (unsigned long long)srcFrames, out0.size());
    return 0;
}
