/* Sound, see sound.h */
#include "kbsound.h"
#include "kbdebug.h"
#include <3ds.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define RATE      22050
/* STREDS: channel 0 is the video player's, 1 the menu sounds' (source/sound.cpp) */
#define CH_SHOT0  2
#define N_SHOT    3                  /* channels 2..4 take turns for one-shots, so quick taps do not cut each other */
#define CH_SCR    5                  /* the pen scratch loop */

static int s_ok;
#define MAX_VAR   8                  /* recorded variants per sound, one picked at random each time */
static s16* s_buf[SND_COUNT][MAX_VAR]; static u32 s_len[SND_COUNT][MAX_VAR]; static float s_rate[SND_COUNT][MAX_VAR]; static int s_nvar[SND_COUNT];
static s16* s_scr; static u32 s_scrLen; static float s_scrBase = RATE;
static ndspWaveBuf s_wb[N_SHOT], s_scrWb;
static int s_next; static float s_scrVol, s_scrRate = 1;
static u32 s_rng = 0x9E3779B9u;

/* Build 143: the loop slots (ambience) */
#define CH_LOOP0  6
static ndspWaveBuf s_lHead[SND_LOOPS], s_lBody[SND_LOOPS];
static volatile float s_lTgt[SND_LOOPS][2], s_lGlide[SND_LOOPS]; static float s_lVol[SND_LOOPS][2], s_lRate[SND_LOOPS];
static volatile int s_lOn[SND_LOOPS];
static int s_lKind[SND_LOOPS]; static float s_lHz[SND_LOOPS], s_lQ[SND_LOOPS];

static float rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5; return (s_rng & 0xFFFFFF) / (float)0x800000 - 1.0f; }

static s16* alloc_pcm(u32 n) { return (s16*)linearAlloc(n * sizeof(s16)); }

static void finish(s16* out, float* f, u32 n, float peak)
{
    float m = 1e-6f; for (u32 i = 0; i < n; i++) if (fabsf(f[i]) > m) m = fabsf(f[i]);
    float g = peak * 32767.0f / m;
    for (u32 i = 0; i < n; i++) out[i] = (s16)(f[i] * g);
    DSP_FlushDataCache(out, n * sizeof(s16));
}

/* a key: a sharp tick on top of a small, dry body - like a good mechanical key, not a beep */
static void make_key(int id, float bright, float body, float peak)
{
    u32 n = RATE * 35 / 1000; float* f = (float*)calloc(n, sizeof(float)); float hp = 0, prev = 0;
    for (u32 i = 0; i < n; i++) {
        float t = i / (float)RATE;
        float nz = rnd(); hp = 0.85f * (hp + nz - prev); prev = nz;           /* bright noise */
        f[i] = hp * expf(-t / 0.0012f) * 0.9f
             + sinf(6.2831853f * 2600.0f * bright * t) * expf(-t / 0.0035f) * 0.45f
             + sinf(6.2831853f * 1150.0f * bright * t) * expf(-t / 0.0070f) * 0.35f
             + sinf(6.2831853f * 190.0f * body * t) * expf(-t / 0.0120f) * 0.40f;
    }
    s16* b = alloc_pcm(n); if (b) { finish(b, f, n, peak); s_buf[id][0] = b; s_len[id][0] = n; s_rate[id][0] = RATE; s_nvar[id] = 1; }
    free(f);
}

/* a swiped word lands: a crisp click and a short falling "pop" - snappier and rounder than a key */
static void make_snap(void)
{
    u32 n = RATE * 70 / 1000; float* f = (float*)calloc(n, sizeof(float)); float hp = 0, prev = 0, ph = 0;
    for (u32 i = 0; i < n; i++) {
        float t = i / (float)RATE;
        float nz = rnd(); hp = 0.8f * (hp + nz - prev); prev = nz;
        float fr = 700.0f + 900.0f * expf(-t / 0.012f);                        /* 1600 Hz falling to 700 */
        ph += 6.2831853f * fr / RATE;
        f[i] = hp * expf(-t / 0.0010f) * 1.0f
             + sinf(ph) * expf(-t / 0.018f) * 0.55f
             + sinf(6.2831853f * 150.0f * t) * expf(-t / 0.016f) * 0.45f;
    }
    s16* b = alloc_pcm(n); if (b) { finish(b, f, n, 0.7f); s_buf[SND_SNAP][0] = b; s_len[SND_SNAP][0] = n; s_rate[SND_SNAP][0] = RATE; s_nvar[SND_SNAP] = 1; }
    free(f);
}

