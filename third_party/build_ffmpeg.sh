#!/bin/bash
# Cross-compiles a cut-down FFmpeg (LGPL) for the 3DS into third_party/ffmpeg.
# Needs devkitARM. Run from anywhere: bash third_party/build_ffmpeg.sh
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/src/ffmpeg-7.1"
OUT="$HERE/ffmpeg"
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export DEVKITARM=${DEVKITARM:-$DEVKITPRO/devkitARM}
export PATH="$DEVKITARM/bin:$PATH"

mkdir -p "$HERE/tmp"; export TMPDIR="$HERE/tmp"
cd "$SRC"
# The TS reader double-checks MPEG/AAC sound streams with the raw audio readers, which this build leaves out: the
# check never finished, the sound packets piled up and opening an HLS stream failed ("not enough space"). The stream
# type in the TS header is trusted instead. (Adding the raw readers made the app quit on opening HLS.)
sed -i 's|    if (pes->stream_type == 4 \|\| pes->stream_type == 0x0f)$|    if (0 /* 3DS */ \&\& (pes->stream_type == 4 \|\| pes->stream_type == 0x0f))|' libavformat/mpegts.c
grep -q '0 /\* 3DS \*/' libavformat/mpegts.c || { echo "mpegts.c patch didn't apply"; exit 1; }
# The FFT cosine tables go up to 2097152 points: 16 MB of static memory (on the Old 3DS that left too
# little for playing). The decoders here (AAC, AC-3, MP3) use a few thousand at most: tables up to 65536 (~0.5 MB).
TXT=libavutil/tx_template.c
if ! grep -q '3DS: tables up to 65536' $TXT; then
  sed -i -E '/^    SR_TABLE\((131072|262144|524288|1048576|2097152)\) +\\$/d' $TXT
  sed -i -E '/^DECL_SR_CODELET\((131072|262144|524288|1048576|2097152),/d' $TXT
  sed -i -E '/^    &TX_NAME\(ff_tx_fft(131072|262144|524288|1048576|2097152)_ns_def\),$/d' $TXT
  sed -i 's|        int idx = factor_2 - 3;|        int idx = factor_2 - 3; /* 3DS: tables up to 65536 */\n        if (idx >= (int)FF_ARRAY_ELEMS(sr_tabs_init_once)) idx = FF_ARRAY_ELEMS(sr_tabs_init_once) - 1;|' $TXT
