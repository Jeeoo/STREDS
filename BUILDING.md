# Building STREDS

## The 3DS app

Needs devkitPro with devkitARM, libctru, citro2d / citro3d, and these portlibs: `3ds-curl`, `3ds-mbedtls`,
`3ds-zlib`.

1. FFmpeg (LGPL, cut down for the 3DS): put the FFmpeg 7.1 source (ffmpeg.org) in `third_party/src/ffmpeg-7.1`,
   then `bash third_party/build_ffmpeg.sh`. It installs into `third_party/ffmpeg`.
2. `make` builds `STREDS.3dsx`.
3. `make cia` builds `STREDS.cia`. It needs `makerom` (3DSGuy/Project_CTR) and `bannertool`
   (carstene1ns/3ds-bannertool) in `tools/cia/` or on the PATH.

## The PC helper

Go 1.22 or newer. `sh pc-helper/build.sh` builds `pc-helper/release/STREDSHelper.exe` (Windows, 64-bit).
