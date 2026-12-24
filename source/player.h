// Video player: HTTP stream -> FFmpeg demuxer -> H.264 (New 3DS hardware or
// FFmpeg software), moflex, AAC/MP3/PCM audio -> top screen + speakers.
#pragma once
#include <3ds.h>
#include <citro2d.h>

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "subtitles.h"

#include "keepup.h"
#include "netstream.h"
#include "stretch.h"

struct AVFormatContext;
struct AVIOContext;
struct AVCodecContext;
struct AVBSFContext;
struct AVPacket;
struct AVFrame;

// How the picture fills the screen.
enum class PictureMode { Fit, Fill, Stretch, Original, Count };
// Picture flips (a fallback if a video shows upside down or mirrored).
enum class PictureFlip { None, Vertical, Horizontal, Both, Count };

class Player {
public:
    // An audio or subtitle track inside the file.
    struct Track {
        std::string lang, title, codec;
        int channels = 0;
        int stream = -1;  // FFmpeg stream index
    };

    Player();
    ~Player();

    // Draws a pw x ph picture held in texture rows firstRow .. firstRow+ph-1
    // (memory row 0 = the texture's top), as video frames and posters are.
    static void drawTexture(C3D_Tex* tex, int pw, int ph, int firstRow, float x, float y, float w, float h,
                            bool flipH = false, float depth = 0.5f, int firstCol = 0, int rotate = 0);

    // Side-by-side 3D video (2D to 3D from the PC helper): each frame holds the left eye then the
    // right; draw() shows the half of the eye set here (0 left, 1 right).
    void setSideBySide(bool on) { sbs_ = on; }
    bool sideBySide() const { return sbs_; }
    void setEye(int eye) { eye_ = eye; }

    // Call once at startup / exit (sound hardware).
    static void initAudio();
    static void exitAudio();
    static bool audioAvailable();

    // Blocking: connects, reads the file header, starts playback at startSeconds.
    // Call prepareOpen() first (main thread); cancelOpen() from another thread
    // makes a running open() give up.
    void prepareOpen() { openCanceled_ = false; }
    bool cancelRequested() const { return openCanceled_; }
    void cancelOpen() {
        openCanceled_ = true;
        net_.abort();
        net2_.abort();
    }
    // audioUrl: the sound in a separate file (YouTube's higher qualities), or "". sbs: the picture is two eyes side by
    // side (a 3D video the PC helper converted for offline; MobiClip: the eyes as frames of their own).
    // whole: the picture is shown whole, no black bars looked for (the intro: mostly black, its dark edges aren't bars).
    bool open(const std::string& url, double startSeconds, bool allowHardware, std::string& err, const std::string& audioUrl = "",
              bool sbs = false, bool whole = false);
    // An HLS stream (.m3u8) is playing (live ones can't seek).
    bool isHls() const { return net_.isHls(); }
    // A PC helper stream: already starts at startSeconds (timestamps are movie
    // time), can't seek itself. seek() then only records the wish:
    // takeLiveSeek() hands it to the app, which reopens at the new time.
    bool openLive(const std::string& url, double startSeconds, double duration, bool allowHardware, std::string& err);
    bool isLive() const { return live_; }
    bool takeLiveSeek(double& seconds);
    // Torrent progress ("Torrent: 9 peers, 640 KB/s"), "" for HTTP sources.
    std::string netStatus() { return net_.status(); }
    void close();
    bool isOpen() const { return thread_ != nullptr; }

    // Main thread, once per frame after C3D_FrameBegin and before drawing.
    void update();
    // The next picture's time has come (the Old 3DS draws the screens only then, see main.cpp).
    bool pictureDue();
    // Draws the video into the rectangle (call inside the top screen scene).
    // rotate: the picture turned clockwise in quarter turns (0-3), after any flip
    void draw(float x, float y, float w, float h, PictureMode mode = PictureMode::Fit, PictureFlip flip = PictureFlip::None,
              int rotate = 0);

    // Audio track picked when a file opens, by language ("eng"); "" = the file's default.
    void setPreferredAudio(const std::string& lang) { preferredAudio_ = lang; }
    void setPreferredAudioIndex(int i) { preferredAudioIdx_ = i; }  // (live streams only: a shared helper stream)
    // Seconds buffered before playback starts (next open). Enough to play on without stuttering.
    void setPreroll(double secs) { prerollSecs_ = secs; }
    std::vector<Track> audioTracks();
    int currentAudio();          // index into audioTracks(), -1 = none
    void selectAudio(int index); // switches while playing (not for PC helper streams)