/* a pen on paper: band-passed noise with a grainy, uneven texture; loops without a seam */
static void make_scratch(void)
{
    u32 n = RATE * 6 / 10; float* f = (float*)calloc(n, sizeof(float));
    float lp1 = 0, lp2 = 0, hp = 0, prev = 0, grain = 0.5f, gt = 0.5f;
    for (u32 i = 0; i < n; i++) {
        float nz = rnd();
        hp = 0.92f * (hp + nz - prev); prev = nz;                              /* cut the low rumble */
        lp1 += 0.55f * (hp - lp1); lp2 += 0.55f * (lp1 - lp2);                 /* soften the top */
        if ((i % 90) == 0) gt = 0.35f + 0.65f * (rnd() * 0.5f + 0.5f);          /* paper fibres: ~245 grains a second */
        grain += 0.02f * (gt - grain);
        f[i] = lp2 * grain;
    }
    u32 fade = RATE / 20;                                                       /* end blended into the start */
    for (u32 i = 0; i < fade; i++) { float a = i / (float)fade; f[i] = f[i] * a + f[n - fade + i] * (1 - a); }
    n -= fade;
    s_scr = alloc_pcm(n); s_scrLen = n; if (s_scr) finish(s_scr, f, n, 0.6f);
    free(f);
}

/* a recorded sound from romfs (tools/kbsounds.py writes them: 16-bit mono WAV) */
static s16* load_wav(const char* path, u32* n, float* rate)
{
    FILE* f = fopen(path, "rb"); if (!f) return NULL;
    u8 h[12]; s16* out = NULL; u32 fmtOk = 0;
    if (fread(h, 1, 12, f) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4)) {
        u8 ch[8];
        while (fread(ch, 1, 8, f) == 8) {
            u32 sz = ch[4] | ch[5] << 8 | ch[6] << 16 | (u32)ch[7] << 24;
            if (!memcmp(ch, "fmt ", 4)) {
                u8 fm[16]; if (sz < 16 || fread(fm, 1, 16, f) != 16) break;
                u32 r = fm[4] | fm[5] << 8 | fm[6] << 16 | (u32)fm[7] << 24;
                fmtOk = (fm[0] == 1 && fm[2] == 1 && fm[14] == 16); *rate = (float)r;
                fseek(f, sz - 16 + (sz & 1), SEEK_CUR);
            } else if (!memcmp(ch, "data", 4) && fmtOk) {
                out = alloc_pcm(sz / 2 + 1);
                if (out && fread(out, 1, sz, f) == sz) { *n = sz / 2; DSP_FlushDataCache(out, sz); }
                else if (out) { linearFree(out); out = NULL; }
                break;
            } else fseek(f, sz + (sz & 1), SEEK_CUR);
        }
    }
    fclose(f);
    return out;
}

static int load_set(int id, const char* base)       /* base.wav, or base_0.wav .. base_7.wav */
{
    char p[64]; u32 n; float r;
    for (int v = 0; v < MAX_VAR; v++) {
        snprintf(p, sizeof(p), "romfs:/snd/%s_%d.wav", base, v);
        s16* b = load_wav(p, &n, &r); if (!b) break;
        s_buf[id][s_nvar[id]] = b; s_len[id][s_nvar[id]] = n; s_rate[id][s_nvar[id]] = r; s_nvar[id]++;
    }
    if (!s_nvar[id]) { snprintf(p, sizeof(p), "romfs:/snd/%s.wav", base); s16* b = load_wav(p, &n, &r);
        if (b) { s_buf[id][0] = b; s_len[id][0] = n; s_rate[id][0] = r; s_nvar[id] = 1; } }
    return s_nvar[id];
}

static void chan(int ch, float rate)
{
    ndspChnReset(ch);
    ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
    ndspChnSetRate(ch, rate);
    ndspChnSetFormat(ch, NDSP_FORMAT_MONO_PCM16);
}

static void dsp_tick(void* arg);
int snd_init(void)
{
    Result r = ndspInit();
    if (R_FAILED(r)) { dbg_log("sound: off - no DSP firmware (sdmc:/3ds/dspfirm.cdc; make it once with the DSP1 homebrew) [%08lX]", (unsigned long)r); return 0; }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    /* recorded sounds (romfs:/snd, CC0, see romfs/snd/CREDITS.txt); made in code only if one is missing */
    int rec = 0;
    if (load_set(SND_KEY, "key")) rec++; else make_key(SND_KEY, 1.0f, 1.0f, 0.55f);
    if (load_set(SND_KEY_SOFT, "key_soft")) rec++; else make_key(SND_KEY_SOFT, 0.75f, 0.8f, 0.6f);   /* space, backspace, enter */
    if (load_set(SND_SNAP, "snap")) rec++; else make_snap();
    { u32 n; float r; s16* b = load_wav("romfs:/snd/pen.wav", &n, &r); if (b) { s_scr = b; s_scrLen = n; s_scrBase = r; rec++; } else make_scratch(); }
    for (int c = 0; c < N_SHOT; c++) chan(CH_SHOT0 + c, RATE);
    chan(CH_SCR, s_scrBase);
    float mix[12] = { 0 };
    if (s_scr) {
        memset(&s_scrWb, 0, sizeof(s_scrWb));
        s_scrWb.data_vaddr = s_scr; s_scrWb.nsamples = s_scrLen; s_scrWb.looping = true;
        ndspChnSetMix(CH_SCR, mix);                    /* starts silent, plays for ever; snd_scratch sets the volume */
        ndspChnWaveBufAdd(CH_SCR, &s_scrWb);
    }
    ndspSetCallback(dsp_tick, NULL);
    s_ok = 1;
    dbg_log("sound: on - %d of 4 keyboard sounds recorded (%d key variants), the rest made in code", rec, s_nvar[SND_KEY]);
    return 1;
}

