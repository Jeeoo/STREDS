/*
 * H.264 (8 bits a sample) for the ARM11: FFmpeg has these only in plain C and for NEON, which the 3DS doesn't have.
 * Two or four pixels at a time with the ARMv6 media instructions: motion compensation (luma and chroma), the 4x4 and
 * 8x8 transforms and weighted prediction. The results are the same, bit for bit, as FFmpeg's C code (with
 * H264_ARM11_TEST plain C stands in for the instructions, to compare them on a PC).
 *
 * Part of STREDS's FFmpeg build (third_party/build_ffmpeg.sh copies it to libavcodec/arm/ and hooks it in).
 *
 * This file is free software; you can redistribute it and/or modify it under the terms of the GNU Lesser General
 * Public License as published by the Free Software Foundation; either version 2.1 of the License, or (at your option)
 * any later version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the
 * implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License
 * for more details.
 */
/* Small code: the ARM11 has 16 KB of instruction cache, and FFmpeg's -O3 made this file 88 KB. */
#if defined(__GNUC__) && !defined(H264_ARM11_TEST)
#pragma GCC optimize ("O2", "no-unroll-loops", "no-peel-loops", "no-split-loops", "no-unswitch-loops", "no-inline-functions", "no-ipa-cp-clone")
#endif
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint32_t u32;

