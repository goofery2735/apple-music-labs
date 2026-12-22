// "Slowed + reverb" room for when the speed slider is below 1.0x.
// A Freeverb-style stereo reverb (8 damped comb filters into 4 allpasses per side,
// right side spread a little for width, each side fed mostly from its own channel). Delay lengths are scaled from Freeverb's
// 44.1 kHz values to the real rate. Render thread only; no allocation.
#pragma once
#include <string.h>
#include <stdint.h>

class SlowReverb {
public:
    static const int COMBS = 8;
    static const int ALLPASSES = 4;
    static const int MAX_COMB = 7400;    // 1617 + 23 samples at 192 kHz, plus margin
    static const int MAX_ALLPASS = 2600; // 556 + 23 samples at 192 kHz, plus margin

    // room: 0..1 (tail length), damp: 0..1 (how fast the highs die away).
    void Setup(float sampleRate, float room = 0.84f, float damp = 0.45f) {
        static const int combTuning[COMBS] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
        static const int allpassTuning[ALLPASSES] = {556, 441, 341, 225};
        const int spread = 23;
        float scale = sampleRate / 44100.0f;
        if (scale < 0.5f) scale = 0.5f;
        if (scale > 4.35f) scale = 4.35f;
        for (int ch = 0; ch < 2; ++ch) {
            for (int c = 0; c < COMBS; ++c) {
                int n = (int)((combTuning[c] + ch * spread) * scale);
                m_combLen[ch][c] = n < MAX_COMB ? n : MAX_COMB;
                m_combIdx[ch][c] = 0;
                m_combStore[ch][c] = 0.0f;
            }
            for (int a = 0; a < ALLPASSES; ++a) {
                int n = (int)((allpassTuning[a] + ch * spread) * scale);
                m_apLen[ch][a] = n < MAX_ALLPASS ? n : MAX_ALLPASS;
                m_apIdx[ch][a] = 0;
            }
        }
        memset(m_comb, 0, sizeof(m_comb));
        memset(m_ap, 0, sizeof(m_ap));
        m_feedback = room * 0.28f + 0.7f;
        m_damp = damp * 0.4f;
        m_rate = sampleRate;
    }

    float Rate() const { return m_rate; }

    // Returns the wet signal only (no dry), roughly at the input's loudness.
    // Each side's room is fed mostly from its own side (85/15), so a sound panned
    // left echoes on the left instead of the echo pulling it to the middle.
    // (Was a mono (L + R) feed, which made the music sound narrower.)
    // Centred sound feeds both rooms at the same level as before.
    void Process(float inL, float inR, float& outL, float& outR) {
        const float feed[2] = {
            (inL * OWN + inR * CROSS) * 0.03f,
            (inR * OWN + inL * CROSS) * 0.03f,
        };
        float out[2];
        for (int ch = 0; ch < 2; ++ch) {
            const float input = feed[ch];
            float sum = 0.0f;
            for (int c = 0; c < COMBS; ++c) {
                float* buf = m_comb[ch][c];
                int& idx = m_combIdx[ch][c];
                float y = buf[idx];
                m_combStore[ch][c] = y * (1.0f - m_damp) + m_combStore[ch][c] * m_damp;
                buf[idx] = input + m_combStore[ch][c] * m_feedback;
                if (++idx >= m_combLen[ch][c]) idx = 0;
                sum += y;
            }
            for (int a = 0; a < ALLPASSES; ++a) {
                float* buf = m_ap[ch][a];
                int& idx = m_apIdx[ch][a];
                float b = buf[idx];
                buf[idx] = sum + b * 0.5f;
                sum = b - sum;
                if (++idx >= m_apLen[ch][a]) idx = 0;
            }
            out[ch] = sum * 0.77f; // wet comes out at about the input's loudness
        }
        outL = out[0];
        outR = out[1];
    }

private:
    static constexpr float OWN = 0.85f;
    static constexpr float CROSS = 0.15f;
    float m_comb[2][COMBS][MAX_COMB];
    float m_ap[2][ALLPASSES][MAX_ALLPASS];
    int m_combLen[2][COMBS];
    int m_combIdx[2][COMBS];
    float m_combStore[2][COMBS];
    int m_apLen[2][ALLPASSES];
    int m_apIdx[2][ALLPASSES];
    float m_feedback = 0.0f;
    float m_damp = 0.0f;
    float m_rate = 0.0f;
};