void snd_exit(void)
{
    if (!s_ok) return;
    ndspSetCallback(NULL, NULL);
    for (int c = CH_SHOT0; c <= CH_SCR; c++) ndspChnWaveBufClear(c);
    for (int i = 0; i < SND_LOOPS; i++) if (s_lOn[i]) { s_lOn[i] = 0; ndspChnWaveBufClear(CH_LOOP0 + i); }
    ndspExit();
    for (int i = 0; i < SND_COUNT; i++) for (int v = 0; v < s_nvar[i]; v++) linearFree(s_buf[i][v]);
    if (s_scr) linearFree(s_scr);
    s_ok = 0;
}

int snd_ok(void) { return s_ok; }

void snd_play(int id)
{
    if (!s_ok || id < 0 || id >= SND_COUNT || !s_nvar[id]) return;
    static int lastVar[SND_COUNT];
    int v = 0;
    if (s_nvar[id] > 1) { v = (int)((rnd() * 0.5f + 0.5f) * s_nvar[id]) % s_nvar[id]; if (v == lastVar[id]) v = (v + 1) % s_nvar[id]; }
    lastVar[id] = v;
    int w = s_next, c = CH_SHOT0 + w; s_next = (s_next + 1) % N_SHOT;
    ndspChnWaveBufClear(c);
    ndspChnSetRate(c, s_rate[id][v] * (1.0f + rnd() * 0.03f));   /* no two clicks exactly alike */
    float vol = 0.68f + rnd() * 0.06f;
    float mix[12] = { vol, vol };
    ndspChnSetMix(c, mix);
    memset(&s_wb[w], 0, sizeof(s_wb[w]));
    s_wb[w].data_vaddr = s_buf[id][v]; s_wb[w].nsamples = s_len[id][v];
    ndspChnWaveBufAdd(c, &s_wb[w]);
}

/* the pen sound's volume and pitch glide in the DSP's own callback (about every 5 ms) instead of jumping once a
   frame (16.7 ms steps were audible as stutter) */
static volatile float s_scrTarget, s_rateTarget = 1;
static void dsp_tick(void* arg)
{
    (void)arg;
    for (int i = 0; i < SND_LOOPS; i++) {                 /* Build 143: the ambience loops glide to their volumes */
        if (!s_lOn[i]) continue;
        float g = s_lGlide[i], l = s_lVol[i][0], r = s_lVol[i][1];
        l += (s_lTgt[i][0] - l) * g; r += (s_lTgt[i][1] - r) * g;
        if (fabsf(l - s_lVol[i][0]) < 1e-6f && fabsf(r - s_lVol[i][1]) < 1e-6f) continue;
        s_lVol[i][0] = l; s_lVol[i][1] = r;
        float mix[12] = { l, r };
        ndspChnSetMix(CH_LOOP0 + i, mix);
    }
    if (!s_scr) return;
    s_scrVol += (s_scrTarget - s_scrVol) * (s_scrTarget > s_scrVol ? 0.10f : 0.07f);   /* ~50-70 ms glides */
    if (s_scrTarget == 0.0f && s_scrVol < 0.001f) s_scrVol = 0.0f;
    s_scrRate += (s_rateTarget - s_scrRate) * 0.04f;
    float mix[12] = { s_scrVol, s_scrVol };
    ndspChnSetMix(CH_SCR, mix);
    ndspChnSetRate(CH_SCR, s_scrBase * s_scrRate);
}