fi
grep -q '3DS: tables up to 65536' $TXT || { echo "tx_template.c patch didn't apply"; exit 1; }
! grep -q 'SR_TABLE(2097152)' $TXT || { echo "tx_template.c tables still there"; exit 1; }
# Words read or written at any address: the compiler takes four loads, a byte each, for FFmpeg's way of writing it on
# an ARMv6, although the processor does it in one (memcpy says so in a way the compiler understands). It is behind every
# read of a video's bits and every copied block. In a header of its own, as FFmpeg has for other processors.
cat > libavutil/arm/intreadwrite.h <<'H'
/* 3DS (STREDS): one load or store at any address, see third_party/build_ffmpeg.sh. LGPL 2.1 or later, as FFmpeg. */
#ifndef AVUTIL_ARM_INTREADWRITE_H
#define AVUTIL_ARM_INTREADWRITE_H
#include <stdint.h>
#include "libavutil/attributes.h"
#define AV_RN16 AV_RN16
static av_always_inline unsigned AV_RN16(const void *p) { uint16_t v; __builtin_memcpy(&v, p, 2); return v; }
#define AV_WN16 AV_WN16
static av_always_inline void AV_WN16(void *p, uint16_t v) { __builtin_memcpy(p, &v, 2); }
#define AV_RN32 AV_RN32
static av_always_inline uint32_t AV_RN32(const void *p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
#define AV_WN32 AV_WN32
static av_always_inline void AV_WN32(void *p, uint32_t v) { __builtin_memcpy(p, &v, 4); }
#define AV_RN64 AV_RN64
static av_always_inline uint64_t AV_RN64(const void *p) { return AV_RN32(p) | (uint64_t)AV_RN32((const uint8_t *)p + 4) << 32; }
#define AV_WN64 AV_WN64
static av_always_inline void AV_WN64(void *p, uint64_t v) { AV_WN32(p, (uint32_t)v); AV_WN32((uint8_t *)p + 4, (uint32_t)(v >> 32)); }
#endif /* AVUTIL_ARM_INTREADWRITE_H */
H
grep -q arm/intreadwrite.h libavutil/intreadwrite.h || \
  sed -i 's|^#if ARCH_AARCH64$|#if ARCH_ARM\n#   include "arm/intreadwrite.h"\n#elif ARCH_AARCH64|' libavutil/intreadwrite.h
grep -q arm/intreadwrite.h libavutil/intreadwrite.h || { echo "intreadwrite.h patch didn't apply"; exit 1; }
# H.264 for the ARM11 (third_party/h264_arm11.c): FFmpeg's own fast versions are NEON only. Hooked in where FFmpeg sets
# up its ARM versions, and into the plain transforms (called directly, not through a table).
cp "$HERE/h264_arm11.c" libavcodec/arm/h264_arm11.c
if ! grep -q h264_arm11 libavcodec/arm/Makefile; then
  sed -i 's|^\(OBJS-$(CONFIG_H264QPEL)  *+= arm/h264qpel_init_arm.o\)$|\1 arm/h264_arm11.o|' libavcodec/arm/Makefile
  sed -i '/^av_cold void ff_h264qpel_init_arm(/i extern int ff_h264_arm11;\nextern void (*const ff_h264_arm11_luma[2][3][16])(uint8_t *d, const uint8_t *s, ptrdiff_t st);\n' libavcodec/arm/h264qpel_init_arm.c
  sed -i '0,/^    if (have_neon(cpu_flags)/s||    if (!high_bit_depth \&\& ff_h264_arm11)\n        for (int i = 0; i < 3; i++)\n            for (int q = 0; q < 16; q++) {\n                c->put_h264_qpel_pixels_tab[i][q] = ff_h264_arm11_luma[0][i][q];\n                c->avg_h264_qpel_pixels_tab[i][q] = ff_h264_arm11_luma[1][i][q];\n            }\n\n&|' libavcodec/arm/h264qpel_init_arm.c
  F='(uint8_t *d, const uint8_t *s, ptrdiff_t st, int h, int x, int y);'
  sed -i "/^av_cold void ff_h264chroma_init_arm(/i extern int ff_h264_arm11;\nvoid ff_h264_arm11_chroma_put8$F\nvoid ff_h264_arm11_chroma_put4$F\nvoid ff_h264_arm11_chroma_avg8$F\nvoid ff_h264_arm11_chroma_avg4$F\n" libavcodec/arm/h264chroma_init_arm.c
  sed -i '0,/^    if (have_neon(cpu_flags)/s||    if (!high_bit_depth \&\& ff_h264_arm11) {\n        c->put_h264_chroma_pixels_tab[0] = ff_h264_arm11_chroma_put8;\n        c->put_h264_chroma_pixels_tab[1] = ff_h264_arm11_chroma_put4;\n        c->avg_h264_chroma_pixels_tab[0] = ff_h264_arm11_chroma_avg8;\n        c->avg_h264_chroma_pixels_tab[1] = ff_h264_arm11_chroma_avg4;\n    }\n\n&|' libavcodec/arm/h264chroma_init_arm.c
  F='(uint8_t *d, uint8_t *s, ptrdiff_t st, int h, int log2, int wd, int ws, int offset);'
  sed -i "/^av_cold void ff_h264dsp_init_arm(/i extern int ff_h264_arm11;\nvoid ff_h264_arm11_biweight16$F\nvoid ff_h264_arm11_biweight8$F\nvoid ff_h264_arm11_biweight4$F\n" libavcodec/arm/h264dsp_init_arm.c
  F='(uint8_t *d, ptrdiff_t st, int h, int log2, int wt, int offset);'
  sed -i "/^av_cold void ff_h264dsp_init_arm(/i void ff_h264_arm11_weight16$F\nvoid ff_h264_arm11_weight8$F\nvoid ff_h264_arm11_weight4$F\n" libavcodec/arm/h264dsp_init_arm.c
  sed -i '/^av_cold void ff_h264dsp_init_arm(/,/^}/{s|^    int cpu_flags = av_get_cpu_flags();|&\n\n    if (bit_depth == 8 \&\& ff_h264_arm11) {\n        c->biweight_h264_pixels_tab[0] = ff_h264_arm11_biweight16;\n        c->biweight_h264_pixels_tab[1] = ff_h264_arm11_biweight8;\n        c->biweight_h264_pixels_tab[2] = ff_h264_arm11_biweight4;\n        c->weight_h264_pixels_tab[0] = ff_h264_arm11_weight16;\n        c->weight_h264_pixels_tab[1] = ff_h264_arm11_weight8;\n        c->weight_h264_pixels_tab[2] = ff_h264_arm11_weight4;\n    }|}' libavcodec/arm/h264dsp_init_arm.c
  for f in idct_add:idct idct8_add:idct8 idct_dc_add:flat4 idct8_dc_add:flat8; do
    sed -i "/^void FUNCC(ff_h264_${f%:*})(uint8_t \*_dst, int16_t \*_block, int stride)/,/^{*\s*int i/{s|^\(\s*int i.*\)\$|#if BIT_DEPTH == 8\n    extern int ff_h264_arm11;\n    void ff_h264_arm11_${f#*:}(uint8_t *dst, int16_t *block, int stride);\n    if (ff_h264_arm11) {\n        ff_h264_arm11_${f#*:}(_dst, _block, stride);\n        return;\n    }\n#endif\n\1|}" libavcodec/h264idct_template.c
  done
fi
# Pictures that no other one is made from (about half of YouTube's 360p): motion by mixing two pixels instead of up to
# thirty-six, and both directions mixed evenly unless the picture is fading. Only with AV_CODEC_FLAG2_FAST (the player
# asks for it on an Old 3DS) and wider than the 3DS's screen, which shrinks the difference away (51 dB or better at 400
# pixels, simulated; leaving out the deblocking filter costs far more). FFmpeg's own fetching ahead for the next
# blocks goes: the ARM11 routines fetch what they need themselves.
if ! grep -q 'STREDS' libavcodec/h264dec.h; then
  sed -i 's|^typedef struct H264SliceContext {$|&\n    int light;  /* STREDS: light motion, see arm/h264_arm11.c */|; s|^    int nal_ref_idc;$|&\n    int fading;  /* STREDS: the last P picture is clearly brighter or darker than the one it is made from */|' libavcodec/h264dec.h
  sed -i 's|^    h->frame_recovered       = h1->frame_recovered;$|&\n    h->fading                = h1->fading;|' libavcodec/h264_slice.c
  sed -i '/^    if (h->ps.pps->weighted_bipred_idc == 2 &&$/{i\
    extern int ff_h264_arm11;\
    if (sl->slice_type_nos == AV_PICTURE_TYPE_P) {\
        const int *w = sl->pwt.luma_weight[0][0];\
        const int grey = sl->pwt.use_weight == 1 ? ((128 * w[0]) >> sl->pwt.luma_log2_weight_denom) + w[1] : 128;\
        h->fading = grey < 126 \|\| grey > 130;\
    }\
    sl->light = (ff_h264_arm11 \& 2) \&\& !h->nal_ref_idc \&\& h->width > 432 \&\& (h->avctx->flags2 \& AV_CODEC_FLAG2_FAST);
s|== 2 &&$|== 2 \&\& !(sl->light \&\& !h->fading) \&\&|}' libavcodec/h264_slice.c
  sed -i '0,/^#define BITS   8$/s||extern const qpel_mc_func ff_h264_arm11_light[2][3][16];\nextern const h264_chroma_mc_func ff_h264_arm11_light_chroma[2][4];\n\n&|' libavcodec/h264_mb.c
  sed -i '/^static av_always_inline void prefetch_motion(/,/^{$/s|^{$|{\n    return;  /* STREDS */|' libavcodec/h264_mb.c
  sed -i '/^                FUNC(hl_motion_420)(/,/biweight/{s|^                FUNC(hl_motion_420)|                const int light = SIMPLE \&\& !PIXEL_SHIFT \&\& sl->light;\n&|;s|h->h264qpel.put_h264_qpel_pixels_tab|light ? ff_h264_arm11_light[0] : &|;s|h->h264chroma.put_h264_chroma_pixels_tab|light ? ff_h264_arm11_light_chroma[0] : &|;s|h->h264qpel.avg_h264_qpel_pixels_tab|light ? ff_h264_arm11_light[1] : &|;s|h->h264chroma.avg_h264_chroma_pixels_tab|light ? ff_h264_arm11_light_chroma[1] : &|}' libavcodec/h264_mb_template.c
