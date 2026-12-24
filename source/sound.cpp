#include "sound.h"

#include <3ds.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "player.h"

namespace sound {

static const int kChannel = 1;  // the player uses 0
static const int kRate = 32000;
static const float kPi = 3.14159265f;

struct Clip {
    int16_t* data = nullptr;
    int samples = 0;
};
static Clip s_clips[(int)Fx::Count];
static ndspWaveBuf s_wave[2];  // alternated, so a cleared one is never reused at once
static int s_next = 0;
static bool s_ok = false, s_on = true;

// A tone gliding from f0 to f1 Hz, with a quick attack and an exponential fade.
static void tone(float* buf, int n, int at, float secs, float f0, float f1, float gain, float decay) {
    int len = (int)(secs * kRate);
    float phase = 0;
    for (int i = 0; i < len && at + i < n; ++i) {
        float t = (float)i / kRate;
        float f = f0 + (f1 - f0) * (t / secs);
        phase += 2 * kPi * f / kRate;
        float env = std::min(1.0f, t / 0.004f) * expf(-t * decay);
        // a little second harmonic makes it rounder than a pure sine
        buf[at + i] += gain * env * (sinf(phase) + 0.25f * sinf(2 * phase));
    }
}

static void make(Fx fx) {
    float secs = 0.1f;
    switch (fx) {
        case Fx::Move: secs = 0.05f; break;
        case Fx::Select: secs = 0.16f; break;
        case Fx::Back: secs = 0.14f; break;
        case Fx::Tab: secs = 0.12f; break;
        case Fx::Error: secs = 0.25f; break;
        case Fx::Intro: secs = 1.6f; break;
        default: break;
    }
    int n = (int)(secs * kRate);
    float* buf = new float[n]();
    switch (fx) {
        case Fx::Move: tone(buf, n, 0, 0.05f, 1750, 1650, 0.16f, 90); break;
        case Fx::Select:
            tone(buf, n, 0, 0.08f, 880, 880, 0.22f, 40);
            tone(buf, n, kRate * 6 / 100, 0.10f, 1320, 1320, 0.22f, 35);
            break;
        case Fx::Back:
            tone(buf, n, 0, 0.07f, 1180, 1180, 0.2f, 45);
            tone(buf, n, kRate * 5 / 100, 0.09f, 790, 790, 0.2f, 40);
            break;
        case Fx::Tab: tone(buf, n, 0, 0.12f, 1050, 1500, 0.18f, 30); break;
        case Fx::Error:
            tone(buf, n, 0, 0.11f, 330, 300, 0.25f, 18);
            tone(buf, n, kRate * 12 / 100, 0.13f, 300, 260, 0.25f, 18);
            break;
        case Fx::Intro: {  // rising chord: C E G C
            const float notes[] = {523.25f, 659.25f, 783.99f, 1046.5f};
            for (int i = 0; i < 4; ++i) tone(buf, n, kRate * i * 11 / 100, secs - i * 0.11f, notes[i], notes[i], 0.13f, 2.6f);
            tone(buf, n, 0, secs, 261.63f, 261.63f, 0.08f, 1.8f);  // soft low C under it
            break;
        }
        default: break;
    }
    Clip& c = s_clips[(int)fx];
    c.data = (int16_t*)linearAlloc(n * sizeof(int16_t));
    c.samples = c.data ? n : 0;
    for (int i = 0; i < c.samples; ++i) {
        float v = std::max(-1.0f, std::min(1.0f, buf[i]));
        c.data[i] = (int16_t)(v * 32000);
    }
    if (c.data) DSP_FlushDataCache(c.data, n * sizeof(int16_t));
    delete[] buf;
}

void init() {
    if (s_ok || !Player::audioAvailable()) return;
    for (int i = 0; i < (int)Fx::Count; ++i) make((Fx)i);
    ndspChnReset(kChannel);
    ndspChnSetInterp(kChannel, NDSP_INTERP_LINEAR);
    ndspChnSetRate(kChannel, (float)kRate);
    ndspChnSetFormat(kChannel, NDSP_FORMAT_MONO_PCM16);
    float mix[12] = {0};
    mix[0] = mix[1] = 0.8f;
    ndspChnSetMix(kChannel, mix);
    memset(s_wave, 0, sizeof s_wave);
    s_ok = true;
}

void exit() {
    if (!s_ok) return;
    ndspChnWaveBufClear(kChannel);
    for (Clip& c : s_clips) {
        if (c.data) linearFree(c.data);
        c = Clip();
    }
    s_ok = false;
}

void setEnabled(bool on) { s_on = on; }

void play(Fx fx) {
    if (!s_ok || !s_on) return;
    const Clip& c = s_clips[(int)fx];
    if (!c.data) return;
    ndspChnWaveBufClear(kChannel);  // a new sound cuts the last one
    ndspWaveBuf& w = s_wave[s_next];
    s_next ^= 1;
    memset(&w, 0, sizeof w);
    w.data_vaddr = c.data;
    w.nsamples = c.samples;
    ndspChnWaveBufAdd(kChannel, &w);
}

}  // namespace sound
