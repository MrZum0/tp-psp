#pragma once

/* Minimal no-op Freeverb stub for Sony PSP (EnableReverb is disabled on PSP
 * for real-time Allegrex CPU performance). */
class revmodel {
public:
    void setwet(float) {}
    void setdry(float) {}
    void setroomsize(float) {}
    void setdamp(float) {}
    void setwidth(float) {}
    void setmode(float) {}
    void mute() {}
    float processreplace(const float*, const float*, float* outL, float* outR, long n, int, float) {
        if (outL) {
            for (long i = 0; i < n; ++i) outL[i] = 0.0f;
        }
        if (outR) {
            for (long i = 0; i < n; ++i) outR[i] = 0.0f;
        }
        return 0.0f;
    }
    float processmix(const float*, const float*, float*, float*, long, int, float) {
        return 0.0f;
    }
};
