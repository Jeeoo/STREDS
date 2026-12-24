// The Old 3DS's MobiClip decoder: FFmpeg's, as optimized for the 3DS's ARM11 by Clownsec (brainphreak's
// clownsec-moflex-player, LGPL-2.1; see README.md here). FFmpeg's own decoder takes ~20 ms an eye on an Old 3DS:
// 3D (two eyes, 48 pictures a second) then only just keeps up and stutters.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MobiDec MobiDec;

typedef struct MobiPicture {
    const uint8_t* data[3];  // Y, U, V (4:2:0); valid until 5 more pictures are decoded
    int linesize[3];
} MobiPicture;

// w, h: the stream's size (multiples of 16). NULL if it can't.
MobiDec* mobidec_open(int w, int h);
// One packet (one picture). 1: a picture in *out; 0: none; < 0: an error (FFmpeg's codes).
int mobidec_decode(MobiDec* d, const uint8_t* data, int size, MobiPicture* out);
void mobidec_flush(MobiDec* d);
void mobidec_close(MobiDec* d);

#ifdef __cplusplus
}
#endif