    // Text subtitle tracks inside the file (SRT, ASS, WebVTT, MP4 text).
    std::vector<Track> subtitleTracks();
    bool subtitleAt(int index, double t, std::string& out);

    void togglePause();
    bool paused() const { return paused_; }
    // HOME Menu / sleep (main.cpp's APT hook): the playback thread stops touching the decoder (MVD), Y2R and the
    // DSP until release(). holdAndWait waits up to ms for it to stop; false if it didn't in time.
    bool holdAndWait(int ms);
    void release();
    void seek(double seconds);  // absolute
    double position();          // seconds
    double duration() const { return duration_; }
    bool buffering() const { return preroll_ || net_.waiting(); }
    // Where the picture was last drawn (screen pixels).
    void pictureRect(float& x, float& y, float& w, float& h) const { x = lastX_, y = lastY_, w = lastW_, h = lastH_; }
    // Average colours of n stretches along one edge of the shown frame (side 0 left, 1 right, 2 top,
    // 3 bottom; screen order), as 0xRRGGBB. false if no frame yet.
    bool edgeColors(int side, int n, u32* out);
    // Where the PC helper put the picture inside the bars of its MobiClip streams (from its /status), used for the
    // next live streams opened; nullptr / width 0: find the bars from the pictures.
    void setPictureHint(const int* pic2d, const int* pic3d);
    bool ended() const { return ended_; }
    std::string error();
    // The hardware decoder turned down a keyframe (nothing more went to it): reopen the video in software.
    bool hwRejected() const { return hwRejected_; }
    // Software decoding can't keep up with this video even with its shortcuts (for ~10 s less than 70 % of its pictures
    // on screen, or all of them late): a smaller version would play smoothly. Once per open.
    bool tooSlow() const { return tooSlow_; }
    int videoWidth() const { return vw_; }
    int videoHeight() const { return vh_; }
    const std::string& audioUrl() const { return audioUrl_; }  // the separate sound file ("" if none)
    int bufferedKB() { return net_.bufferedAheadKB(); }
    void setVolume(float v);  // 0..4 (above 1 amplifies)
    // Playback speed, a little off 1 (a watch party guest catching up or easing back): the sound plays that much
    // faster or slower and the picture follows it (late frames skipped). Back to 1 on each open.
    void setRate(double r);
    double rate() const { return rate_; }
    float volume() const { return volume_; }
    std::string info();

private:
    volatile bool openCanceled_ = false;
    bool live_ = false;
    double liveDuration_ = 0;
    bool liveSeekPending_ = false;
    double liveSeekTarget_ = 0;
    bool openCommon(const std::string& url, double startSeconds, bool allowHardware, std::string& err);

    struct Slot {
        uint8_t* buf = nullptr;
        double pts = 0;
        bool ready = false;
    };

    static int readPacket(void* opaque, uint8_t* buf, int size);
    static int64_t seekStream(void* opaque, int64_t offset, int whence);
    static int readPacket2(void* opaque, uint8_t* buf, int size);
    static int64_t seekStream2(void* opaque, int64_t offset, int whence);
    bool openAudioFile(const std::string& url, std::string& err);
    static void audioOpenMain(void* arg);
    void joinAudioOpen();
    Thread audioOpenThread_ = nullptr;
    bool audioOpenOk_ = false;
    std::string audioOpenErr_;
    int audio2Index_ = -1;
    void resetIo(AVFormatContext* f, AVIOContext* io, NetStream& n);
    static void threadMain(void* arg);
    void run();

