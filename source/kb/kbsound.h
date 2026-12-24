#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <3ds/types.h>
/* Sound (first use: the keyboard). The DSP plays short sounds made in code at start - no sound files. Needs the DSP
   firmware (sdmc:/3ds/dspfirm.cdc, made once with the DSP1 homebrew); without it everything here is silent and the
   log says so once. */
enum { SND_KEY, SND_KEY_SOFT, SND_SNAP, SND_COUNT };

int  snd_init(void);              /* 1 = sound works */
void snd_exit(void);
int  snd_ok(void);
void snd_play(int id);            /* a one-shot (overlapping ones are fine) */
/* the pen: call EVERY frame while the keyboard is open - how far the stylus moved this frame while swiping (pixels),
   or -1 when not swiping (-2 = the keyboard closed: silent at once). Silent when the stylus stands still; fades, never cuts. */
void snd_scratch(float pixels);

/* Build 143: sounds that play for ever (the ambience: sea, wind, grass, water). Slot i = DSP channel 4 + i. Each one
   gets a volume per side; it glides there in the DSP's own callback (about every 5 ms), so nothing clicks. startAt:
   the sample to start from (two slots playing the same sound half a sound apart are two different-sounding sides). */
#define SND_LOOPS 12
int  snd_loop_start(int i, const s16* pcm, u32 n, float rate, u32 startAt);   /* 1 = playing (silent until a volume) */
void snd_loop_volume(int i, float left, float right, float glide);           /* glide: 0..1 a callback (0.05 ~ 0.1 s) */
void snd_loop_rate(int i, float k);                                          /* playback speed x k (pitch) */
void snd_loop_filter(int i, int kind, float hz, float q);                    /* 0 off, 1 low pass, 2 high pass, 3 band pass */
void snd_loop_stop(int i);

#ifdef __cplusplus
}
#endif
