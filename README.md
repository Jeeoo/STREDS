# STREDS

**Movies, series and videos on the Nintendo 3DS.** STREDS browses catalogs from your Stremio addons, plays videos
on the console itself, and can lean on an optional PC helper for what the 3DS can't play alone. It runs on the
New 3DS and the Old 3DS (and their 2DS / XL versions).

STREDS is an unofficial app. It is not made by, affiliated with or endorsed by Stremio, Nintendo, YouTube or Google.
It ships no content and no addons: you add your own, and you are responsible for what they serve.

**Made with AI:** STREDS was built together with Claude, Anthropic's AI, which wrote the code and these texts.

**Discord:** [join the server](https://discord.gg/8M5YDFsRts) for help, bugs and ideas.

---

## Contents

- [Screenshots](#screenshots)
- [Installing](#installing)
- [Problems and fixes](#problems-and-fixes)
- [Features](#features)
  - [Stremio account and addons](#stremio-account-and-addons)
  - [Browsing](#browsing)
  - [Sources](#sources)
  - [The player](#the-player)
  - [Series: skip intro, next episode, the queue](#series-skip-intro-next-episode-the-queue)
  - [Offline downloads](#offline-downloads)
  - [3D](#3d)
  - [YouTube](#youtube)
  - [Watch parties](#watch-parties)
  - [Look, sound and controls](#look-sound-and-controls)
  - [Old 3DS](#old-3ds)
  - [HOME Menu and sleep](#home-menu-and-sleep)
- [The PC helper (optional)](#the-pc-helper-optional)
- [Your data and privacy](#your-data-and-privacy)
- [Planned](#planned)
- [Building from source](#building-from-source)
- [Credits](#credits)
- [Licences](#licences)

---

## Screenshots

| Home | Colour themes |
|:---:|:---:|
| <img src="docs/home.png" width="380" alt="The home page on both screens"> | <img src="docs/theme.png" width="380" alt="The home page in a green theme"> |
| **YouTube in the player** | **Auto-rotate: hold it like a book** |
| <img src="docs/player.png" width="380" alt="A YouTube video playing, with the controls on the bottom screen"> | <img src="docs/portrait.png" width="380" alt="The home page in portrait mode"> |

---

## Installing

| File | How |
|---|---|
| `STREDS.cia` | Install it with FBI. It shows up in the HOME Menu with its own animated 3D banner and tune. |
| `STREDS.3dsx` | Start it from the Homebrew Launcher. |
| `STREDSHelper.exe` | Optional, Windows 64-bit. See [The PC helper](#the-pc-helper-optional). |

Or scan this with FBI on the 3DS (*Remote Install > Scan QR Code*) to install `STREDS.cia` directly:

<img src="docs/STREDS_cia_QR.png" width="280" alt="QR code: STREDS.cia v0.9.0-beta">

The helper isn't signed (a certificate costs money every year), so Windows may warn about an unknown publisher the first
time: *More info*, then *Run anyway*. If you'd rather not, [build it yourself](#building-from-source).

STREDS keeps its settings, sign-ins, history and downloads in `sdmc:/3ds/STREDS` on the SD card.

---

## Problems and fixes

STREDS 0.9.0 is the first release. It has had little testing on a real Old 3DS.

**Installing and starting**

| Problem | Try this |
|---|---|
| Nothing installs or starts | The 3DS needs custom firmware (Luma3DS). Use FBI for the `.cia`, the Homebrew Launcher for the `.3dsx`. |
| "No sound: dump your DSP firmware (dspfirm.cdc)" | Run the homebrew app DSP1 once, then start STREDS again. |
| "Network init failed. Is Wi-Fi on?" | Turn Wi-Fi on and check the connection in System Settings. |
| Nothing loads although Wi-Fi works | Check the date and time in System Settings: a wrong date can make secure connections fail. |
| It crashes or won't start any more | Restart the console. Still so: rename `/3ds/STREDS` on the SD card and start again. That starts fresh: you sign in again, and your downloads stay in the renamed folder. |

**Playing videos**

| Problem | Try this |
|---|---|
| A title has no sources | STREDS comes without sources. Add addons that offer them in Settings > Addons. |
| Sources are greyed out, marked "via PC" | The 3DS can't play that format alone. Start the PC helper, or pick an H.264 source. |
| A video lags | Pick a lower resolution, or use the PC helper. On an Old 3DS, YouTube at 240p is the lightest. |
| "out of memory" / "out of video memory" | Pick a lower resolution. Restart the app if it stays. |
| A source won't start or stops | Try another source: links expire and torrents can have no seeders. |
| "not enough space on the SD card" | Delete downloads in the Offline tab (X twice). |

**YouTube**

| Problem | Try this |
|---|---|
| The tab stays empty | Say yes when it asks to download YouTube's keys. |
| "Sign in to confirm you're not a bot" | YouTube is blocking the request. Wait a while and try again, or try another video. |
| A video or the whole tab stops working | YouTube may have changed something. Look for a newer STREDS release. |

**The PC helper**

| Problem | Try this |
|---|---|
| Windows warns about an unknown publisher | The helper isn't signed. *More info*, then *Run anyway*, if you trust this download. |
| The 3DS doesn't find it | Same network for both (no guest Wi-Fi, no VPN), helper window open, and allowed through the Windows firewall on private networks (TCP 11477, UDP 11478). |
| "Is the helper already running?" | Another helper window is open. Close one. |
| "found, needs FFmpeg" | Type T in the helper's window, press Enter and allow FFmpeg. |
| No YouTube or trailers through the PC | Type T and allow yt-dlp. |
| 2D to 3D doesn't work | Type T and allow it, then turn it on in the 3DS's Settings. It needs a DirectX 12 graphics card. Raise the 3D slider. |

**Watch parties:** room codes aren't available yet ("not set up"). Use the same Wi-Fi, or the longer codes.

**Still stuck?** Ask on [Discord](https://discord.gg/8M5YDFsRts), or open an issue with your console model, `.cia` or `.3dsx`, what you did, and the log
(`/3ds/STREDS/log.txt`, `log_prev.txt`, and `crash.txt` if there is one). Look through the log first and remove
anything private, such as addon links.

---

## Features

### Stremio account and addons

- Sign in with your Stremio account; your addons, library and watch progress come with it.
- **Library:** X adds or removes the selected title. Watch progress is written back to your library when you stop
  a video, so Continue watching follows you to your other Stremio apps.
- **Settings > Addons:**
  - add an addon by its link, or remove one;
  - browse the official and community addon lists, or search stremio-addons.net, also by category;
  - keep addons in sync with your account, or keep a separate list on the console only;
  - **Show NSFW content:** off by default; while off, adult addons and their catalogs, sources, subtitles and
    adult-marked titles are hidden everywhere.
- Addons are only asked for what is on screen, and their background work stops when you leave the screen.

### Browsing

- **Tabs** on a rail of icons down the left of the top screen (L / R, or touch): Board, Discover, Library,
  Offline, Search, YouTube, Watch party, Settings.
- **One page across both screens:** Board, Discover and Library are a single tall page laid out the way the two
  screens sit, scrolled by touch (with momentum), the D-pad, the Circle Pad or the C-stick.
- **Board:** a banner of featured titles filling the top screen (their wide picture, cross-fading), Continue
  watching with progress bars (X removes one), and a row for each of your addons' catalogs (Y: see all).
- **Discover:** type, catalog and genre dropdowns over a poster grid.
- **Library:** by type, sorted by recent, A-Z, Z-A, most watched, watched or unwatched.
- **Search:** asks every addon at once and shows results as they arrive, best name matches first. Filters for
  type, catalog, genre, year and order, each taking several picks; you can also browse with filters alone, no name.
- **Dropdowns** have their own search bar (Y); same-name entries are merged and sorted. ZL / ZR step between the
  header chips, Y clears the focused one.
- **Title pages:** every movie and series opens a page first: its wide picture or its **trailer** on the top
  screen, details below, a scrolling description, genre chips, and for series the episode list (swipe or C-stick).
- **Posters:** fetched ahead, kept in a cache (also on the SD card), shrunk smoothly for sharp results, WebP
  supported. Poster size: Large, Normal or Small.

### Sources

- The source list shows every source your addons offer for a title. Duplicates (the same torrent or link from
  several addons) show once, the best-seeded one.
- **Sort & filter** the list: best, A-Z, Z-A and more, filtered by what will play.
- **What plays on the 3DS by itself:**
  - H.264 video (MP4, MKV, AVI) with AAC / MP3 sound, up to 720p on a New 3DS;
  - HLS streams (`.m3u8`);
  - MobiClip / moflex, Nintendo's own 3DS video format;
  - **torrents**, downloaded by the console itself;
  - YouTube links (see [YouTube](#youtube)).
- Sources that only the PC helper can play (HEVC, AV1, 10-bit, DTS...) are marked "via PC", and stay listed but
  greyed out while no helper is running.
- Streams without a resolution label and servers without range requests still play.

### The player

- **Hardware decoding** on the New 3DS (can be turned off), multi-core software decoding otherwise, with smooth
  frame pacing.
- **Bottom screen while playing:** round controls (subtitles, -10 s, play / pause, +10 s, options), a few facts
  about the video, and swipe tabs: About, Up next and Comments.
- **Options (SELECT):**
  - audio track, with your preferred language picked automatically;
  - subtitles: the file's own tracks and your addons' subtitles, size and delay; when a language is missing, STREDS
    finds subtitle addons that have it and adds one for you;
  - picture: Fit, Fill, Stretch or Original; flip; turn (all four ways);
  - volume up to 400% (with a soft limiter, no crackle);
  - info on the video, ambient light (Off / Subtle / Medium / Strong: the screen's edges glow with the picture's
    colours), brightness from Extra dim to Level 5;
  - options that would restart the video wait for **Apply settings**, so you can change several at once.
- **Keep browsing while a video plays:** hold START to use the rest of the app with the video on the top screen;
  hide or show the video, keep or mute its sound.
- Black bars baked into a video are cropped away so Fill really fills the screen.
- When a stream loses its sound or breaks off, it is reopened at the same spot by itself. Jumps keep working while
  an earlier jump is still loading.
- The app never changes your settings by itself: when something can't apply to one video, it falls back for that
  video only.

### Series: skip intro, next episode, the queue

- **Skip intro** and **Next episode** buttons at the right moments (R or the bottom-screen button), from
  TheIntroDB, IntroDB and AniSkip. The next episode starts with a source like the last one you played.
- **Episodes page** in the player (L + R + Up): the whole season with thumbnails; tap twice to play, Y to queue.
- **The queue:** play now or add to the queue while browsing, from the Episodes page, or at the credits.

### Offline downloads

- Y on a source downloads it to the SD card; the **Offline** tab lists your downloads, which play with Wi-Fi off.
  X twice deletes one.
- Works on the console alone, or through the PC helper, which converts the video to suit the 3DS first (and can
  make it 3D, see below).

### 3D

- **3D menus:** with the 3D slider up, the Board and poster grids have depth: posters sit behind the screen and the
  picked one comes forward.
- **Face tracking tilt** (New 3DS): the picked poster turns towards your face as you move, drawn as a real 3D card.
- **2D to 3D videos** (with the PC helper): any video converted to stereoscopic 3D on the PC's graphics card and
  streamed to the 3DS, each eye a full 400x240. Several depth models, from lightest to finest. Trailers too.
- **3D downloads:** keep a 3D-converted video on the SD card.
- **800px mode** (New 3DS / Old 3DS, not the 2DS): the top screen in its wide mode for sharper text.

### YouTube

- **YouTube tab:** search videos, channels, playlists and Shorts; a video's page with its details; channel pages
  with their videos and Shorts; play, play through the PC, or download.
- **Resolutions:** the New 3DS plays up to 480p itself, the Old 3DS up to 360p (it leaves out pictures in
  heavy scenes, and asks whether to go to 240p when a video lags); the PC helper plays any (converted, and in 3D). A
  version that won't load steps **down** to the next one, never above your setting.
- **Shorts:** they play one after another without leaving the player; the Circle Pad or gestures go to the next or
  previous one; likes and reading comments.
- **Live streams** with live chat.
- **Comments:** read them and their replies, like / dislike them (signed in). Writing comments and replies isn't
  possible: YouTube doesn't allow it with the TV-style sign-in STREDS uses.
- **Subtitles and audio languages** of a video, including dubbed versions.
- **Without an account:** a home feed, and channels you subscribe to kept on the SD card.
- **Signed in:** your Home and Subscriptions feeds, your channels, watch history, playlists (save to, take out,
  create, play all), like / dislike / subscribe. Sign-in shows a code to enter on your phone or PC.
- **Autoplay** of the next video.

**Setting it up.** STREDS doesn't ship with the keys YouTube's apps use. The first time you open the YouTube tab
it asks before downloading them once from STREDS's server (a Cloudflare Worker); they're then kept on the SD card.
If you say no, nothing is downloaded and the tab stays as it is.

**Your account: a word of caution.** Signing in makes STREDS act as YouTube's TV app on your Google account, so
liking, subscribing and saving to playlists are done as your account. Apps like this (SmartTube, for example) have been used
this way for years, and we know of no account banned for it, but STREDS isn't made or approved by Google and YouTube
could change its rules or block the app at any time. If that worries you, use YouTube without signing in: search,
playback and local subscriptions all work.

### Watch parties

- Watch together on several consoles, in sync: the host's play, pause, jumps, skip intro and next episode reach
  everyone; guests that drift catch up smoothly (time-stretched, so the pitch stays the same) or jump when far off.
- Three ways to find each other: **the same Wi-Fi** (nearby parties are announced), **codes** typed by the other
  console (over the internet), or **room codes** through a small rooms server (`worker/`, see its README).
- Guests on the same PC helper can share the host's stream; everyone can pick their own source when needed.
- Names with colours, chat (full screen, or over a black screen), and a host prompt when picking a video: send it
  to the party, queue it, or watch alone.

### Look, sound and controls

- **Anti-aliased** everywhere (both screens drawn at twice the size), rounded corners, soft glows, smooth
  animations, loading spinners and shimmering placeholders, an intro animation with a chime.
- **Themes** (Settings > Themes): colour themes for the whole app.
- **Screen orientation:** landscape, or hold the console like a book with the top screen on the left or right, or
  **Automatic** from the motion sensor. Every page is laid out again for it.
- **Text size** (Small / Normal / Large), menu sounds (on / off).
- **Keyboard:** STREDS's own keyboard on the touch screen everywhere (not the system one, so a video keeps playing):
  swipe typing, word suggestions that learn the words you use, key sounds, pages of numbers and symbols.
- **Navigation settings:** Circle Pad and C-stick roles, an on-screen pointer with adjustable speed (presses like
  a finger on both screens), stick calibration, D-pad acceleration.
- Button hints use the console's own button glyphs.

### Old 3DS

- The whole app runs on the Old 3DS (268 MHz, no hardware video decoder).
- On its own it decodes H.264 in software, with routines written for its processor (`third_party/h264_arm11.c`): meant
  for YouTube up to 360p and videos of about that size. Larger ones go through the PC helper.
- Through the PC helper, an Old 3DS gets **MobiClip** (Nintendo's own 3DS video format, in 2D and 3D) or MPEG-2,
  decoded by an ARM11-optimized MobiClip decoder (see [Credits](#credits)). Video bitrate is adjustable.
- New-3DS-only parts (face tracking, hardware decoding, the extra stick and ZL / ZR) are left out on its own, never
  asked for.

### HOME Menu and sleep

- HOME and closing the lid pause a playing video and return to it where it was, without freezing the console.
- The installed `.cia` has an animated 3D banner (the logo as solid voxels) with its own tune.

---

## The PC helper (optional)

A small Windows program for a PC on the same Wi-Fi. STREDS works without it; with it, it plays far more.

- **Finds the 3DS by itself** and shows up in Settings as "PC helper: On".
- **Torrents** are downloaded by the PC (faster, more peers), kept in memory, and streamed to the 3DS.
- **Converts any video** (HEVC, AV1 up to 4K, 10-bit, AVI, DTS sound...) to a 3DS-friendly stream: H.264 for the
  New 3DS; MobiClip or MPEG-2 for the Old 3DS. Video bitrate: Auto or 300-2000 kbit/s.
- **2D to 3D** on the PC's graphics card (DirectML), several depth models.
- **Trailers and YouTube** through yt-dlp, never given any account or sign-in.
- **Offline downloads,** converted (and in 3D) before they go to the SD card.
- **Load through the PC helper** (off by default): addon requests and pictures go through the PC, cached and shrunk.
- **Shares one stream** with watch party guests.
- **Downloads only what you agree to:** on first start it lists each tool it uses (FFmpeg, yt-dlp, 2D to 3D, the
  MobiClip encoder for an Old 3DS), what it does and its size, and asks before downloading any of them, from their own sites, checked against
  checksums. Type T in its window to change your choice later.

---

## Your data and privacy

- Kept on your SD card only (`sdmc:/3ds/STREDS`): settings, your Stremio and YouTube sign-ins, history, downloads,
  the keyboard's learned words.
- STREDS sends nothing about what you watch to anyone but the services that serve it: your Stremio account and
  addons, YouTube, and the skip-intro databases (a title's ID to find its intro).
- STREDS's own server (a Cloudflare Worker) only hands out YouTube's keys when you agree, and swaps addresses
  for watch-party room codes. Like any web server, Cloudflare sees the address that asks.
- No tracking, no analytics, no ads.

---

## Planned

Not promised, in no particular order:

- An **Environments** tab: YouTube now; next Twitch, Dailymotion, then music (Spotify, SoundCloud), each page made
  for the 3DS.
- More player sheets for ordinary videos (episode notes, next in the queue).
- **Updates from inside the app:** STREDS checks this repository's releases, shows the patch notes, and updates
  itself (and the PC helper) when you agree.
- A phone helper (Android), working like the PC helper.
- Themes with your own pictures; a turned keyboard for portrait mode.
- Watch parties: a relay for strict routers, handing the party on when the host leaves, reactions.
- Offline: whole seasons at once, size estimates.

---

## Building from source

See [BUILDING.md](BUILDING.md). In short: devkitPro (devkitARM, libctru, citro2d / citro3d), a cut-down FFmpeg 7.1
built by `third_party/build_ffmpeg.sh`, then `make` for the `.3dsx` and `make cia` for the `.cia`. The helper is
Go: `sh pc-helper/build.sh`.

---

## Credits

**Brought to you, and powered by Claude Opus 😎**

### Clownsec and Big Top

**Clownsec Big Top** by brAinphreAk ([github.com/brainphreak/clownsec-bigtop](https://github.com/brainphreak/clownsec-bigtop),
[clownsec.com](https://clownsec.com)) is a PC app that streams video to the 3DS. It played a large part in STREDS:

- **2D to 3D:** the PC helper's 2D-to-3D conversion (`pc-helper/src/depth3d`) is Big Top's depth converter
  (LGPL-2.1-or-later): ONNX Runtime on the graphics card with Big Top's depth models (MiDaS and Distill-Any-Depth),
  downloaded from Big Top's GitHub release or its clownsec.com mirror.
- **Old 3DS video:** the helper's MobiClip streams follow Big Top's lead throughout: the live moflex stream with
  IMA-ADPCM sound, each 3D eye a full 400x240 picture, the encoder's tuning as Big Top sets it, and pictures piped
  into the encoder as Big Top feeds its screen mirroring. The MobiClip encoder itself (`moflex-ffmpeg.exe`,
  [Mobipeg-MOFLEX](https://github.com/Oldhimaster1/Mobipeg-MOFLEX), GPL-2.0) comes with Big Top: the helper uses the
  copy of an installed Big Top, or, if you agree, downloads Big Top's release from its GitHub page and takes the encoder
  out of it. STREDS does not ship it.
- **Old 3DS playback:** the MobiClip decoder in `source/mobiclip/` comes from **Clownsec Moflex Player**
  ([github.com/brainphreak/clownsec-moflex-player](https://github.com/brainphreak/clownsec-moflex-player),
  LGPL-2.1-or-later): FFmpeg's MobiClip decoder hand-optimized for the 3DS's ARM11, with ARMv6 assembly. Its player
  (the "3D ring engine") also showed how to keep 3D smooth on an Old 3DS: banking decoded pictures to coast through
  busy scenes, and dropping late ones only while the screen has something to show. See
  `source/mobiclip/README.md` for what was changed.

Thank you, brAinphreAk.

### Other 3DS projects

- **FourthTube** by erievs ([github.com/erievs/FourthTube](https://github.com/erievs/FourthTube)), a YouTube app for
  the 3DS: STREDS asks YouTube for videos the way FourthTube does, uses its approach to the New 3DS's extra CPU
  cores, and the TV sign-in it uses.

### Data and services

- **Stremio** (the account, library and addon protocol), **Cinemeta** and **metahub** (titles and pictures).
- **stremio-addons.net** (the community addon list and search).
- **arm.haglund.dev** (matching the IDs of anime).
- **Skip intro:** [TheIntroDB](https://theintrodb.org), [IntroDB](https://introdb.app) and AniSkip.
  Contains data from IntroDB, available under the Open Database License (ODbL).
- **YouTube.**

### Libraries in the 3DS app

- [FFmpeg](https://ffmpeg.org) 7.1 (LGPL-2.1, built without GPL parts): demuxing and decoding. What STREDS changes in
  it is in `third_party/build_ffmpeg.sh` and `third_party/h264_arm11.c`.
- [libctru](https://github.com/devkitPro/libctru), [citro2d](https://github.com/devkitPro/citro2d) and
  [citro3d](https://github.com/devkitPro/citro3d) (zlib), devkitPro / devkitARM.
- [curl](https://curl.se) (curl licence), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) (Apache-2.0),
  [zlib](https://zlib.net).
- Keyboard dictionary: [wordfreq](https://github.com/rspeer/wordfreq) by Robyn Speer (CC-BY-SA 4.0) and
  [LDNOOBW](https://github.com/LDNOOBW) (CC-BY 4.0): see `romfs/kb/CREDITS.txt`.

### Libraries and tools in the PC helper

- [anacrolix/torrent](https://github.com/anacrolix/torrent) (MPL-2.0) and its dependencies, including
  [Pion](https://github.com/pion/webrtc) (MIT); [purego](https://github.com/ebitengine/purego) (Apache-2.0).
- [ONNX Runtime](https://onnxruntime.ai) (MIT) with DirectML; the MiDaS and Distill-Any-Depth models (MIT).
- Downloaded on first start, only if you agree: [FFmpeg](https://www.gyan.dev/ffmpeg/builds/) builds by gyan.dev
  (GPL), [yt-dlp](https://github.com/yt-dlp/yt-dlp) (Unlicense / GPL builds), and Big Top's release for the MobiClip encoder
  (GPL, see above).

### Building the .cia

- [makerom](https://github.com/3DSGuy/Project_CTR) (3DSGuy), [bannertool](https://github.com/carstene1ns/3ds-bannertool)
  (carstene1ns), [pycgfx](https://github.com/skyfloogle/pycgfx) (skyfloogle) for the 3D banner.

---

## Licences

STREDS's own code is under the **GPL-3.0** ([LICENSE](LICENSE)).

Each part from others keeps its own licence: FFmpeg and the MobiClip decoder under the LGPL-2.1-or-later (their source and
licence texts are in this repository: `third_party/build_ffmpeg.sh`, `source/mobiclip/COPYING.LGPL`), the 2D-to-3D
converter under the LGPL-2.1-or-later (`pc-helper/src/depth3d/LICENSE-LGPL.txt`), and the libraries above under
theirs.