    bool setupVideo(bool allowHardware, std::string& err);
    bool setupAudio(std::string& err);
    void switchAudio(int index);
    void storeSubtitle(AVPacket* pkt);
    void doSeek();
    void flushQueues();
    bool demuxOne();
    double queuedSeconds() const;
    float lastX_ = 0, lastY_ = 0, lastW_ = 0, lastH_ = 0;  // where draw() put the picture (on screen, after turning)
    void decodeVideo(AVPacket* pkt);
    void decodeVideoHw(AVPacket* pkt);
    void decodeVideoSw(AVPacket* pkt);
    void outputSwFrame(AVFrame* f);
    void findBars(const AVFrame* f);
    void findBarsHw(const u16* px);
    template <class F> void scanBars(int w, int h, F bright);
    int looks_ = 0, bx0_ = 0, bx1_ = 0, by0_ = 0, by1_ = 0;  // bars seen so far (a video's own: used after 5 looks)
    int hint_[2][4] = {};   // the helper's picture inside the bars: [0] 2D, [1] 3D (x, y, w, h; w 0 = not said)
    bool barsKnown_ = false;  // this stream's bars came from the helper (or it has none: whole_): not looked for
    bool whole_ = false;      // open(..., whole): no bars looked for
    bool content(int& c0, int& c1, int& r0, int& r1);
    unsigned texFrames_ = 0, texSeen_ = ~0u;  // pictures put in the texture / the last one edgeColors saw
    bool padded_ = false;                   // black bars may be inside the picture (Old 3DS streams)
    int cx0_ = 0, cx1_ = 0, cy0_ = 0, cy1_ = 0;  // the picture inside them (cx1_ 0: not known yet)
    unsigned barCheck_ = 0;
    void finishConversion(bool keep);
    void tickClock();
    // Old 3DS, H.264: FFmpeg decodes into these pieces of linear memory, where the colour converter reads by itself.
    // Copying each picture there took ~4 ms at 360p (simulated). None free: FFmpeg's own memory, and the copy.
    static const int kPicBufs = 8;
    uint8_t* picMem_[kPicBufs] = {};
    bool picUsed_[kPicBufs] = {};  // (picLock_: the decoding threads ask for them)
    size_t picBytes_ = 0;          // one's size; 0: not used for this video
    LightLock picLock_;
    bool inPlaceOk_ = true;
    AVFrame* convFrame_ = nullptr;  // the picture the converter is reading, held until it's done
    static int givePicture(AVCodecContext* c, AVFrame* f, int flags);
    static void takePicture(void* opaque, uint8_t* data);
    Handle convDone_ = 0;        // the colour converter's end event while it converts a picture
    struct Slot* convSlot_ = nullptr;
    double convPts_ = 0;
    bool convRight_ = false;
    bool renderHwFrame();
    bool decodeAudio(AVPacket* pkt);
    void audioFrameToPcm(AVFrame* f);
    void submitPcm(bool flush);
    void pushPcm(const int16_t* p, int frames, double pts);  // a decoded frame's samples: stretched if not speed 1
    void stagePcm(const int16_t* p, int frames, double pts, double rate);
    int freeWaveBufs();
    int queuedWaveBufs();
    Slot* waitFreeSlot();
    bool mvdStart();
    void mvdStop();
    double audioClock();

    NetStream net_;
    AVFormatContext* fmt_ = nullptr;
    AVIOContext* avio_ = nullptr;
    // The sound in its own file (fmt2_ holds stream aIndex_ then; packets come from whichever file is behind).
    std::string audioUrl_;
    NetStream net2_;
    AVFormatContext* fmt2_ = nullptr;
    AVIOContext* avio2_ = nullptr;
    bool eof1_ = false, eof2_ = false;
    double lastVRead_ = -1e9, lastARead_ = -1e9;
    // The sound stopped arriving while pictures still do (watchSound): media time of the last video / sound
    // packet read, the first video packet since the last (re)start, and the reopens tried for it.
    double lastVPkt_ = -1e9, lastAPkt_ = -1e9, firstVPkt_ = -1e9, soundFixAt_ = -1e9;
    int soundFixes_ = 0;
    void watchSound();
    AVFormatContext* afmt() const { return fmt2_ ? fmt2_ : fmt_; }
    AVCodecContext* vdec_ = nullptr;
    struct MobiDec* mobi_ = nullptr;  // MobiClip: the fast decoder (then vdec_ is unused)
    AVCodecContext* adec_ = nullptr;
    AVBSFContext* bsf_ = nullptr;
    AVFrame* frame_ = nullptr;
    int vIndex_ = -1, aIndex_ = -1;
    double vTimeBase_ = 0, aTimeBase_ = 0;
    // The helper's moflex stream for an Old 3DS (MobiClip): its timestamps start at 0 wherever it started (tsShift_
    // = where), and in 3D the eyes come as separate frames, left then right (eyes_: frame n is eye n&1 of picture n/2,
    // each converted into its half of an 800-wide picture; the picture shows once both halves are in).
    bool eyes_ = false;
    double tsShift_ = 0;
    struct Slot* eyeSlot_ = nullptr;  // the picture whose left eye is in, waiting for its right
    // The picture last copied to the texture: kept from the decoder until the next update (the copy is only queued
    // inside a frame; it runs when the frame is drawn, and C3D_FrameBegin waits for that).
    struct Slot* heldSlot_ = nullptr;
    double vSecs(int64_t ts) const { return (eyes_ ? (double)(ts >> 1) : (double)ts) * vTimeBase_ + tsShift_; }
    double aSecs(int64_t ts) const { return ts * aTimeBase_ + tsShift_; }
    std::deque<AVPacket*> vq_, aq_;
    int64_t queuedBytes_ = 0;
    bool demuxEof_ = false, drained_ = false;