fi
[ "$(grep -c 'light ? ff_h264_arm11_light' libavcodec/h264_mb_template.c)" = 4 ] && [ "$(grep -c 'h->fading' libavcodec/h264_slice.c)" = 3 ] &&
  [ "$(grep -c 'STREDS' libavcodec/h264dec.h)" = 2 ] && [ "$(grep -c 'return;  /\* STREDS' libavcodec/h264_mb.c)" = 1 ] || { echo "the light motion didn't hook in"; exit 1; }
# The H.264 decoder as small code: FFmpeg's -O3 is several times the ARM11's 16 KB of instruction cache, and a third of
# an Old 3DS's decoding time went into fetching code (simulated: 55 to 44 ms a 360p picture with this alone). Each
# function on a cache line of its own, for the order in h264_order.ld (see the app's Makefile). The rest stays fast code.
if ! grep -q 'STREDS' libavcodec/arm/Makefile; then
  { echo '# STREDS: small code for H.264'
    for f in h264_cabac h264_cavlc h264_direct h264_loopfilter h264_mb h264_picture h264_refs h264_slice h264dec \
             h264chroma h264dsp h264idct h264pred h264qpel cabac arm/h264_arm11; do
      echo "libavcodec/$f.o: CFLAGS += -Os -fmin-function-alignment=32"
    done; } >> libavcodec/arm/Makefile
