STREDS Helper
=================

Optional. Run it on a Windows PC on the same Wi-Fi as your 3DS and the
STREDS app can play far more sources:

- torrents are downloaded by the PC (faster, more peers than the 3DS);
- any video up to 1080p, in any format (HEVC/x265, 10-bit, AVI, DTS
  audio, ...), is converted to 400x240 H.264 for the 3DS top screen, so
  the Old 3DS plays smoothly too and the Wi-Fi carries much less data.

Without the helper the 3DS app still works on its own, as before.

How to use
----------
1. Put STREDSHelper.exe in a folder of its own (e.g. in Documents).
2. Double-click it. A window opens; leave it open.
   The first time, it lists the free tools it uses, what each one does
   and its size, and asks before downloading any of them:
     A  download all of them
     C  choose: Y or N for each one
     N  don't use the helper (it closes; nothing is downloaded)
   FFmpeg (about 115 MB, gyan.dev) is the one needed to play videos.
   The MobiClip encoder (about 28 MB) is only for an Old 3DS or 2DS.
   Each download is checked against the checksum its site publishes.
   Your answers are kept in tools.json next to the helper. To add or
   remove a tool later, type T in the helper's window and press Enter.
3. If Windows asks whether to allow network access, allow it for
   PRIVATE networks. Otherwise the 3DS can't find the helper.
4. On the 3DS, open STREDS. It finds the helper by itself
   (Settings shows "PC helper: On (found <PC name>)").
   Sources that need the PC are marked "via PC" in the source list.

YouTube
-------
Needs yt-dlp (about 23 MB, github.com/yt-dlp/yt-dlp): say yes to it in
the tools menu (or type T later). YouTube videos then play through the
PC too (also in 3D), and title pages play their trailer.
The helper never gives yt-dlp any account or sign-in.

2D to 3D
--------
Allow "2D to 3D" in the helper's tools menu, then turn on "2D to 3D
videos" in the 3DS app's Settings. The first time, the helper downloads
ONNX Runtime and a depth model (about 70 MB, into a "depth3d" folder
next to it). Then videos through the helper come in
3D: the PC's graphics card estimates each picture's depth (any DirectX 12
card). Raise the 3DS's 3D slider to see it.

Depth models (the same as Clownsec Big Top's): MiDaS (lightest) and
Distill-Any-Depth 322 / 392 / 448 (finer depth, more work for the card).
Settings > "Test this PC's speed" downloads them all (~330 MB) and times
each; "Depth model: Auto" then uses the finest one your PC keeps up with.
You can also pick one by hand.

Notes
-----
- Jumping forward/back in a video converted by the PC takes a few seconds:
  the PC restarts the conversion at the new time.
- Torrent data is kept in your Windows temp folder (STREDSHelper) and
  deleted 15 minutes after you stop watching, and when the helper starts.
- While a torrent downloads, the PC also shares it with other peers,
  as any torrent client does.
- Ports: TCP 11477 (video) and UDP 11478 (so the 3DS can find it). It
  only answers devices on your own network, and no web pages.

FFmpeg (ffmpeg.exe, ffprobe.exe) is a separate program by the FFmpeg
developers (ffmpeg.org), downloaded unmodified from the gyan.dev build
when you allow it, licensed under the GPL: see FFmpeg-LICENSE.txt.
yt-dlp is a separate program (Unlicense, with GPLv3+ parts in its .exe).
The MobiClip encoder (moflex-ffmpeg.exe) is a separate program under the
GPL: Mobipeg-MOFLEX (github.com/Oldhimaster1/Mobipeg-MOFLEX), taken out
of Clownsec Big Top's release (github.com/brainphreak/clownsec-bigtop).

The 2D-to-3D converter (src/depth3d) comes from Clownsec Big Top
(github.com/brainphreak/clownsec-bigtop), LGPL-2.1-or-later; its source is
in src/depth3d with its licence. It downloads ONNX Runtime (MIT,
Microsoft) and Distill-Any-Depth (MIT, Westlake University AGI Lab).

The licences of everything built into the helper: type L and press Enter in
its window (it writes THIRD_PARTY_NOTICES.txt beside itself).