    // Video output
    bool hw_ = false, mvdOn_ = false;
    bool scaleHalf_ = false;
    int vw_ = 0, vh_ = 0;          // decoded size
    int dispW_ = 0, dispH_ = 0;    // size in the texture
    int tw_ = 0, th_ = 0;          // texture size
    int inW_ = 0, inH_ = 0;        // hardware output buffer size
    float aspect_ = 1;             // display aspect ratio
    bool sbs_ = false;
    int eye_ = 0;
    // Decoded pictures waiting to be shown. Hardware decoding: 3 (big buffers). Software: up to 8 (~4 MB in 3D), so the
    // decoder works ahead and a short hiccup doesn't show a picture late (3 was just in time on an Old 3DS in 3D:
    // one pair half made, one being converted, at most one waiting).
    // Decoded pictures waiting for their time. Software decoding banks as many as memory allows (up to 40, ~1.7 s
    // of 3D): an Old 3DS decodes calm stretches faster than real time and coasts on them through busy ones (as
    // Clownsec's player does). The hardware decoder keeps 3.
    static const int kMaxSlots = 40;
    static const int kPrerollSlots = 8;            // ready pictures a start waits for (not the whole bank)
    static const size_t kSlotReserve = 6u << 20;   // linear memory left free for the rest of the app
    Slot slots_[kMaxSlots];
    int nSlots_ = 3;
    struct SlotRange {
        Slot *b, *e;
        Slot* begin() const { return b; }
        Slot* end() const { return e; }
    };
    SlotRange activeSlots() { return {slots_, slots_ + nSlots_}; }
    unsigned shownLate_ = 0;  // pictures put on screen more than a refresh after their time
    unsigned keyJumps_ = 0;   // MobiClip: jumps to a later keyframe because decoding fell behind (see decodeVideoSw)
    // The whole video, not just its start (UI thread writes, decode thread logs and resets; a torn read only blurs one
    // line): new pictures that came more than 80 ms after the last one (a visible stutter at 24 fps), the longest
    // wait, the fewest pictures ready
    unsigned gaps_ = 0;
    int maxGapMs_ = 0, minReady_ = 99;
    u64 lastNewPicAt_ = 0;
    volatile u32 lastShownMs_ = 0;  // (u32 ms: read by the decode thread) when a new picture last went on screen
    bool keptLate_ = false;         // 3D: a late left eye was kept (the screen was starving): keep its right
    unsigned loggedLate_ = 0, loggedShownLate_ = 0, loggedJumps_ = 0, loggedGaps_ = 0;
    u64 summaryAt_ = 0;
    C3D_Tex tex_;
    bool texReady_ = false, haveFrame_ = false;
    int noPictures_ = 0;  // video packets in a row that gave no picture (decodeVideoSw)
    volatile bool flipV_ = false;  // write frames bottom row first (Flip: vertical)
    int nalLogged_ = 0;            // hardware decoder log lines so far
    int nalFed_ = 0;               // units sent to the hardware decoder in this video
    bool hwNeedKey_ = true;        // hardware decoder: no keyframe taken yet (dependent pictures wait)
    int hwSkipped_ = 0;
    bool hwRejected_ = false;      // the hardware decoder turned down a keyframe: nothing more goes to it
    u32 picHash_[8] = {};          // fingerprints of the last pictures shown (order check)
    unsigned picHashAt_ = 0, backJumps_ = 0;
    int texFirstRow_ = 0;         // texture row where the shown frame starts (see drawTexture)
    double shownPts_ = -1;         // pts of the frame in the texture
    bool y2rOn_ = false;
    uint8_t* nalBuf_ = nullptr;    // linear, for the hardware decoder
    uint8_t* y2rIn_ = nullptr;     // linear, Y/U/V planes for colour conversion
    std::vector<double> hwPts_;    // pts of packets sent to the hardware decoder
    int hwErrors_ = 0;
    int slowCopies_ = 0;  // picture copies over 200 ms logged
    bool lagging_ = false;        // (not H.264: FFmpeg leaves out what it can)
    KeepUp keep_;                 // H.264: which pictures to leave out when decoding can't keep up
    int lengthBytes_ = 0;         // (see sparePicture)
    double frameSecs_ = 1 / 30.0;
    unsigned leftOut_ = 0, loggedLeftOut_ = 0;  // pictures left out
    unsigned shownNew_ = 0, loggedShown_ = 0;   // new pictures put on screen
    double worstLate_ = 0;        // the latest of them this second, in seconds
    int troubleLines_ = 0;
    int heavySecs_ = 0;           // seconds the software decoder couldn't keep up (tooSlow)
    volatile bool tooSlow_ = false;
    bool cpuRaised_ = false;
    bool swHalf_ = false;  // software pictures halved (2x2 average) while copied for the colour converter  // core 1's share raised for decoding threads