fi
[ "$(grep -c 'ff_h264_arm11_[a-z0-9]*(_dst' libavcodec/h264idct_template.c)" = 4 ] || { echo "the ARM11 transforms didn't hook in"; exit 1; }
[ "$(cat libavcodec/arm/h264{qpel,chroma,dsp}_init_arm.c | grep -c '&& ff_h264_arm11)')" = 3 ] || { echo "the ARM11 pictures didn't hook in"; exit 1; }
grep -q 'arm/h264_arm11.o' libavcodec/arm/Makefile || { echo "the ARM11 file isn't in FFmpeg's Makefile"; exit 1; }
./configure \
  --prefix="$OUT" \
  --enable-cross-compile --cross-prefix=arm-none-eabi- \
  --arch=arm --cpu=mpcore --target-os=none \
  --host-cc=arm-none-eabi-gcc --host-ld=arm-none-eabi-gcc \
  --host-cflags="-march=armv6k -mfloat-abi=hard" --host-ldflags="-specs=3dsx.specs" \
  --extra-cflags="-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -D__3DS__ -O2 -ffunction-sections -fdata-sections -Wno-error=incompatible-pointer-types -I$DEVKITPRO/portlibs/3ds/include -I$DEVKITPRO/libctru/include" \
  --extra-ldflags="-specs=3dsx.specs -march=armv6k -mfloat-abi=hard -L$DEVKITPRO/portlibs/3ds/lib -L$DEVKITPRO/libctru/lib" \
  --extra-libs="-lctru -lm" \
  --disable-neon --disable-thumb --disable-armv6t2 --enable-vfp --enable-armv6 \
  --disable-runtime-cpudetect \
  --enable-pthreads --disable-w32threads --disable-os2threads \
  --disable-debug --disable-doc --disable-programs --disable-network \
  --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample \
  --disable-everything \
  --enable-demuxer=mov,matroska,moflex,avi,mpegts \
  --enable-decoder=h264,mpeg2video,aac,ac3,eac3,mp3,mp3float,mobiclip,fastaudio,adpcm_ima_moflex \
  --enable-decoder=pcm_s16le,pcm_s16be,pcm_u8,pcm_s24le,pcm_f32le,mjpeg,png,webp \
  --enable-parser=h264,mpegvideo,aac,ac3,mpegaudio,mjpeg,png \
  --enable-bsf=h264_mp4toannexb \
  --enable-zlib \
  --pkg-config=false

make -j8
make install