void snd_scratch(float px)
{
    if (!s_ok || !s_scr) return;
    /* call every frame. px = stylus movement this frame (pixels), -1 = not swiping, -2 = keyboard closed.
       Continuous, no cuts: the touch screen is read 60 times a second, so a slow stroke often moves 0 px in a frame;
       the speed is smoothed and a stop only counts after ~80 ms, then the sound fades.
       More dynamic: a slow, careful stroke is barely there, a fast swipe clearly louder (curved). */
    static float spd; static int still;
    if (px <= -2) { spd = 0; still = 99; s_scrTarget = 0; return; }
    if (px < 0) { spd *= 0.7f; still = 99; }
    else {
        spd += (px - spd) * 0.18f;                    /* smoother: the stylus speed jitters frame to frame */
        still = px > 0.3f ? 0 : still + 1;
    }
    s_scrTarget = (still > 5 || spd <= 0.6f) ? 0.0f : 0.56f * powf(fminf(1.0f, (spd - 0.6f) / 15.0f), 1.5f);   /* (quieter: was 0.7) */
    s_rateTarget = 0.85f + 0.35f * fminf(1.0f, fmaxf(0.0f, spd) / 12.0f);
}

/* ---------------------------------------------------------------- Build 143: loops for the ambience */
int snd_loop_start(int i, const s16* pcm, u32 n, float rate, u32 startAt)
{
    if (!s_ok || i < 0 || i >= SND_LOOPS || !pcm || n < 64) return 0;
    s_lOn[i] = 0;
    int ch = CH_LOOP0 + i;
    chan(ch, rate);
    float mix[12] = { 0 }; ndspChnSetMix(ch, mix);
    s_lVol[i][0] = s_lVol[i][1] = 0; s_lTgt[i][0] = s_lTgt[i][1] = 0; s_lGlide[i] = 0.05f; s_lRate[i] = rate;
    s_lKind[i] = 0; s_lHz[i] = 0; s_lQ[i] = 0;
    startAt %= n;
    memset(&s_lHead[i], 0, sizeof(ndspWaveBuf)); memset(&s_lBody[i], 0, sizeof(ndspWaveBuf));
    if (startAt) {                                        /* the rest of the sound once, then all of it for ever */
        s_lHead[i].data_vaddr = pcm + startAt; s_lHead[i].nsamples = n - startAt; s_lHead[i].looping = false;
        ndspChnWaveBufAdd(ch, &s_lHead[i]);
    }
    s_lBody[i].data_vaddr = pcm; s_lBody[i].nsamples = n; s_lBody[i].looping = true;
    ndspChnWaveBufAdd(ch, &s_lBody[i]);
    s_lOn[i] = 1;
    return 1;
}
void snd_loop_volume(int i, float l, float r, float glide)
{
    if (i < 0 || i >= SND_LOOPS) return;
    s_lTgt[i][0] = l < 0 ? 0 : l; s_lTgt[i][1] = r < 0 ? 0 : r;
    s_lGlide[i] = glide <= 0.001f ? 0.05f : glide > 1 ? 1 : glide;
}
void snd_loop_rate(int i, float k)
{
    if (!s_ok || i < 0 || i >= SND_LOOPS || !s_lOn[i]) return;
    ndspChnSetRate(CH_LOOP0 + i, s_lRate[i] * k);
}
void snd_loop_filter(int i, int kind, float hz, float q)
{
    if (!s_ok || i < 0 || i >= SND_LOOPS || !s_lOn[i]) return;
    float top = NDSP_SAMPLE_RATE * 0.45f;
    if (hz < 20) hz = 20;
    if (hz > top) hz = top;
    if (q < 0.3f) q = 0.3f;
    /* only when it really changed: each change is a message to the DSP */
    if (kind == s_lKind[i] && fabsf(hz - s_lHz[i]) < s_lHz[i] * 0.01f && fabsf(q - s_lQ[i]) < 0.01f) return;
    int ch = CH_LOOP0 + i;
    if (!kind) ndspChnIirBiquadSetEnable(ch, false);
    else {
        if (kind == 1) ndspChnIirBiquadSetParamsLowPassFilter(ch, hz, q);
        else if (kind == 2) ndspChnIirBiquadSetParamsHighPassFilter(ch, hz, q);
        else {   /* band pass made here: libctru's helper has b2 = +a (it should be -a), which lets the lows through loud */
            const float w0 = 6.2831853f * hz / NDSP_SAMPLE_RATE, al = sinf(w0) / (2.0f * q);
            ndspChnIirBiquadSetParamsCustomFilter(ch, 1.0f + al, -2.0f * cosf(w0), 1.0f - al, al, 0.0f, -al);
        }
        if (!s_lKind[i]) ndspChnIirBiquadSetEnable(ch, true);
    }
    s_lKind[i] = kind; s_lHz[i] = hz; s_lQ[i] = q;
}
void snd_loop_stop(int i)
{
    if (!s_ok || i < 0 || i >= SND_LOOPS || !s_lOn[i]) return;
    s_lOn[i] = 0;
    ndspChnWaveBufClear(CH_LOOP0 + i);
}
