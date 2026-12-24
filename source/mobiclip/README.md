# MobiClip decoder (Old 3DS)

`mobiclip.c`, `mobicompat.c/.h`, `mc_asm.s` and `mc_asm2.s` are from **Clownsec Moflex Player** by brAinphreAk
(https://github.com/brainphreak/clownsec-moflex-player, `decoder/`): FFmpeg's MobiClip decoder (Florian Nouwt,
Adib Surani, Paul B Mahol) hand-optimized for the 3DS's ARM11, with ARMv6 assembly for motion compensation.
They are under the **GNU LGPL 2.1 or later** (`COPYING.LGPL`), like FFmpeg itself.

Changes made here:
- `mobicompat.h`: the shim's types and functions renamed (`MobiFrame`, `mobi_frame_alloc`...), because this
  app also links the real FFmpeg libraries, which have the same names.
- `mobicompat.c`: the small libavutil stand-ins removed (the real libavutil is linked); picture planes in linear
  memory (`linearMemAlign`), so the 3DS colour converter reads decoded pictures in place.
- `mobidec.c/.h` (new): the player's API around the decoder's entry points.

Built with Clownsec's decoder configuration (`MOBI_OPT_CONST=0x08bbda5e`, `-O3`); the FFmpeg internal headers it
needs (`get_bits.h`, `golomb.h`, `mathops.h`, `vlc.h`) come from the FFmpeg 7.1 source in
`third_party/src/ffmpeg-7.1` (unpacked by `third_party/build_ffmpeg.sh`), the tables from the linked libavcodec.