/* ---- the instructions: a word is two 16-bit lanes ---- */
#ifdef H264_ARM11_TEST
#define KERNEL static
typedef u32 pair;
#define INLINE static __forceinline
INLINE void AHEAD(const void *p) { (void)p; }
INLINE u32 LD(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
INLINE void ST(void *p, u32 v) { memcpy(p, &v, 4); }
INLINE u32 lanes(int lo, int hi) { return (u32)(lo & 0xffff) | (u32)hi << 16; }
#define LO(x) ((int)(int16_t)(x))
#define HI(x) ((int)(int16_t)((x) >> 16))
INLINE int sat(int v, int bits) { int top = (1 << bits) - 1; return v < 0 ? 0 : v > top ? top : v; }
INLINE u32 UXTB16(u32 a) { return a & 0x00ff00ff; }
INLINE u32 UXTB16_R8(u32 a) { return (a >> 8) & 0x00ff00ff; }
INLINE u32 SADD16(u32 a, u32 b) { return lanes(LO(a) + LO(b), HI(a) + HI(b)); }
INLINE u32 SSUB16(u32 a, u32 b) { return lanes(LO(a) - LO(b), HI(a) - HI(b)); }
INLINE u32 SHADD16(u32 a, u32 b) { return lanes((LO(a) + LO(b)) >> 1, (HI(a) + HI(b)) >> 1); }
INLINE u32 USAT16_13(u32 a) { return lanes(sat(LO(a), 13), sat(HI(a), 13)); }
INLINE u32 USAT16_8(u32 a) { return lanes(sat(LO(a), 8), sat(HI(a), 8)); }
INLINE u32 UQADD8(u32 a, u32 b) { u32 r = 0; for (int i = 0; i < 32; i += 8) r |= (u32)sat((int)(a >> i & 255) + (int)(b >> i & 255), 8) << i; return r; }
INLINE u32 UQSUB8(u32 a, u32 b) { u32 r = 0; for (int i = 0; i < 32; i += 8) r |= (u32)sat((int)(a >> i & 255) - (int)(b >> i & 255), 8) << i; return r; }
INLINE u32 PKHBT(u32 a, u32 b) { return (a & 0xffff) | b << 16; }           /* a's low, b's low */
INLINE u32 PKHTB(u32 a, u32 b) { return (a & 0xffff0000u) | b >> 16; }      /* (low) b's high, (high) a's high */
INLINE u32 SMLAD(u32 a, u32 b, u32 c) { return (u32)(LO(a) * LO(b) + HI(a) * HI(b)) + c; }
INLINE u32 UXTAH(u32 a, u32 b) { return a + (b & 0xffff); }
INLINE u32 USAT8_ASR10(u32 a) { return (u32)sat((int)a >> 10, 8); }
INLINE u32 USAT8(u32 a) { return (u32)sat((int)a, 8); }
#else
#include "libavutil/attributes.h"
#define KERNEL static av_noinline
typedef u32 __attribute__((may_alias)) pair;  /* (two of a block's 16-bit numbers) */
#define INLINE static av_always_inline
struct unaligned32 { u32 v; } __attribute__((packed, may_alias));
/* one load or store at any address, as FFmpeg's own ARMv6 code does (the compiler would take four, a byte each) */
INLINE u32 LD(const void *p) { u32 v; __asm__("ldr %0, %1" : "=r"(v) : "m"(*(const struct unaligned32 *)p)); return v; }
INLINE void ST(void *p, u32 v) { __asm__("str %1, %0" : "=m"(*(struct unaligned32 *)p) : "r"(v)); }
/* fetch the 32 bytes around p into the cache while the work goes on (any address is allowed) */
INLINE void AHEAD(const void *p) { __asm__ volatile("pld [%0]" : : "r"(p)); }
#define ONE(name, ins) INLINE u32 name(u32 a) { u32 r; __asm__(ins : "=r"(r) : "r"(a)); return r; }
#define TWO(name, ins) INLINE u32 name(u32 a, u32 b) { u32 r; __asm__(ins : "=r"(r) : "r"(a), "r"(b)); return r; }
ONE(UXTB16, "uxtb16 %0, %1")
ONE(UXTB16_R8, "uxtb16 %0, %1, ror #8")
TWO(SADD16, "sadd16 %0, %1, %2")
TWO(SSUB16, "ssub16 %0, %1, %2")
TWO(SHADD16, "shadd16 %0, %1, %2")
ONE(USAT16_13, "usat16 %0, #13, %1")
ONE(USAT16_8, "usat16 %0, #8, %1")
TWO(UQADD8, "uqadd8 %0, %1, %2")
TWO(UQSUB8, "uqsub8 %0, %1, %2")
TWO(PKHBT, "pkhbt %0, %1, %2, lsl #16")
TWO(PKHTB, "pkhtb %0, %1, %2, asr #16")
INLINE u32 SMLAD(u32 a, u32 b, u32 c) { u32 r; __asm__("smlad %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(c)); return r; }
TWO(UXTAH, "uxtah %0, %1, %2")
ONE(USAT8_ASR10, "usat %0, #8, %1, asr #10")
ONE(USAT8, "usat %0, #8, %1")
#endif

/* 0: FFmpeg's plain code instead (to compare the two), read when a decoder opens and by each transform. 2 added: the
 * light mixing below is allowed (AV_CODEC_FLAG2_FAST, more than 432 pixels wide, pictures no other one is made from) */
extern int ff_h264_arm11;
int ff_h264_arm11 = 3;

#define BYTES 0x00ff00ffu
#define BOTH(v) ((u32)(v) * 0x00010001u)

/* four averages, halves up */
INLINE u32 mean(u32 a, u32 b) { return (a | b) - (((a ^ b) & 0xfefefefeu) >> 1); }

/* ---- luma: the six-tap filter (1 -5 20 20 -5 1) ---- */

/* two pixels: (A - 5B + 20C + 20D - 5E + F + 16) >> 5, kept to 0..255 */
INLINE u32 six(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f)
{
    u32 cd = c + d, be = b + e;
    cd += cd << 2;
    be += be << 2;
    return (USAT16_13(SSUB16(a + f + (cd << 2) + BOTH(16), be)) >> 5) & BYTES;
}

/* the same before rounding, 2560 more so that it is never negative (0..13270) */
INLINE u32 six_raw(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f)
{
    u32 x = ((c + d) << 2) - (b + e);  /* (a borrow between the lanes evens out: the sums are exact) */
    return x + (x << 2) + a + f + BOTH(2560);
}

/* two pixels from six rows of six_raw: the second filter, rounding by 10 bits, 2560 * 32 taken off again */
INLINE u32 six_two(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f)
{
    const u32 k = (20 & 0xffff) | (u32)-5 << 16, off = (u32)(512 - 2560 * 32);
    u32 cd = c + d, be = b + e, af = a + f;
    u32 lo = USAT8_ASR10(SMLAD(PKHBT(cd, be), k, UXTAH(off, af)));
    u32 hi = USAT8_ASR10(SMLAD(PKHTB(be, cd), k, off + (af >> 16)));
    return lo | hi << 16;
}

/* four finished pixels: averaged with another picture's (two), with what is there (avg) */
#define OUT(d, v, o, two, avg) do { u32 v_ = (v); \
    if (two) v_ = mean(v_, LD(o)); \
    if (avg) v_ = mean(v_, LD(d)); \
    ST(d, v_); } while (0)

INLINE void across(uint8_t *d, ptrdiff_t ds, const uint8_t *s, ptrdiff_t ss, const uint8_t *o, ptrdiff_t os, int n, int two, int avg)
{
    int y = n;
    do {
        u32 w = LD(s - 2), a = UXTB16(w), b = UXTB16_R8(w), c, e, f, g, h;
        int x = 0;
        w = LD(s);
        AHEAD(s + 2 * ss - 2);
        if (n == 16) AHEAD(s + 2 * ss + 18);
        c = UXTB16(w), h = UXTB16_R8(w);
        do {
            u32 v, dd = h;
            w = LD(s + x + 2);
            e = UXTB16(w), f = UXTB16_R8(w);
            w = LD(s + x + 4);
            g = UXTB16(w), h = UXTB16_R8(w);
            v = six(a, b, c, dd, e, f) | six(b, c, dd, e, f, g) << 8;
            OUT(d + x, v, o + x, two, avg);
            a = e, b = f, c = g;
            x += 4;
        } while (x < n);
        d += ds, s += ss;
        if (two) o += os;
    } while (--y);
}

INLINE void down(uint8_t *d, ptrdiff_t ds, const uint8_t *s, ptrdiff_t ss, const uint8_t *o, ptrdiff_t os, int n, int two, int avg)
{
    int x = 0;
    u32 even[16];
    s -= 2 * ss;
    do {
        const uint8_t *p = s + x;
        uint8_t *q = d + x;
        const uint8_t *r = o + x;
        u32 a, b, c, dd, e, f;
        int y = 0;
        AHEAD(p + ss), AHEAD(p + 2 * ss);
        a = UXTB16(LD(p)), p += ss, b = UXTB16(LD(p)), p += ss, AHEAD(p + ss), c = UXTB16(LD(p)), p += ss, AHEAD(p + ss), dd = UXTB16(LD(p)), p += ss;
        AHEAD(p + ss), e = UXTB16(LD(p)), p += ss;
        do {  /* (two rows a turn: half the moves) */
            AHEAD(p + 2 * ss);
            f = UXTB16(LD(p)), p += ss;
            even[y++] = six(a, b, c, dd, e, f);
            AHEAD(p + 2 * ss);
            a = UXTB16(LD(p)), p += ss;
            even[y++] = six(b, c, dd, e, f, a);
            { u32 t = a; a = c, b = dd, c = e, dd = f, e = t; }
        } while (y < n);
        p = s + x;
        a = UXTB16_R8(LD(p)), p += ss, b = UXTB16_R8(LD(p)), p += ss, c = UXTB16_R8(LD(p)), p += ss, dd = UXTB16_R8(LD(p)), p += ss;
        e = UXTB16_R8(LD(p)), p += ss;
        y = 0;
        do {
            f = UXTB16_R8(LD(p)), p += ss;
            OUT(q, even[y++] | six(a, b, c, dd, e, f) << 8, r, two, avg);
            q += ds;
            if (two) r += os;
            a = UXTB16_R8(LD(p)), p += ss;
            OUT(q, even[y++] | six(b, c, dd, e, f, a) << 8, r, two, avg);
            q += ds;
            if (two) r += os;
            { u32 t = a; a = c, b = dd, c = e, dd = f, e = t; }
        } while (y < n);
        x += 4;
    } while (x < n);
}

INLINE void both(uint8_t *d, ptrdiff_t ds, const uint8_t *s, ptrdiff_t ss, const uint8_t *o, ptrdiff_t os, int n, int two, int avg)
{
    u32 tmp[4][2][21], even[16];  /* four columns of pixels, even and odd ones, row by row */
    int y = 0, x;
    s -= 2 * ss;
    do {
        u32 w = LD(s - 2), a = UXTB16(w), b = UXTB16_R8(w), c, e, f, g, h;
        w = LD(s);
        AHEAD(s + 2 * ss - 2);
        if (n == 16) AHEAD(s + 2 * ss + 18);
        c = UXTB16(w), h = UXTB16_R8(w);
        x = 0;
        do {
            u32 dd = h;
            w = LD(s + x + 2);
            e = UXTB16(w), f = UXTB16_R8(w);
            w = LD(s + x + 4);
            g = UXTB16(w), h = UXTB16_R8(w);
            tmp[x >> 2][0][y] = six_raw(a, b, c, dd, e, f);
            tmp[x >> 2][1][y] = six_raw(b, c, dd, e, f, g);
            a = e, b = f, c = g;
            x += 4;
        } while (x < n);
        s += ss;
    } while (++y < n + 5);
    x = 0;
    do {
        const u32 *p = tmp[x >> 2][0];
        uint8_t *q = d + x;
        const uint8_t *r = o + x;
        u32 a = p[0], b = p[1], c = p[2], dd = p[3], e = p[4], f;
        y = 0;
        do {
            f = p[y + 5];
            even[y] = six_two(a, b, c, dd, e, f);
            a = b, b = c, c = dd, dd = e, e = f;
        } while (++y < n);
        p = tmp[x >> 2][1];
        a = p[0], b = p[1], c = p[2], dd = p[3], e = p[4];
        y = 0;
        do {
            f = p[y + 5];
            OUT(q, even[y] | six_two(a, b, c, dd, e, f) << 8, r, two, avg);
            q += ds;
            if (two) r += os;
            a = b, b = c, c = dd, dd = e, e = f;
        } while (++y < n);
        x += 4;
    } while (x < n);
}

#define KERNELS(name) \
KERNEL void name##_put(uint8_t *d, ptrdiff_t ds, const uint8_t *s, ptrdiff_t ss, int n) { name(d, ds, s, ss, s, 0, n, 0, 0); } \
KERNEL void name##_avg(uint8_t *d, ptrdiff_t ds, const uint8_t *s, ptrdiff_t ss, int n) { name(d, ds, s, ss, s, 0, n, 0, 1); } \
KERNEL void name##_put2(uint8_t *d, ptrdiff_t ds, const uint8_t *s, ptrdiff_t ss, int n, const uint8_t *o, ptrdiff_t os) { name(d, ds, s, ss, o, os, n, 1, 0); } \
KERNEL void name##_avg2(uint8_t *d, ptrdiff_t ds, const uint8_t *s, ptrdiff_t ss, int n, const uint8_t *o, ptrdiff_t os) { name(d, ds, s, ss, o, os, n, 1, 1); }
KERNELS(across)
KERNELS(down)
KERNELS(both)

/* whole pixels: a copy, or averaged with what is there */
INLINE void same(uint8_t *d, const uint8_t *s, ptrdiff_t st, int n, int avg)
{
    int y = n;
    do {
        int x = 0;
        AHEAD(s + 2 * st);
        if (n == 16) AHEAD(s + 2 * st + 15);
        do OUT(d + x, LD(s + x), s, 0, avg); while ((x += 4) < n);
        d += st, s += st;
    } while (--y);
}

/* the quarter positions (mcXY: X quarters right, Y quarters down) */
#define IS_put 0
#define IS_avg 1
#define HALF u32 half[64]; uint8_t *t = (uint8_t *)half
#define MC(OP, N) \
static void OP##N##_mc00(uint8_t *d, const uint8_t *s, ptrdiff_t st) { same(d, s, st, N, IS_##OP); } \
static void OP##N##_mc10(uint8_t *d, const uint8_t *s, ptrdiff_t st) { across_##OP##2(d, st, s, st, N, s, st); } \
static void OP##N##_mc20(uint8_t *d, const uint8_t *s, ptrdiff_t st) { across_##OP(d, st, s, st, N); } \
static void OP##N##_mc30(uint8_t *d, const uint8_t *s, ptrdiff_t st) { across_##OP##2(d, st, s, st, N, s + 1, st); } \
static void OP##N##_mc01(uint8_t *d, const uint8_t *s, ptrdiff_t st) { down_##OP##2(d, st, s, st, N, s, st); } \
static void OP##N##_mc02(uint8_t *d, const uint8_t *s, ptrdiff_t st) { down_##OP(d, st, s, st, N); } \
static void OP##N##_mc03(uint8_t *d, const uint8_t *s, ptrdiff_t st) { down_##OP##2(d, st, s, st, N, s + st, st); } \
static void OP##N##_mc11(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; across_put(t, N, s, st, N); down_##OP##2(d, st, s, st, N, t, N); } \
static void OP##N##_mc31(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; across_put(t, N, s, st, N); down_##OP##2(d, st, s + 1, st, N, t, N); } \
static void OP##N##_mc13(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; across_put(t, N, s + st, st, N); down_##OP##2(d, st, s, st, N, t, N); } \
static void OP##N##_mc33(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; across_put(t, N, s + st, st, N); down_##OP##2(d, st, s + 1, st, N, t, N); } \
static void OP##N##_mc22(uint8_t *d, const uint8_t *s, ptrdiff_t st) { both_##OP(d, st, s, st, N); } \
static void OP##N##_mc21(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; across_put(t, N, s, st, N); both_##OP##2(d, st, s, st, N, t, N); } \
static void OP##N##_mc23(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; across_put(t, N, s + st, st, N); both_##OP##2(d, st, s, st, N, t, N); } \
static void OP##N##_mc12(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; down_put(t, N, s, st, N); both_##OP##2(d, st, s, st, N, t, N); } \
static void OP##N##_mc32(uint8_t *d, const uint8_t *s, ptrdiff_t st) { HALF; down_put(t, N, s + 1, st, N); both_##OP##2(d, st, s, st, N, t, N); }
MC(put, 16)
MC(put, 8)
MC(put, 4)
MC(avg, 16)
MC(avg, 8)
MC(avg, 4)

typedef void (*h264_luma_fn)(uint8_t *d, const uint8_t *s, ptrdiff_t st);
#define ROW(p) {p##_mc00, p##_mc10, p##_mc20, p##_mc30, p##_mc01, p##_mc11, p##_mc21, p##_mc31, \
                p##_mc02, p##_mc12, p##_mc22, p##_mc32, p##_mc03, p##_mc13, p##_mc23, p##_mc33}
/* [put, avg][16, 8, 4][x + 4y] */
extern const h264_luma_fn ff_h264_arm11_luma[2][3][16];
const h264_luma_fn ff_h264_arm11_luma[2][3][16] = {{ROW(put16), ROW(put8), ROW(put4)}, {ROW(avg16), ROW(avg8), ROW(avg4)}};

/* ---- chroma: between four pixels, in eighths ---- */

INLINE void chroma(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int x, int y, int w, int avg)
{
    int i = 0;
    do {
        const uint8_t *p = s + i;
        uint8_t *q = d + i;
        int n = h;
        if (y) {
            u32 v, e0, o0;
            AHEAD(p + st), AHEAD(p + 2 * st);
            v = LD(p), e0 = UXTB16(v), o0 = UXTB16_R8(v);
            if (x) {
                u32 r = LD(p + 1);
                e0 = (e0 << 3) + x * (o0 - e0);
                o0 = (o0 << 3) + x * (UXTB16_R8(r) - o0);
            }
            do {
                u32 e1, o1, a, b;
                p += st;
                AHEAD(p + 2 * st);
                v = LD(p), e1 = UXTB16(v), o1 = UXTB16_R8(v);
                if (x) {
                    u32 r = LD(p + 1);
                    e1 = (e1 << 3) + x * (o1 - e1);
                    o1 = (o1 << 3) + x * (UXTB16_R8(r) - o1);
                    a = ((e0 << 3) + y * (e1 - e0) + BOTH(32)) >> 6 & BYTES;
                    b = ((o0 << 3) + y * (o1 - o0) + BOTH(32)) >> 6 & BYTES;
                } else {
                    a = ((e0 << 3) + y * (e1 - e0) + BOTH(4)) >> 3 & BYTES;
                    b = ((o0 << 3) + y * (o1 - o0) + BOTH(4)) >> 3 & BYTES;
                }
                OUT(q, a | b << 8, q, 0, avg);
                q += st;
                e0 = e1, o0 = o1;
            } while (--n);
        } else {
            do {
                u32 v = LD(p);
                AHEAD(p + 2 * st);
                if (x) {
                    u32 r = LD(p + 1), e = UXTB16(v), o = UXTB16_R8(v);
                    e = ((e << 3) + x * (o - e) + BOTH(4)) >> 3 & BYTES;
                    o = ((o << 3) + x * (UXTB16_R8(r) - o) + BOTH(4)) >> 3 & BYTES;
                    v = e | o << 8;
                }
                OUT(q, v, q, 0, avg);
                p += st, q += st;
            } while (--n);
        }
        i += 4;
    } while (i < w);
}
#define CHROMA(name, w, avg) \
void name(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int x, int y); \
void name(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int x, int y) { chroma(d, s, st, h, x, y, w, avg); }
CHROMA(ff_h264_arm11_chroma_put8, 8, 0)
CHROMA(ff_h264_arm11_chroma_put4, 4, 0)
CHROMA(ff_h264_arm11_chroma_avg8, 8, 1)
CHROMA(ff_h264_arm11_chroma_avg4, 4, 1)

/* ---- light: two pixels mixed where the standard takes six, thirty-six or (colours) four ----
 * Only for pictures that no other picture is made from, so the difference is gone with the next one (see
 * third_party/build_ffmpeg.sh for when). a counts three quarters (quarter), or as much as b. */
INLINE void mix(uint8_t *d, const uint8_t *a, const uint8_t *b, ptrdiff_t st, int w, int h, int quarter, int avg)
{
    do {
        int x = 0;
        AHEAD(a + 2 * st);
        if (w == 16) AHEAD(a + 2 * st + 16);
        do {
            u32 p = LD(a + x), v = mean(p, LD(b + x));
            if (quarter) v = mean(v, p);
            OUT(d + x, v, a, 0, avg);
        } while ((x += 4) < w);
        d += st, a += st, b += st;
    } while (--h);
}
KERNEL void mix_put(uint8_t *d, const uint8_t *a, const uint8_t *b, ptrdiff_t st, int w, int h, int quarter)
{ if (quarter) mix(d, a, b, st, w, h, 1, 0); else mix(d, a, b, st, w, h, 0, 0); }
KERNEL void mix_avg(uint8_t *d, const uint8_t *a, const uint8_t *b, ptrdiff_t st, int w, int h, int quarter)
{ if (quarter) mix(d, a, b, st, w, h, 1, 1); else mix(d, a, b, st, w, h, 0, 1); }

/* per position (x + 4y, quarters): a's and b's place (1: a pixel right, 2: a row down), and whether a counts more */
static const uint8_t mix_at[16] = {0 /* a copy */, 0 | 1 << 2 | 16, 0 | 1 << 2, 1 | 0 << 2 | 16,
                                   0 | 2 << 2 | 16, 0 | 3 << 2 | 16, 0 | 1 << 2, 1 | 2 << 2 | 16,
                                   0 | 2 << 2, 0 | 2 << 2, 0 | 3 << 2, 1 | 3 << 2,
                                   2 | 0 << 2 | 16, 2 | 1 << 2 | 16, 2 | 3 << 2, 3 | 0 << 2 | 16};
#define PLACE(s, st, k) ((s) + ((k) & 1) + ((k) & 2 ? (st) : 0))
#define LIGHT(OP, N, Q) static void light_##OP##N##_##Q(uint8_t *d, const uint8_t *s, ptrdiff_t st) \
{ mix_##OP(d, PLACE(s, st, mix_at[Q]), PLACE(s, st, mix_at[Q] >> 2), st, N, N, mix_at[Q] >> 4); }
#define LIGHTS(OP, N) LIGHT(OP, N, 1) LIGHT(OP, N, 2) LIGHT(OP, N, 3) LIGHT(OP, N, 4) LIGHT(OP, N, 5) LIGHT(OP, N, 7) \
    LIGHT(OP, N, 8) LIGHT(OP, N, 10) LIGHT(OP, N, 11) LIGHT(OP, N, 12) LIGHT(OP, N, 13) LIGHT(OP, N, 14) LIGHT(OP, N, 15)
LIGHTS(put, 16) LIGHTS(put, 8) LIGHTS(put, 4) LIGHTS(avg, 16) LIGHTS(avg, 8) LIGHTS(avg, 4)
#define LROW(p) {p##_mc00, light_##p##_1, light_##p##_2, light_##p##_3, light_##p##_4, light_##p##_5, light_##p##_2, light_##p##_7, \
                 light_##p##_8, light_##p##_8, light_##p##_10, light_##p##_11, light_##p##_12, light_##p##_13, light_##p##_14, light_##p##_15}
extern const h264_luma_fn ff_h264_arm11_light[2][3][16];
const h264_luma_fn ff_h264_arm11_light[2][3][16] = {{LROW(put16), LROW(put8), LROW(put4)}, {LROW(avg16), LROW(avg8), LROW(avg4)}};

/* the colours: the nearest quarter position */
INLINE void light_chroma(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int x, int y, int w, int avg)
{
    int at;
    const uint8_t *a, *b;
    x = (x + 1) >> 1, y = (y + 1) >> 1;
    if (x == 4) s++, x = 0;
    if (y == 4) s += st, y = 0;
    at = mix_at[x + 4 * y];
    a = PLACE(s, st, at), b = PLACE(s, st, at >> 2);
    if (w > 2) {
        if (avg) mix_avg(d, a, b, st, w, h, at >> 4);
        else mix_put(d, a, b, st, w, h, at >> 4);
        return;
    }
    do {
        int i;
        for (i = 0; i < 2; i++) {
            int v = (a[i] + b[i] + 1) >> 1;
            if (at >> 4) v = (v + a[i] + 1) >> 1;
            d[i] = (uint8_t)(avg ? (d[i] + v + 1) >> 1 : v);
        }
        d += st, a += st, b += st;
    } while (--h);
}
#define LCHROMA(name, w, avg) static void name(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int x, int y) { light_chroma(d, s, st, h, x, y, w, avg); }
LCHROMA(light_c_put8, 8, 0)
LCHROMA(light_c_put4, 4, 0)
LCHROMA(light_c_put2, 2, 0)
LCHROMA(light_c_avg8, 8, 1)
LCHROMA(light_c_avg4, 4, 1)
LCHROMA(light_c_avg2, 2, 1)
typedef void (*h264_chroma_fn)(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int x, int y);
extern const h264_chroma_fn ff_h264_arm11_light_chroma[2][4];
const h264_chroma_fn ff_h264_arm11_light_chroma[2][4] = {{light_c_put8, light_c_put4, light_c_put2, 0}, {light_c_avg8, light_c_avg4, light_c_avg2, 0}};

/* ---- weighted prediction of two pictures: (s * ws + d * wd + offset) >> (log2 + 1) ---- */

INLINE void biweight_mix(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int sh, int wd, int ws, u32 half, int w)
{
    do {
        int x = 0;
        do {
            u32 a = LD(s + x), b = LD(d + x), e = UXTB16(a) * ws + half, o = UXTB16_R8(a) * ws + half;
            e = (e + UXTB16(b) * wd) >> sh & BYTES;
            o = (o + UXTB16_R8(b) * wd) >> sh & BYTES;
            ST(d + x, e | o << 8);
            x += 4;
        } while (x < w);
        d += st, s += st;
    } while (--h);
}

INLINE void biweight(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int log2, int wd, int ws, int offset, int w)
{
    const u32 k = (u32)(ws & 0xffff) | (u32)wd << 16, off = (u32)((offset + 1) | 1) << log2;
    const int sh = log2 + 1;
    if (!offset && ws >= 0 && wd >= 0 && ws + wd <= 1 << sh && sh <= 8) {
        /* a plain mix (nearly always): it stays within 0..255 and 16 bits, so two pixels fit in one multiplication */
        const u32 half = BOTH(1 << log2);
        if (sh == 6) biweight_mix(d, s, st, h, 6, wd, ws, half, w);
        else biweight_mix(d, s, st, h, sh, wd, ws, half, w);
        return;
    }
    do {
        int x = 0;
        do {
            u32 a = LD(s + x), b = LD(d + x), ae = UXTB16(a), be = UXTB16(b), ao = UXTB16_R8(a), bo = UXTB16_R8(b), v;
            v = USAT8((u32)((int)SMLAD(PKHBT(ae, be), k, off) >> sh));
            v |= USAT8((u32)((int)SMLAD(PKHTB(be, ae), k, off) >> sh)) << 16;
            v |= USAT8((u32)((int)SMLAD(PKHBT(ao, bo), k, off) >> sh)) << 8;
            v |= USAT8((u32)((int)SMLAD(PKHTB(bo, ao), k, off) >> sh)) << 24;
            ST(d + x, v);
            x += 4;
        } while (x < w);
        d += st, s += st;
    } while (--h);
}
#define BIWEIGHT(name, w) \
void name(uint8_t *d, uint8_t *s, ptrdiff_t st, int h, int log2, int wd, int ws, int offset); \
void name(uint8_t *d, uint8_t *s, ptrdiff_t st, int h, int log2, int wd, int ws, int offset) { biweight(d, s, st, h, log2, wd, ws, offset, w); }
BIWEIGHT(ff_h264_arm11_biweight16, 16)
BIWEIGHT(ff_h264_arm11_biweight8, 8)
BIWEIGHT(ff_h264_arm11_biweight4, 4)

/* one picture alone: ((s * weight + half) >> log2) + offset, kept to 0..255 */
INLINE void weight(uint8_t *d, ptrdiff_t st, int h, int log2, int wt, int offset, int w)
{
    const int off = offset * (1 << log2) + (log2 ? 1 << (log2 - 1) : 0);
    const int up = off < 0 ? (-off + (1 << log2) - 1) >> log2 : 0;  /* more before the shift, taken off again after it */
    const int base = off + (up << log2);
    if (wt >= 0 && 255 * wt + base < 65536 && (255 * wt + base) >> log2 < 32768) {
        const u32 add = BOTH(base), mask = BOTH(0xffff >> log2), back = BOTH(up);
        do {
            int x = 0;
            do {
                u32 v = LD(d + x), e = (UXTB16(v) * wt + add) >> log2 & mask, o = (UXTB16_R8(v) * wt + add) >> log2 & mask;
                ST(d + x, USAT16_8(SSUB16(e, back)) | USAT16_8(SSUB16(o, back)) << 8);
                x += 4;
            } while (x < w);
            d += st;
        } while (--h);
        return;
    }
    do {
        int x = 0;
        do d[x] = (uint8_t)USAT8((u32)((d[x] * wt + off) >> log2)); while (++x < w);
        d += st;
    } while (--h);
}
#define WEIGHT(name, w) \
void name(uint8_t *d, ptrdiff_t st, int h, int log2, int wt, int offset); \
void name(uint8_t *d, ptrdiff_t st, int h, int log2, int wt, int offset) { weight(d, st, h, log2, wt, offset, w); }
WEIGHT(ff_h264_arm11_weight16, 16)
WEIGHT(ff_h264_arm11_weight8, 8)
WEIGHT(ff_h264_arm11_weight4, 4)

/* ---- the transforms: 16 bits hold every step of a valid video (the standard says so) ---- */

INLINE u32 shr1(u32 a) { return SHADD16(a, 0); }
INLINE u32 shr2(u32 a) { return shr1(shr1(a)); }

/* two pixels (every other one of four) plus v >> 6, kept to 0..255 */
INLINE u32 add6(u32 px, u32 v)
{
    return USAT16_8(SSUB16(px + (((v ^ 0x80008000u) >> 6) & 0x03ff03ffu), BOTH(512)));
}
INLINE void add_row(uint8_t *d, u32 even, u32 odd)
{
    u32 v = LD(d);
    ST(d, add6(UXTB16(v), even) | add6(UXTB16_R8(v), odd) << 8);
}

void ff_h264_arm11_idct(uint8_t *dst, int16_t *block, int stride);
void ff_h264_arm11_idct(uint8_t *dst, int16_t *block, int stride)
{
    u32 r[4][2], out[4][2];
    pair *b = (pair *)block;  /* (FFmpeg keeps them on 16 bytes) */
    int i;
    block[0] += 32;
    for (i = 0; i < 2; i++) {
        u32 b0 = b[i], b1 = b[i + 2], b2 = b[i + 4], b3 = b[i + 6];
        u32 z0 = SADD16(b0, b2), z1 = SSUB16(b0, b2), z2 = SSUB16(shr1(b1), b3), z3 = SADD16(b1, shr1(b3));
        r[0][i] = SADD16(z0, z3);
        r[1][i] = SADD16(z1, z2);
        r[2][i] = SSUB16(z1, z2);
        r[3][i] = SSUB16(z0, z3);
    }
    /* turned: the lanes hold columns 0 and 2, then 1 and 3, as the picture's bytes come out */
    for (i = 0; i < 2; i++) {
        u32 p = r[i][0], q = r[i + 2][0], s = r[i][1], t = r[i + 2][1];
        u32 b0 = PKHBT(p, q), b1 = PKHTB(q, p), b2 = PKHBT(s, t), b3 = PKHTB(t, s);
        u32 z0 = SADD16(b0, b2), z1 = SSUB16(b0, b2), z2 = SSUB16(shr1(b1), b3), z3 = SADD16(b1, shr1(b3));
        out[0][i] = SADD16(z0, z3);
        out[1][i] = SADD16(z1, z2);
        out[2][i] = SSUB16(z1, z2);
        out[3][i] = SSUB16(z0, z3);
    }
    for (i = 0; i < 4; i++, dst += stride) add_row(dst, out[i][0], out[i][1]);
    memset(block, 0, 32);
}

/* eight values in, eight out, two columns at a time */
#define EIGHT(b, o) do { \
    u32 a0 = SADD16(b(0), b(4)), a2 = SSUB16(b(0), b(4)), a4 = SSUB16(shr1(b(2)), b(6)), a6 = SADD16(shr1(b(6)), b(2)); \
    u32 b0 = SADD16(a0, a6), b2 = SADD16(a2, a4), b4 = SSUB16(a2, a4), b6 = SSUB16(a0, a6); \
    u32 i1 = b(1), i3 = b(3), i5 = b(5), i7 = b(7); \
    u32 a1 = SSUB16(SSUB16(SSUB16(i5, i3), i7), shr1(i7)); \
    u32 a3 = SSUB16(SSUB16(SADD16(i1, i7), i3), shr1(i3)); \
    u32 a5 = SADD16(SADD16(SSUB16(i7, i1), i5), shr1(i5)); \
    u32 a7 = SADD16(SADD16(SADD16(i3, i5), i1), shr1(i1)); \
    u32 b1 = SADD16(shr2(a7), a1), b3 = SADD16(a3, shr2(a5)), b5 = SSUB16(shr2(a3), a5), b7 = SSUB16(a7, shr2(a1)); \
    o(0) = SADD16(b0, b7), o(7) = SSUB16(b0, b7), o(1) = SADD16(b2, b5), o(6) = SSUB16(b2, b5); \
    o(2) = SADD16(b4, b3), o(5) = SSUB16(b4, b3), o(3) = SADD16(b6, b1), o(4) = SSUB16(b6, b1); } while (0)

void ff_h264_arm11_idct8(uint8_t *dst, int16_t *block, int stride);
void ff_h264_arm11_idct8(uint8_t *dst, int16_t *block, int stride)
{
    pair *b = (pair *)block;
    u32 out[8][4], in[8];
    int i, j;
    block[0] += 32;
    for (i = 0; i < 4; i++) {
#define IN(k) b[(k) * 4 + i]
#define TO(k) b[(k) * 4 + i]
        EIGHT(IN, TO);
#undef IN
#undef TO
    }
    /* turned: rows i and i + 2 (columns of the picture) in one word: 0 2, 1 3, 4 6, 5 7 */
    for (i = 0; i < 4; i++) {
        const int row = (i & 1) + (i & 2) * 2;
        for (j = 0; j < 4; j++) {
            u32 p = b[row * 4 + j], q = b[(row + 2) * 4 + j];
            in[j * 2] = PKHBT(p, q), in[j * 2 + 1] = PKHTB(q, p);
        }
#define IN(k) in[k]
#define TO(k) out[k][i]
        EIGHT(IN, TO);
#undef IN
#undef TO
    }
    for (i = 0; i < 8; i++, dst += stride) {
        add_row(dst, out[i][0], out[i][1]);
        add_row(dst + 4, out[i][2], out[i][3]);
    }
    memset(block, 0, 128);
}

/* one value for the whole square */
INLINE void flat(uint8_t *dst, int16_t *block, int stride, int n)
{
    int dc = (block[0] + 32) >> 6, y = n, x;
    u32 v = (u32)(dc < 0 ? (dc < -255 ? 255 : -dc) : (dc > 255 ? 255 : dc)) * 0x01010101u;
    block[0] = 0;
    do {
        for (x = 0; x < n; x += 4) ST(dst + x, dc < 0 ? UQSUB8(LD(dst + x), v) : UQADD8(LD(dst + x), v));
        dst += stride;
    } while (--y);
}
void ff_h264_arm11_flat4(uint8_t *dst, int16_t *block, int stride);
void ff_h264_arm11_flat4(uint8_t *dst, int16_t *block, int stride) { flat(dst, block, stride, 4); }
void ff_h264_arm11_flat8(uint8_t *dst, int16_t *block, int stride);
void ff_h264_arm11_flat8(uint8_t *dst, int16_t *block, int stride) { flat(dst, block, stride, 8); }