    // Audio output
    static const int kWaveBufs = 12, kWaveSamples = 4096;
    ndspWaveBuf wave_[kWaveBufs];
    double wavePts_[kWaveBufs];
    double waveRate_[kWaveBufs];   // media seconds per played second in each (setRate's speed when it was made)
    int16_t* pcm_ = nullptr;       // linear, kWaveBufs * kWaveSamples stereo
    int nextWave_ = 0;
    std::vector<int16_t> staging_;
    double stagingPts_ = -1;
    double stagingRate_ = 1.0;
    std::vector<int16_t> framePcm_;  // one decoded frame as 16-bit stereo
    Stretch stretch_;                // setRate without changing the pitch
    int sampleRate_ = 0;
    float volume_ = 1.0f;

    // Tracks
    std::string preferredAudio_;
    int preferredAudioIdx_ = -1;  // a PC helper stream with every sound track: the one picked (index among them)
    std::vector<Track> audioList_;
    volatile int pendingAudio_ = -1;
    struct SubStream {
        Track info;
        int codec = 0;
        std::map<int64_t, SubtitleCue> cues;  // by start time in ms
    };
    std::vector<SubStream> subStreams_;   // guarded by lock_
    uint8_t* tileBuf_ = nullptr;          // linear, hardware frames converted to tiles
    uint8_t* midTiled_ = nullptr;         // big hardware frames (720p): tiled at full size, before halving
    uint8_t* midLinear_ = nullptr;        // ... halved, rows again (then tiled into tileBuf_)
    uint8_t* halfRows_ = nullptr;         // one side (left / right half) of a big frame, rows
    uint8_t* halfSmall_ = nullptr;        // that side halved
    uint8_t* discardBuf_ = nullptr;       // a late hardware frame is taken out of the decoder into here
    int codedW_ = 0, codedH_ = 0;         // hardware decoder frame size (whole macroblocks)
    std::string videoInfo_;

    // Shared state (main <-> decode thread)
    LightLock lock_;
    Thread thread_ = nullptr;
    volatile bool quit_ = false, paused_ = false, preroll_ = true, ended_ = false;
    volatile bool seekPending_ = false;
    volatile bool hold_ = false, held_ = false;  // holdAndWait / release (HOME Menu, sleep)
    u64 prerollSince_ = 0;
    volatile int lateFrames_ = 0;       // frames dropped as late since playback (re)started; logged after 6 s
    volatile u64 startedAt_ = 0;
    u64 diagFrom_ = 0;                  // when the second being counted began
    u64 diagAt_ = 0;                    // decode thread: per-second timing log in the first seconds after a start
    u64 demuxUs_ = 0, vdecUs_ = 0, adecUs_ = 0;
    u64 outWaitTicks_ = 0, outSlotTicks_ = 0, outCopyTicks_ = 0;  // ... of it: the converter, a free slot, the copy
    u64 outTicks_ = 0;  // software video: time in outputSwFrame (copy + colour conversion), this second
    int demuxN_ = 0, vdecN_ = 0, holdN_ = 0;
    double prerollSecs_ = 2.5;
    bool rebuffering_ = false;  // buffering because the sound ran dry mid-video (not a start or a jump)
    double prerollScale_ = 1;          // heavier videos (more data a second) wait longer: 1..2, set by open()         // decode thread: when this preroll began
    volatile double seekTarget_ = 0, dropUntil_ = -1;
    volatile double clock_ = 0;    // last known playback position
    double rate_ = 1.0;            // playback speed (setRate)
    double wallBase_ = 0;          // video-only clock: clock_ at wallStart_
    uint64_t wallStart_ = 0;
    double duration_ = 0;
    std::string error_, info_;
};
