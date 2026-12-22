// Small helpers shared by the DSP stages.
#pragma once
#include <xmmintrin.h>

// Treats tiny numbers (under 1e-38, about -760 dB) as zero while our DSP runs.
// Decaying reverb, room and filter tails otherwise reach these "denormal"
// numbers, which the CPU handles up to ~100x slower. Inaudible by definition;
// the caller thread's own setting is put back when the guard goes out of scope.
struct DenormalGuard {
    unsigned int saved;
    DenormalGuard() : saved(_mm_getcsr()) { _mm_setcsr(saved | 0x8040u); } // FTZ | DAZ
    ~DenormalGuard() { _mm_setcsr(saved); }
};

// Moves v toward target by at most step (linear switch ramps).
static inline void Toward(float& v, float target, float step) {
    if (v < target) { v += step; if (v > target) v = target; }
    else if (v > target) { v -= step; if (v < target) v = target; }
}
