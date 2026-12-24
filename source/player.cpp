#include "player.h"
#include "brand.h"
#include "memwatch.h"
#include "applog.h"
#include "threads.h"
#include "mobiclip/mobidec.h"

#include <arm_acle.h>
#include <malloc.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
}

static bool s_audioOk = false;
static const int kChannel = 0;
static const int64_t kMaxQueuedBytes = 8 * 1024 * 1024;
// Before playing (and after a seek or running dry): this much video read ahead, most of the sound decoded,
// all frame slots full - so playback doesn't stutter as it starts. Slow sources start anyway after kPrerollMaxMs.
static const double kPrerollSecs = 2.5;
static const u64 kPrerollMaxMs = 8000;
static const size_t kNalBufSize = 1024 * 1024;

void Player::initAudio() { s_audioOk = R_SUCCEEDED(ndspInit()); }
void Player::exitAudio() {
    if (s_audioOk) ndspExit();
    s_audioOk = false;
}
bool Player::audioAvailable() { return s_audioOk; }

static double nowMs() { return (double)osGetTime(); }

static int pow2(int v) {
    int p = 64;
    while (p < v) p <<= 1;
    return p;
}

Player::Player() {
    LightLock_Init(&lock_);
    LightLock_Init(&picLock_);
    memset(wave_, 0, sizeof wave_);
}

Player::~Player() { close(); }

// ------------------------------------------------------------------ I/O glue --

static int s_ffLogLines = 0, s_ioLog = 0;
static char s_ffLast[400];
static void ffLog(void* avcl, int level, const char* fmt, va_list vl) {
    if (level > AV_LOG_VERBOSE || s_ffLogLines >= 60) return;
    char b[400];
    vsnprintf(b, sizeof b, fmt, vl);
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r')) b[--n] = 0;
    if (level <= AV_LOG_FATAL) {  // (an assertion: FFmpeg calls abort() next, before the log reaches the SD card)
        if (FILE* f = fopen(APP_DIR "/crash.txt", "a")) fprintf(f, "ffmpeg fatal: %s\n", b), fclose(f);
    }
    if (!n || !strcmp(b, s_ffLast)) return;  // (repeats: once)
    strcpy(s_ffLast, b);
    ++s_ffLogLines;
    const AVClass* c = avcl ? *(const AVClass**)avcl : nullptr;
    applog::log("ffmpeg %s: %s", c ? c->item_name(avcl) : "-", b);
}

// Free memory for the logs: in all, and the biggest single piece malloc still gives.
static std::string heapInfo() {
    // (was a malloc search up to 64 MB: it said 64 MB on an Old 3DS that had run out)
    extern char* fake_heap_end;
    struct mallinfo mi = mallinfo();
    char* top = (char*)sbrk(0);
    unsigned fresh = top && fake_heap_end > top ? (unsigned)(fake_heap_end - top) : 0;
    char b[128];
    snprintf(b, sizeof b, "heap %u KB used, %u KB free inside it, %u KB never handed out", (unsigned)(mi.uordblks / 1024),
             (unsigned)(mi.fordblks / 1024), fresh / 1024);
    return b;
}

int Player::readPacket(void* opaque, uint8_t* buf, int size) {
    auto* p = static_cast<Player*>(opaque);
    if (p->openCanceled_) return AVERROR_EXIT;
    int n = p->net_.read(buf, size);
    if (n <= 0 && s_ioLog < 20)
        ++s_ioLog, applog::log("io: read %d at %lld -> %d (%s)", size, (long long)p->net_.position(), n, p->net_.error().c_str());
    if (n == 0) return AVERROR_EOF;
    if (n < 0) return p->quit_ ? AVERROR_EXIT : AVERROR(EIO);
    return n;
}

int Player::readPacket2(void* opaque, uint8_t* buf, int size) {
    auto* p = static_cast<Player*>(opaque);
    if (p->openCanceled_) return AVERROR_EXIT;
    int n = p->net2_.read(buf, size);
    if (n == 0) return AVERROR_EOF;
    if (n < 0) return p->quit_ ? AVERROR_EXIT : AVERROR(EIO);
    return n;
}

int64_t Player::seekStream2(void* opaque, int64_t offset, int whence) {
    auto* p = static_cast<Player*>(opaque);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return p->net2_.size();
    int64_t target = whence == SEEK_SET ? offset
                   : whence == SEEK_CUR ? p->net2_.position() + offset
                   : whence == SEEK_END ? p->net2_.size() + offset
                                        : -1;
    if (target < 0) return -1;
    return p->net2_.seek(target);
}

// After an HLS jump: what the demuxer had read ahead is from before it.
void Player::resetIo(AVFormatContext* f, AVIOContext* io, NetStream& n) {
    if (!f || !io) return;
    avformat_flush(f);
    io->buf_ptr = io->buf_end = io->buffer;
    io->eof_reached = 0;
    io->error = 0;
    io->pos = n.position();
}

bool Player::openAudioFile(const std::string& url, std::string& err) {
    net2_.setSmall(true);
    net2_.setMaxHeight(0);
    if (!net2_.open(url, err, &openCanceled_, false)) { err = "sound file: " + err; return false; }
    const int kAvioSize = 32 * 1024;
    uint8_t* buf = (uint8_t*)av_malloc(kAvioSize);
    avio2_ = avio_alloc_context(buf, kAvioSize, 0, this, readPacket2, nullptr, seekStream2);
    fmt2_ = avformat_alloc_context();
    if (!avio2_ || !fmt2_) { err = "out of memory"; return false; }
    fmt2_->pb = avio2_;
    if (net2_.size() < 0) avio2_->seekable = 0;
    fmt2_->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_open_input(&fmt2_, "sound", nullptr, nullptr) < 0) {
        fmt2_ = nullptr;
        err = "couldn't read the sound file";
        return false;
    }
    if (avformat_find_stream_info(fmt2_, nullptr) < 0) { err = "couldn't read the sound file's stream info"; return false; }
    int a = av_find_best_stream(fmt2_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (a < 0) { err = "the sound file has no sound"; return false; }
    for (unsigned i = 0; i < fmt2_->nb_streams; ++i) fmt2_->streams[i]->discard = (int)i == a ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    audio2Index_ = a;
    return true;
}

// The separate sound file (YouTube) opens on its own thread while the picture file opens: each takes a few seconds
// of network round trips on the 3DS.
void Player::audioOpenMain(void* arg) {
    auto* p = static_cast<Player*>(arg);
    u64 t0 = osGetTime();
    p->audioOpenOk_ = p->openAudioFile(p->audioUrl_, p->audioOpenErr_);
    applog::log("player: sound file opened in %llu ms%s", osGetTime() - t0, p->audioOpenOk_ ? "" : " (failed)");
}

void Player::joinAudioOpen() {
    if (!audioOpenThread_) return;
    threadJoin(audioOpenThread_, U64_MAX);
    threadFree(audioOpenThread_);
    audioOpenThread_ = nullptr;
}

int64_t Player::seekStream(void* opaque, int64_t offset, int whence) {
    auto* p = static_cast<Player*>(opaque);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return p->net_.size();
    int64_t target = whence == SEEK_SET ? offset
                   : whence == SEEK_CUR ? p->net_.position() + offset
                   : whence == SEEK_END ? p->net_.size() + offset
                                        : -1;
    if (target < 0) return -1;
    int64_t from = p->net_.position(), r = p->net_.seek(target);
    if (s_ioLog < 20) ++s_ioLog, applog::log("io: seek %lld (whence %d) from %lld -> %lld", (long long)offset, whence, (long long)from, (long long)r);
    return r;
}

// --------------------------------------------------------------- open/close --

bool Player::open(const std::string& url, double startSeconds, bool allowHardware, std::string& err, const std::string& audioUrl,
                  bool sbs, bool whole) {
    sbs_ = sbs;
    close();
    whole_ = whole;
    live_ = false;
    audioUrl_ = audioUrl;
    return openCommon(url, startSeconds, allowHardware, err);
}

bool Player::openLive(const std::string& url, double startSeconds, double duration, bool allowHardware, std::string& err) {
    sbs_ = url.find("&sbs=1") != std::string::npos;  // the helper's 2D-to-3D stream
    close();
    whole_ = false;
    live_ = true;
    audioUrl_.clear();
    liveDuration_ = duration;
    return openCommon(url, startSeconds, allowHardware, err);
}

bool Player::takeLiveSeek(double& seconds) {
    LightLock_Lock(&lock_);
    bool pending = liveSeekPending_;
    seconds = liveSeekTarget_;
    liveSeekPending_ = false;
    LightLock_Unlock(&lock_);
    return pending;
}

bool Player::openCommon(const std::string& url, double startSeconds, bool allowHardware, std::string& err) {
    s32 oldPrio = 0x31;
    svcGetThreadPriority(&oldPrio, CUR_THREAD_HANDLE);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2E);
    applog::log("player: start step: priority 0x%lx -> 0x2E", (long)oldPrio);
    struct Back { s32 p; ~Back() { svcSetThreadPriority(CUR_THREAD_HANDLE, p); } } back{oldPrio};
    liveSeekPending_ = false;
    quit_ = false;
    paused_ = false;
    ended_ = false;
    seekPending_ = false;
    preroll_ = true;
    rebuffering_ = false;
    dropUntil_ = -1;
    wallBase_ = 0;
    wallStart_ = osGetTime();
    nextWave_ = 0;
    stagingPts_ = -1;
    shownPts_ = -1;
    demuxEof_ = drained_ = false;
    error_.clear();
    clock_ = startSeconds;
    hwErrors_ = 0;
    nalFed_ = 0, hwSkipped_ = 0, hwNeedKey_ = true, hwRejected_ = false;
    backJumps_ = 0, picHashAt_ = 0;
    for (u32& h : picHash_) h = 0;
    lagging_ = false;
    keep_.reset();
    leftOut_ = loggedLeftOut_ = shownNew_ = loggedShown_ = 0, worstLate_ = 0, troubleLines_ = 0;
    heavySecs_ = 0, tooSlow_ = false;

    // FFmpeg's warnings and errors into the log (at most 40 a video): its error codes alone didn't say what failed.
    av_log_set_level(AV_LOG_VERBOSE);
    s_ffLogLines = 0, s_ioLog = 0, s_ffLast[0] = 0;
    av_log_set_callback(ffLog);
    eof1_ = eof2_ = false;
    lastVRead_ = lastARead_ = -1e9;
    lastVPkt_ = lastAPkt_ = firstVPkt_ = -1e9;
    net_.setSmall(false);
    // HLS: the version this console decodes (software decoding: 480p at most, it can't do pictures over 1024 across).
    // HLS straight from its server (not through the PC helper, whose streams come through openLive) is always
    // software decoded: the hardware decoder showed its pictures out of order (back and forth).
    // (the Old 3DS: 240p, as its YouTube videos, or the smallest there is)
    net_.setMaxHeight(applog::oldConsole() ? 240 : memwatch::shortGiven() ? 360 : !allowHardware || !live_ ? 480 : 720);
    u64 openT0 = osGetTime();
    audioOpenOk_ = false, audioOpenErr_.clear(), audio2Index_ = -1;
    if (!live_ && !audioUrl_.empty()) {
        audioOpenThread_ = threadCreate(audioOpenMain, this, 256 * 1024, 0x30, -2, false);
        if (!audioOpenThread_) audioOpenThread_ = threadCreate(audioOpenMain, this, 256 * 1024, 0x30, 0, false);
    }
    bool audioStarted = audioOpenThread_ != nullptr;
    // Little memory: the H.264 decoder's room is kept free of the network's buffers from the start. It needs 826 KB
    // in one piece for each decoding thread, and found none in 6 MB of smaller ones (no version of a video started).
    struct Room {
        void* p = nullptr;
        void take() {
            unsigned used, left;
            memwatch::figures(used, left);
            if (!p && memwatch::tight() && left > 8 * 1024) p = malloc(1740 * 1024);
        }
        void drop() { free(p), p = nullptr; }
        ~Room() { drop(); }
    } room;
    if (!live_) room.take();
    if (!net_.open(url, err, &openCanceled_, live_)) {
        joinAudioOpen();
        return false;
    }
    if (openCanceled_) {
        err = "canceled";
        joinAudioOpen();
        net_.close();
        return false;
    }
    applog::log("player: video server answered in %llu ms", osGetTime() - openT0);

    const int kAvioSize = 64 * 1024;
    uint8_t* avioBuf = (uint8_t*)av_malloc(kAvioSize);
    avio_ = avio_alloc_context(avioBuf, kAvioSize, 0, this, readPacket, nullptr, seekStream);
    fmt_ = avformat_alloc_context();
    if (!avio_ || !fmt_) { err = "out of memory"; close(); return false; }
    fmt_->pb = avio_;
    if (live_ || net_.size() < 0) avio_->seekable = 0;  // (also HLS and servers without range requests)
    fmt_->flags |= AVFMT_FLAG_CUSTOM_IO;
    fmt_->max_analyze_duration = 2 * AV_TIME_BASE;
    // A stream that can't seek (HLS, servers without range requests): FFmpeg keeps everything it probes for a rewind
    // (the TS reader asks for its whole probe size, 5 MB, in one piece: out of memory here). 512 KB is plenty.
    if (!live_ && net_.size() < 0) fmt_->probesize = 512 * 1024;
    // A PC helper stream is the helper's own Matroska, every track's size and format in its header: 0.5 s of it is
    // enough for the rest (starts and jumps spent 2.6-4.8 s in "video file read").
    if (live_) fmt_->max_analyze_duration = AV_TIME_BASE / 2;
    const std::string heapBefore = heapInfo();
    const u64 headT0 = osGetTime();
    if (avformat_open_input(&fmt_, "stream", nullptr, nullptr) < 0) {
        fmt_ = nullptr;  // freed by avformat_open_input on failure
        err = "couldn't read the video file (not MP4, MKV, AVI, TS or moflex?)";
        if (!net_.error().empty()) err += ": " + net_.error();
        close();
        return false;
    }
    // MPEG-TS (HLS): FFmpeg would software-decode 7-20 H.264 pictures to guess their order (out of memory at 720p,
    // and the decoder here is the hardware one anyway): the picture size comes from the stream's headers instead.
    // (A PC helper stream too: its header has the picture size, and decoding pictures only to look took time.)
    const u64 infoT0 = osGetTime();
    std::vector<AVDictionary*> infoOpts(fmt_->nb_streams, nullptr);
    if (fmt_->iformat && (!strcmp(fmt_->iformat->name, "mpegts") || live_))
        for (unsigned i = 0; i < fmt_->nb_streams; ++i)
            if (fmt_->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) av_dict_set(&infoOpts[i], "skip_frame", "all", 0);
    room.drop();  // (it opens the decoder itself, to look)
    int fr = avformat_find_stream_info(fmt_, infoOpts.empty() ? nullptr : infoOpts.data());
    if (!live_) room.take();
    applog::log("player: header %llu ms, stream info %llu ms (%s)", (unsigned long long)(infoT0 - headT0),
                (unsigned long long)(osGetTime() - infoT0), fmt_->iformat ? fmt_->iformat->name : "?");
    for (AVDictionary*& d : infoOpts) av_dict_free(&d);
    if (fr < 0) {
        char e[64];
        av_strerror(fr, e, sizeof e);
        applog::log("player: stream info: %s (%s, read %lld, net: %s)", e, fmt_->iformat ? fmt_->iformat->name : "?",
                    (long long)net_.position(), net_.error().c_str());
        applog::log("player: memory before opening: %s; now: %s; %u streams", heapBefore.c_str(), heapInfo().c_str(),
                    fmt_->nb_streams);
        err = "couldn't read the video's stream info";
        close();
        return false;
    }
    {
        bool moflex = fmt_->iformat && !strcmp(fmt_->iformat->name, "moflex");
        tsShift_ = live_ && moflex ? startSeconds : 0;
        eyes_ = moflex && sbs_;  // (live from the helper, or its 3D offline file)
        eyeSlot_ = nullptr;
        padded_ = live_ && moflex;  // (moflex has no aspect field: the PC puts the bars in the picture)
        cx0_ = cy0_ = cx1_ = cy1_ = 0;
        barCheck_ = 0;
        looks_ = 0;
        const int* h = hint_[eyes_ ? 1 : 0];
        barsKnown_ = padded_ && h[2] >= 16 && h[3] >= 16 && h[0] + h[2] <= 400 && h[1] + h[3] <= 240;
        if (barsKnown_) cx0_ = h[0], cx1_ = h[0] + h[2], cy0_ = h[1], cy1_ = h[1] + h[3];
        if (whole_) barsKnown_ = true, cx0_ = cx1_ = cy0_ = cy1_ = 0;  // (shown whole: nothing looked for)
    }
    // HLS: times count from the stream's first piece (live TV's timestamps can be hours in)
    if (net_.isHls() && fmt_->start_time != AV_NOPTS_VALUE) tsShift_ = -fmt_->start_time / (double)AV_TIME_BASE;
    duration_ = live_ ? liveDuration_ : net_.isHls() ? net_.hlsDuration() : fmt_->duration > 0 ? fmt_->duration / (double)AV_TIME_BASE : 0;
    {  // heavier videos get more time to load: the head start grows with the data rate above 1 Mbit/s (at most 2x)
        double bps = (double)fmt_->bit_rate;
        if (bps <= 0 && duration_ > 0 && net_.size() > 0) bps = net_.size() * 8.0 / duration_;
        prerollScale_ = std::max(1.0, std::min(2.0, bps / 1e6));
        applog::log("player: %.1f Mbit/s, head start %.1f s", bps / 1e6, prerollSecs_ * prerollScale_);
    }

    vIndex_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    aIndex_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vIndex_ < 0) { err = "the file has no video track"; close(); return false; }
    if (aIndex_ < 0 && audioUrl_.empty() && net_.isHls()) audioUrl_ = net_.hlsAudioUrl();

    // Audio and text subtitle tracks.
    std::vector<Track> audio;
    std::vector<SubStream> subs;
    for (unsigned i = 0; i < fmt_->nb_streams; ++i) {
        AVStream* st = fmt_->streams[i];
        Track t;
        t.stream = (int)i;
        t.codec = avcodec_get_name(st->codecpar->codec_id);
        AVDictionaryEntry* e = av_dict_get(st->metadata, "language", nullptr, 0);
        if (e && strcmp(e->value, "und") != 0) t.lang = e->value;
        e = av_dict_get(st->metadata, "title", nullptr, 0);
        if (e) t.title = e->value;
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            t.channels = st->codecpar->ch_layout.nb_channels;
            audio.push_back(t);
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && subs.size() < 12) {
            AVCodecID c = st->codecpar->codec_id;
            if (c == AV_CODEC_ID_SUBRIP || c == AV_CODEC_ID_TEXT || c == AV_CODEC_ID_ASS || c == AV_CODEC_ID_SSA ||
                c == AV_CODEC_ID_WEBVTT || c == AV_CODEC_ID_MOV_TEXT) {
                SubStream ss;
                ss.info = t;
                ss.codec = (int)c;
                subs.push_back(std::move(ss));
            }
        }
    }
    // The preferred language wins over the file's default track.
    if (!preferredAudio_.empty()) {
        bool defaultMatches = false;
        for (auto& t : audio)
            if (t.stream == aIndex_ && t.lang == preferredAudio_) defaultMatches = true;
        if (!defaultMatches)
            for (auto& t : audio)
                if (t.lang == preferredAudio_) {
                    aIndex_ = t.stream;
                    break;
                }
    }
    // A shared PC helper stream carries every sound track: this console's own pick.
    if (live_ && preferredAudioIdx_ >= 0 && preferredAudioIdx_ < (int)audio.size() && audio.size() > 1)
        aIndex_ = audio[preferredAudioIdx_].stream;
    for (unsigned i = 0; i < fmt_->nb_streams; ++i) {
        bool keep = (int)i == vIndex_ || (int)i == aIndex_;
        for (auto& ss : subs) keep = keep || ss.info.stream == (int)i;
        fmt_->streams[i]->discard = keep ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
    LightLock_Lock(&lock_);
    audioList_ = audio;
    subStreams_ = std::move(subs);
    LightLock_Unlock(&lock_);

    applog::log("player: video file read in %llu ms", osGetTime() - openT0);
    joinAudioOpen();
    applog::log("player: start step: sound file joined");
    if (aIndex_ >= 0 && fmt2_) {  // (the picture file has sound after all)
        avformat_close_input(&fmt2_);
        if (avio2_) av_freep(&avio2_->buffer), avio_context_free(&avio2_);
        net2_.close();
    }
    if (aIndex_ < 0 && !audioUrl_.empty()) {  // the sound in its own file
        std::string e = audioOpenErr_;
        bool ok = audioStarted ? audioOpenOk_ : openAudioFile(audioUrl_, e);
        if (ok) aIndex_ = audio2Index_;
        if (!ok) {
            if (openCanceled_) { err = "canceled"; close(); return false; }
            applog::log("player: %s", e.c_str());
            if (fmt2_) avformat_close_input(&fmt2_);
            if (avio2_) av_freep(&avio2_->buffer), avio_context_free(&avio2_);
            net2_.close();
            aIndex_ = -1;
        }
    }

    frame_ = av_frame_alloc();
    if (net_.isHls() && !live_ && allowHardware) {
        applog::log("player: HLS without the PC helper: software decoding");
        allowHardware = false;
    }
    applog::log("player: start step: picture setup (hardware %d)", (int)allowHardware);
    room.drop();
    if (!setupVideo(allowHardware, err)) { close(); return false; }
    applog::log("player: start step: sound setup");
    std::string audioNote;
    if (aIndex_ >= 0 && !setupAudio(audioNote)) aIndex_ = -1;
    applog::log("player: start step: decoder thread");
    if (!audioNote.empty()) {
        LightLock_Lock(&lock_);
        info_ += "  (" + audioNote + ")";
        LightLock_Unlock(&lock_);
    }

    if (live_) {
        // Already starts there; the clock follows the stream's timestamps.
    } else if (startSeconds > 1 && duration_ > 0 && startSeconds < duration_ - 5) {
        seekTarget_ = startSeconds;
        seekPending_ = true;
    } else {
        clock_ = 0;
    }

    // Decode thread: New 3DS core 2 if available, else the app core.
    bool n3ds = !applog::oldConsole();
    if (n3ds) thread_ = threadCreate(threadMain, this, 256 * 1024, 0x31, 2, false);
    if (!thread_) thread_ = threadCreate(threadMain, this, 256 * 1024, 0x31, 0, false);
    if (!thread_) { err = "couldn't start the decoder thread"; close(); return false; }
    return true;
}

void Player::close() {
    if (cpuRaised_) threads::endDecoding(), cpuRaised_ = false;
    if (audioOpenThread_) {
        net2_.abort();
        joinAudioOpen();
    }
    if (thread_) {
        quit_ = true;
        net_.abort();
        net2_.abort();
        threadJoin(thread_, U64_MAX);
        threadFree(thread_);
        thread_ = nullptr;
    }
    if (s_audioOk) {
        ndspChnWaveBufClear(kChannel);
        ndspChnReset(kChannel);
    }
    flushQueues();
    mvdStop();
    finishConversion(false);
    if (y2rOn_) y2rExit();
    y2rOn_ = false;
    if (bsf_) av_bsf_free(&bsf_);
    if (vdec_) avcodec_free_context(&vdec_);
    mobidec_close(mobi_);
    mobi_ = nullptr;
    if (adec_) avcodec_free_context(&adec_);
    if (frame_) av_frame_free(&frame_);
    if (convFrame_) av_frame_free(&convFrame_);
    for (int i = 0; i < kPicBufs; ++i) {  // (the decoder and its threads are gone)
        if (picMem_[i]) linearFree(picMem_[i]);
        picMem_[i] = nullptr, picUsed_[i] = false;
    }
    picBytes_ = 0;
    if (fmt_) avformat_close_input(&fmt_);
    if (avio_) {
        av_freep(&avio_->buffer);
        avio_context_free(&avio_);
    }
    net_.close();
    if (fmt2_) avformat_close_input(&fmt2_);
    if (avio2_) {
        av_freep(&avio2_->buffer);
        avio_context_free(&avio2_);
    }
    net2_.close();
    tsShift_ = 0;
    for (Slot& s : slots_) {
        if (s.buf) linearFree(s.buf);
        s = Slot();
    }
    if (texReady_) C3D_TexDelete(&tex_);
    texReady_ = haveFrame_ = false;
    if (nalBuf_) linearFree(nalBuf_);
    if (tileBuf_) linearFree(tileBuf_);
    tileBuf_ = nullptr;
    if (midTiled_) linearFree(midTiled_);
    if (midLinear_) linearFree(midLinear_);
    if (discardBuf_) linearFree(discardBuf_);
    if (halfRows_) linearFree(halfRows_);
    if (halfSmall_) linearFree(halfSmall_);
    midTiled_ = midLinear_ = discardBuf_ = halfRows_ = halfSmall_ = nullptr;
    pendingAudio_ = -1;
    if (y2rIn_) linearFree(y2rIn_);
    if (pcm_) linearFree(pcm_);
    nalBuf_ = y2rIn_ = nullptr;
    pcm_ = nullptr;
    staging_.clear();
    hwPts_.clear();
    hwNeedKey_ = true;
    vIndex_ = aIndex_ = -1;
    LightLock_Lock(&lock_);
    info_.clear();
    audioList_.clear();
    subStreams_.clear();
    LightLock_Unlock(&lock_);
}

std::string Player::info() {
    LightLock_Lock(&lock_);
    std::string i = info_;
    LightLock_Unlock(&lock_);
    return i;
}

std::vector<Player::Track> Player::audioTracks() {
    LightLock_Lock(&lock_);
    std::vector<Track> t = audioList_;
    LightLock_Unlock(&lock_);
    return t;
}

int Player::currentAudio() {
    int want = pendingAudio_;
    if (want >= 0) return want;
    LightLock_Lock(&lock_);
    int cur = -1;
    for (size_t i = 0; i < audioList_.size(); ++i)
        if (audioList_[i].stream == aIndex_) cur = (int)i;
    LightLock_Unlock(&lock_);
    return cur;
}

void Player::selectAudio(int index) {
    if (live_ || !thread_) return;
    LightLock_Lock(&lock_);
    bool ok = index >= 0 && index < (int)audioList_.size();
    LightLock_Unlock(&lock_);
    if (ok) pendingAudio_ = index;
}

std::vector<Player::Track> Player::subtitleTracks() {
    std::vector<Track> out;
    LightLock_Lock(&lock_);
    for (auto& s : subStreams_) out.push_back(s.info);
    LightLock_Unlock(&lock_);
    return out;
}

bool Player::subtitleAt(int index, double t, std::string& out) {
    bool found = false;
    int64_t ms = (int64_t)(t * 1000);
    LightLock_Lock(&lock_);
    if (index >= 0 && index < (int)subStreams_.size()) {
        auto& cues = subStreams_[index].cues;
        // Cues starting up to 10 s before t; the latest one still showing wins.
        auto it = cues.upper_bound(ms);
        int checked = 0;
        while (it != cues.begin() && checked < 8) {
            --it;
            ++checked;
            if (it->second.start <= t && t < it->second.end) {
                out = it->second.text;
                found = true;
                break;
            }
            if (it->first < ms - 10000) break;
        }
    }
    LightLock_Unlock(&lock_);
    return found;
}

// Decode thread: a subtitle packet of a track inside the file.
void Player::storeSubtitle(AVPacket* pkt) {
    AVStream* st = fmt_->streams[pkt->stream_index];
    int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    if (ts == AV_NOPTS_VALUE || pkt->size <= 0) return;
    double tb = av_q2d(st->time_base);
    double start = ts * tb;
    double dur = pkt->duration > 0 ? pkt->duration * tb : 4.0;
    std::string raw((const char*)pkt->data, pkt->size);
    LightLock_Lock(&lock_);
    for (auto& ss : subStreams_) {
        if (ss.info.stream != pkt->stream_index) continue;
        if (ss.codec == AV_CODEC_ID_MOV_TEXT) {
            // 2-byte length, then the text.
            if (raw.size() < 2) break;
            size_t len = ((uint8_t)raw[0] << 8) | (uint8_t)raw[1];
            raw = raw.substr(2, len);
        } else if (ss.codec == AV_CODEC_ID_ASS || ss.codec == AV_CODEC_ID_SSA) {
            // "ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text"
            size_t p = 0;
            for (int k = 0; k < 8 && p != std::string::npos; ++k) {
                p = raw.find(',', p);
                if (p != std::string::npos) ++p;
            }
            if (p != std::string::npos) raw = raw.substr(p);
        }
        std::string text;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size() && (raw[i + 1] == 'N' || raw[i + 1] == 'n')) {
                text += '\n';
                ++i;
            } else if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == 'h') {
                text += ' ';
                ++i;
            } else {
                text += raw[i];
            }
        }
        text = subtitleCleanText(text);
        if (text.empty()) break;
        int64_t key = (int64_t)(start * 1000);
        auto& slot = ss.cues[key];
        // Two cues at the same moment (ASS layers): show both.
        if (!slot.text.empty() && slot.text != text) text = slot.text + "\n" + text;
        slot.start = start;
        slot.end = start + dur;
        slot.text = text;
        break;
    }
    LightLock_Unlock(&lock_);
}

// Decode thread: switch to another audio track (then refill from the current position).
void Player::switchAudio(int index) {
    int stream = -1;
    LightLock_Lock(&lock_);
    if (index >= 0 && index < (int)audioList_.size()) stream = audioList_[index].stream;
    LightLock_Unlock(&lock_);
    if (stream < 0 || stream == aIndex_) return;
    if (aIndex_ >= 0) {
        ndspChnSetPaused(kChannel, true);
        ndspChnWaveBufClear(kChannel);
        for (auto& w : wave_) w.status = NDSP_WBUF_DONE;
        fmt_->streams[aIndex_]->discard = AVDISCARD_ALL;
    }
    if (adec_) avcodec_free_context(&adec_);
    if (pcm_) linearFree(pcm_);
    pcm_ = nullptr;
    staging_.clear();
    aIndex_ = stream;
    fmt_->streams[aIndex_]->discard = AVDISCARD_DEFAULT;
    LightLock_Lock(&lock_);
    info_ = videoInfo_;
    LightLock_Unlock(&lock_);
    std::string note;
    if (!setupAudio(note)) {
        aIndex_ = -1;
        LightLock_Lock(&lock_);
        info_ += "  (" + note + ")";
        LightLock_Unlock(&lock_);
    }
    LightLock_Lock(&lock_);
    seekTarget_ = clock_;
    LightLock_Unlock(&lock_);
    doSeek();
}

std::string Player::error() {
    LightLock_Lock(&lock_);
    std::string e = error_;
    LightLock_Unlock(&lock_);
    return e;
}

// -------------------------------------------------------------------- setup --

extern "C" u32 __ctru_linear_heap;

bool Player::mvdStart() {
    // mvd crashes (and the app with it) on linear memory at the old address: see ReleaseKernelMinor in cia/app.rsf
    if (__ctru_linear_heap < OS_FCRAM_VADDR) {
        applog::log("player: linear memory at %08lx, not for the hardware decoder: decoding in software", (unsigned long)__ctru_linear_heap);
        return false;
    }
    // mvdstdInit waits for ever for a service that isn't running (the .cia didn't load the module)
    bool there = false;
    if (R_FAILED(srvIsServiceRegistered(&there, "mvd:STD")) || !there) {
        applog::log("player: no hardware decoder service (mvd:STD): decoding in software");
        return false;
    }
    if (R_FAILED(mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, MVD_DEFAULT_WORKBUF_SIZE, nullptr)))
        return false;
    mvdOn_ = true;
    return true;
}

void Player::mvdStop() {
    if (mvdOn_) mvdstdExit();
    mvdOn_ = false;
}

bool Player::setupVideo(bool allowHardware, std::string& err) {
    noPictures_ = 0;
    AVStream* st = fmt_->streams[vIndex_];
    AVCodecParameters* par = st->codecpar;
    vTimeBase_ = av_q2d(st->time_base);
    vw_ = par->width;
    vh_ = par->height;
    if (vw_ <= 0 || vh_ <= 0) { err = "unknown video size"; return false; }
    aspect_ = (float)vw_ / vh_;
    AVRational sar = av_guess_sample_aspect_ratio(fmt_, st, nullptr);
    if (sar.num > 0 && sar.den > 0) aspect_ *= (float)av_q2d(sar);

    bool n3ds = !applog::oldConsole();
    hw_ = allowHardware && n3ds && par->codec_id == AV_CODEC_ID_H264 && vw_ <= 2048 && vh_ <= 1024;
    if (hw_) applog::log("player: start step: hardware decoder on");
    if (hw_ && !mvdStart()) hw_ = false;
    if (hw_) applog::log("player: start step: hardware decoder ready");

    if (hw_) {
        const AVBitStreamFilter* f = av_bsf_get_by_name("h264_mp4toannexb");
        if (!f || av_bsf_alloc(f, &bsf_) < 0) { err = "bitstream filter missing"; return false; }
        avcodec_parameters_copy(bsf_->par_in, par);
        bsf_->time_base_in = st->time_base;
        if (av_bsf_init(bsf_) < 0) { err = "bitstream filter failed"; return false; }
        nalBuf_ = (uint8_t*)linearMemAlign(kNalBufSize, 0x40);
        if (!nalBuf_) { err = "out of video memory"; return false; }
        // The decoder writes whole macroblocks (16x16): frames are codedW_ x
        // codedH_, rows packed. The GPU turns them into tiles (halving big
        // videos), then the tile rows are copied into the texture.
        scaleHalf_ = vw_ > 1024 || vh_ > 1024;
        codedW_ = (vw_ + 15) & ~15;
        codedH_ = (vh_ + 15) & ~15;
        int outW = scaleHalf_ ? codedW_ / 2 : codedW_, outH = scaleHalf_ ? codedH_ / 2 : codedH_;
        dispW_ = scaleHalf_ ? vw_ / 2 : vw_;
        dispH_ = scaleHalf_ ? vh_ / 2 : vh_;
        tw_ = pow2(outW);
        th_ = pow2(outH);
        inW_ = codedW_;
        inH_ = codedH_;
        tileBuf_ = (uint8_t*)linearMemAlign((size_t)outW * outH * 2, 0x80);
        discardBuf_ = (uint8_t*)linearMemAlign((size_t)codedW_ * codedH_ * 2, 0x80);
        if (!tileBuf_ || !discardBuf_) { err = "out of video memory"; return false; }
        if (scaleHalf_) {
            // one side at a time (the copy engine takes at most 1024 across)
            midTiled_ = (uint8_t*)linearMemAlign((size_t)codedW_ / 2 * codedH_ * 2, 0x80);
            halfRows_ = (uint8_t*)linearMemAlign((size_t)codedW_ / 2 * codedH_ * 2, 0x80);
            halfSmall_ = (uint8_t*)linearMemAlign((size_t)outW / 2 * outH * 2, 0x80);
            midLinear_ = (uint8_t*)linearMemAlign((size_t)outW * outH * 2, 0x80);
            if (!midTiled_ || !midLinear_ || !halfRows_ || !halfSmall_) { err = "out of video memory"; return false; }
        }
    } else {
        if (vw_ > 1024 || vh_ > 1024) {
            // (said as it is: HLS and YouTube always decode in software, whatever the setting)
            err = n3ds ? "this video is too large for software decoding (" + std::to_string(vw_) + "x" + std::to_string(vh_) + ")"
                       : "this video is too large for an Old 3DS (try 480p or lower)";
            return false;
        }
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        if (!codec) { err = std::string("unsupported video codec: ") + avcodec_get_name(par->codec_id); return false; }
        // H.264: a decoding thread on each core that makes it faster (threads.cpp). New 3DS: one core decoded YouTube's
        // 480p at ~20 pictures a second. Each thread has the decoder's 826 KB again.
        int cores = 1;
        if (par->codec_id == AV_CODEC_ID_H264) {
            cpuRaised_ = true;  // (core 1's share: back at close)
            int most = memwatch::tight() ? 2 : 3;
            unsigned usedKB = 0, leftKB = 0;
            memwatch::figures(usedKB, leftKB);
            if (!n3ds && leftKB >= 8 * 1024) most = 3;  // (an Old 3DS: two of them on core 1, see pickCores)
            cores = threads::prepareDecoding(most);
            lengthBytes_ = par->extradata_size >= 7 && par->extradata[0] == 1 ? (par->extradata[4] & 3) + 1 : 0;
        }
        const AVRational fr = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
        frameSecs_ = fr.num > 0 && fr.den > 0 ? std::max(1 / 60.0, std::min(1 / 10.0, (double)fr.den / fr.num)) : 1 / 30.0;
        if (!n3ds && par->codec_id == AV_CODEC_ID_H264) {
            // as big as FFmpeg makes them (avcodec_align_dimensions2)
            const int bw = (((vw_ + 15) & ~15) + 31) & ~31, bh = ((((vh_ + 15) & ~15) + 31) & ~31) + 2;
            const size_t bytes = (size_t)bw * bh * 3 / 2 + 64;
            const size_t bank = (size_t)kPrerollSlots * vw_ * vh_ * 2;  // (the pictures waiting to be shown come first)
            int n = 0;
            convFrame_ = av_frame_alloc();
            for (; convFrame_ && n < kPicBufs && linearSpaceFree() > kSlotReserve + bank + bytes; ++n)
                if (!(picMem_[n] = (uint8_t*)linearMemAlign(bytes, 0x80))) break;
            if (n) picBytes_ = bytes;
            applog::log("player: %d pictures of %u KB for decoding in place", n, (unsigned)(bytes / 1024));
        }
        auto openDecoder = [&](int threadCount) {
            vdec_ = avcodec_alloc_context3(codec);
            if (!vdec_) return AVERROR(ENOMEM);
            avcodec_parameters_to_context(vdec_, par);
            vdec_->thread_count = threadCount;
            if (picBytes_) vdec_->opaque = this, vdec_->get_buffer2 = givePicture;
            if (threadCount > 1) vdec_->thread_type = FF_THREAD_FRAME;
            if (!n3ds) {
                // Old 3DS (268 MHz, one core for the app): skip the deblocking filter (~20-30% of H.264 decoding) and
                // allow the decoder's fast shortcuts; slightly blockier edges, but it keeps up instead of stuttering
                vdec_->skip_loop_filter = AVDISCARD_ALL;
                vdec_->flags2 |= AV_CODEC_FLAG2_FAST;
            }
            int e = avcodec_open2(vdec_, codec, nullptr);
            if (e < 0) avcodec_free_context(&vdec_);
            return e;
        };
        int opened = openDecoder(cores);
        if (opened < 0) {  // most often memory: what can be given up is, and one decoding thread has to do
            const std::string before = heapInfo();
            const bool spare = memwatch::giveSpare();
            const int pieces = net_.giveRoom();
            opened = openDecoder(1);
            applog::log("player: the video decoder didn't open (%s); gave up %s%d network pieces: %s (%s)", before.c_str(),
                        spare ? "the spare memory and " : "", pieces, opened < 0 ? "still not" : "open, on one core", heapInfo().c_str());
        }
        if (opened < 0) {
            err = opened == AVERROR(ENOMEM) ? "out of memory for the video decoder" : "couldn't open the video decoder";
            return false;
        }
        // MobiClip (what the PC helper sends an Old 3DS): Clownsec's ARM11-optimized decoder instead of FFmpeg's
        // (FFmpeg's ~20 ms an eye on an Old 3DS is only just fast enough for 3D's 48 pictures a second)
        if (par->codec_id == AV_CODEC_ID_MOBICLIP) {
            mobi_ = mobidec_open(vw_, vh_);
            if (!mobi_) applog::log("player: the fast MobiClip decoder couldn't start; FFmpeg's decodes it");
        }
        scaleHalf_ = false;
        dispW_ = ((vw_ + 7) & ~7) * (eyes_ ? 2 : 1);  // paired eyes: both side by side
        if (eyes_) aspect_ *= 2;
        dispH_ = vh_ & ~7;
        // Above 360p (YouTube's 480p): halved while copying, before the colour converter. The converter took ~45 ms
        // for an 864x480 picture (measured only ~20 pictures a second got through, the decoding threads waiting on
        // it); 432x240 is about the top screen's own 400x240 anyway.
        swHalf_ = n3ds && !eyes_ && !padded_ && !mobi_ && vw_ > 640 && vh_ > 360;
        if (swHalf_) {
            dispW_ = ((vw_ / 2) + 7) & ~7;
            dispH_ = (vh_ / 2) & ~7;
            applog::log("player: pictures halved to %dx%d before the colour converter", dispW_, dispH_);
        }
        tw_ = pow2(dispW_);
        th_ = pow2(dispH_);
        inW_ = tw_;
        inH_ = th_;
        y2rIn_ = (uint8_t*)linearMemAlign((size_t)dispW_ * dispH_ * 3 / 2, 0x80);
        if (!y2rIn_) { err = "out of video memory"; return false; }
        if (R_FAILED(y2rInit())) { err = "couldn't start the colour converter"; return false; }
        y2rOn_ = true;
    }

    // (software: the picture alone, without the unused part of the texture's rows. 640x360: 450 KB, was 1 MB)
    size_t slotBytes = hw_ ? (size_t)inW_ * inH_ * 2 : (size_t)dispW_ * dispH_ * 2;
    nSlots_ = hw_ ? 3 : kMaxSlots;
    for (int i = 0; i < nSlots_; ++i) {
        Slot& s = slots_[i];
        s.buf = (uint8_t*)linearMemAlign(slotBytes, 0x80);
        if (!s.buf || (i >= kPrerollSlots && linearSpaceFree() < kSlotReserve)) {
            if (i >= 3) {  // fewer is fine
                if (s.buf) linearFree(s.buf), s.buf = nullptr;
                nSlots_ = i;
                break;
            }
            err = "out of video memory (try a lower resolution)";
            return false;
        }
        memset(s.buf, 0, slotBytes);
        GSPGPU_FlushDataCache(s.buf, slotBytes);
    }
    if (!C3D_TexInit(&tex_, tw_, th_, GPU_RGB565)) { err = "couldn't create the video texture"; return false; }
    C3D_TexSetFilter(&tex_, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&tex_, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    memset(tex_.data, 0, tex_.size);
    GSPGPU_FlushDataCache(tex_.data, tex_.size);
    texReady_ = true;

    char buf[96];
    snprintf(buf, sizeof buf, "%s %dx%d %s", avcodec_get_name(par->codec_id), vw_, vh_, hw_ ? "(hardware)" : "(software)");
    applog::log("player: %d picture slots of %u KB, %u KB linear memory left", nSlots_, (unsigned)(slotBytes / 1024),
                (unsigned)(linearSpaceFree() / 1024));
    LightLock_Lock(&lock_);
    videoInfo_ = info_ = buf;
    LightLock_Unlock(&lock_);
    return true;
}

bool Player::setupAudio(std::string& note) {
    if (!s_audioOk) { note = "no sound: dspfirm.cdc missing"; return false; }
    AVStream* st = afmt()->streams[aIndex_];
    aTimeBase_ = av_q2d(st->time_base);
    const AVCodec* codec = nullptr;
    // MP3: FFmpeg's fixed-point decoder ("mp3"), not the floating-point one it would pick first: the 3DS's ARM11 does
    // integer maths far faster (it's what the helper sends an Old 3DS)
    if (st->codecpar->codec_id == AV_CODEC_ID_MP3) codec = avcodec_find_decoder_by_name("mp3");
    if (!codec) codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) { note = std::string("no sound: unsupported audio ") + avcodec_get_name(st->codecpar->codec_id); return false; }
    adec_ = avcodec_alloc_context3(codec);
    if (!adec_) { note = "no sound: out of memory"; return false; }
    avcodec_parameters_to_context(adec_, st->codecpar);
    if (avcodec_open2(adec_, codec, nullptr) < 0) { note = "no sound: audio decoder failed"; avcodec_free_context(&adec_); return false; }
    sampleRate_ = adec_->sample_rate > 0 ? adec_->sample_rate : 48000;

    pcm_ = (int16_t*)linearAlloc(kWaveBufs * kWaveSamples * 4);
    if (!pcm_) { note = "no sound: out of memory"; avcodec_free_context(&adec_); return false; }
    memset(wave_, 0, sizeof wave_);
    for (int i = 0; i < kWaveBufs; ++i) {
        wave_[i].data_vaddr = pcm_ + i * kWaveSamples * 2;
        wave_[i].status = NDSP_WBUF_DONE;
    }
    nextWave_ = 0;
    ndspChnReset(kChannel);
    ndspChnSetInterp(kChannel, NDSP_INTERP_LINEAR);
    rate_ = 1.0;
    ndspChnSetRate(kChannel, (float)sampleRate_);
    stretch_.reset(sampleRate_);
    for (double& r : waveRate_) r = 1.0;
    ndspChnSetFormat(kChannel, NDSP_FORMAT_STEREO_PCM16);
    setVolume(volume_);
    ndspChnSetPaused(kChannel, true);

    char buf[64];
    snprintf(buf, sizeof buf, " + %s %d Hz", avcodec_get_name(st->codecpar->codec_id), sampleRate_);
    LightLock_Lock(&lock_);
    info_ += buf;
    LightLock_Unlock(&lock_);
    return true;
}

void Player::setRate(double r) {
    r = std::max(0.8, std::min(1.25, r));
    if (fabs(r - rate_) < 0.004) return;
    if (aIndex_ < 0 && !paused_ && !preroll_) {  // (the picture's own clock: from here at the new speed)
        wallBase_ = clock_;
        wallStart_ = osGetTime();
    }
    rate_ = r;
    // (The sound keeps its pitch: the DSP plays at the normal rate and the playback thread time-stretches the
    // samples (Stretch); what's already queued, up to ~1 s, plays out at the old speed.)
}

void Player::setVolume(float v) {
    volume_ = std::max(0.0f, std::min(4.0f, v));
    if (!s_audioOk) return;
    float mix[12] = {0};
    mix[0] = mix[1] = std::min(1.0f, volume_);  // the DSP doesn't amplify: above 100% is done on the samples
    ndspChnSetMix(kChannel, mix);
}

// ------------------------------------------------------------- main thread --

double Player::audioClock() {
    // Position = pts of the buffer being played + how far into it the DSP is.
    for (int i = 0; i < kWaveBufs; ++i)
        if (wave_[i].status == NDSP_WBUF_PLAYING)
            return wavePts_[i] + ndspChnGetSamplePos(kChannel) * waveRate_[i] / (double)sampleRate_;
    return -1;
}

double Player::position() { return clock_; }

void Player::tickClock() {
    if (preroll_ || paused_) return;
    if (aIndex_ >= 0) {
        double c = audioClock();
        if (c >= 0) clock_ = c;
    } else {
        clock_ = wallBase_ + (nowMs() - (double)wallStart_) / 1000.0 * rate_;
    }
}

bool Player::pictureDue() {
    if (!thread_) return false;
    tickClock();
    if (preroll_ || paused_) return false;  // (nothing moves)
    bool due = false;
    LightLock_Lock(&lock_);
    // (by the next refresh: the drawing begins with waiting for one, and update() then takes what's due within 0.02 s)
    for (Slot& s : activeSlots()) due = due || (s.ready && s.pts <= clock_ + 0.036 && s.pts != shownPts_);
    LightLock_Unlock(&lock_);
    return due;
}

void Player::update() {
    if (!thread_) return;
    // The last frame was drawn (frameBegin waited for the GPU): the picture copied then can be reused.
    LightLock_Lock(&lock_);
    heldSlot_ = nullptr;
    LightLock_Unlock(&lock_);

    tickClock();

    // Playing: show the newest frame that is due and drop older ones.
    // Buffering: show the earliest frame once, keeping it queued.
    LightLock_Lock(&lock_);
    Slot* show = nullptr;
    bool consume = !preroll_;
    double clock = clock_;
    for (Slot& s : activeSlots()) {
        if (!s.ready) continue;
        if (consume) {
            if (s.pts <= clock + 0.02 && (!show || s.pts > show->pts)) show = &s;
        } else if (!show || s.pts < show->pts) {
            show = &s;
        }
    }
    if (show && consume && clock - show->pts > 0.030) ++shownLate_;  // (a refresh is 0.017 s)
    if (consume && !paused_) {
        int ready = 0;
        for (Slot& s : activeSlots())
            if (s.ready) ++ready;
        if (ready < minReady_) minReady_ = ready;
        if (show && show->pts != shownPts_) {
            u64 now = osGetTime();
            if (lastNewPicAt_ && now - lastNewPicAt_ > 80) {
                ++gaps_;
                maxGapMs_ = std::max(maxGapMs_, (int)(now - lastNewPicAt_));
            }
            lastNewPicAt_ = now;
            lastShownMs_ = (u32)now;
            ++shownNew_;
            worstLate_ = std::max(worstLate_, clock - show->pts);
        }
    } else {
        lastNewPicAt_ = 0;  // paused or buffering: the wait isn't a stutter
    }
    if (show && consume) {
        for (Slot& s : activeSlots())
            if (s.ready && s.pts < show->pts) s.ready = false, ++lateFrames_;  // late frames
    }
    if (startedAt_ && osGetTime() - startedAt_ > 6000) {  // how smooth the start was
        applog::log("player: %d late frames in the 6 s after starting", (int)lateFrames_);
        startedAt_ = 0;
    }
    if (show && !consume && show->pts == shownPts_) show = nullptr;  // already on screen
    LightLock_Unlock(&lock_);

    bool olderAgain = false;  // the hardware decoder gave out a picture it had given before: not shown again
    if (show && hw_ && consume && show->pts != shownPts_) {
        // Picture order check (a viewer saw the picture keep jumping back to an older one while the timing counters
        // showed nothing): a fingerprint of each new picture; one equal to a picture 2-8 back, with different ones
        // between, is a jump back.
        const size_t bytes = (size_t)codedW_ * codedH_ * 2;
        GSPGPU_InvalidateDataCache(show->buf, bytes);
        u32 h = 2166136261u;
        const u16* px = (const u16*)show->buf;
        const size_t n = bytes / 2;
        for (size_t i = 0; i < 256; ++i) h = (h ^ px[(i * 2654435761u) % n]) * 16777619u;
        int back = 0;
        for (int k = 1; k < 8; ++k)
            if (picHash_[(picHashAt_ - 1 - k) & 7] == h && picHash_[(picHashAt_ - 1) & 7] != h) back = k + 1;
        if (back) {
            olderAgain = true;
            ++backJumps_;
            if (backJumps_ <= 10)
                applog::log("player: picture at %.3f s looks like the one %d pictures back (jump back #%u, not shown)", show->pts,
                            back, backJumps_);
        } else {
            picHash_[picHashAt_++ & 7] = h;
            if (!barsKnown_ && barCheck_++ % 12 == 0) findBarsHw(px);  // (its cache just invalidated)
        }
    }
    if (show && olderAgain) {
        LightLock_Lock(&lock_);
        show->ready = false;  // (handed back: the converter's next picture goes there)
        LightLock_Unlock(&lock_);
        show = nullptr;
    }
    if (show) {
        u64 ct[12];
        int nct = 0;
        ct[nct++] = svcGetSystemTick();
        if (hw_) {
            int outW = scaleHalf_ ? codedW_ / 2 : codedW_, outH = scaleHalf_ ? codedH_ / 2 : codedH_;
            // Top row first (texture row 0 = the top). Flip: vertical writes it
            // bottom first, the picture then starts after the macroblock padding.
            bool flipV = flipV_;
            texFirstRow_ = flipV ? outH - dispH_ : 0;
            const u32 fmt565 = GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) |
                               GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565);
            u32 toTiles = GX_TRANSFER_FLIP_VERT(flipV ? 1 : 0) | GX_TRANSFER_OUT_TILED(1) | fmt565 | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
            if (scaleHalf_) {
                // A 1280-wide frame in one display transfer never finished (720p froze the screen, then took ~10 s a
                // picture): the copy engine takes at most 1024 across. So each half (640) on its own: picked out of
                // the rows by a texture copy (which can skip), rows -> tiles, tiles -> rows halved (as every UI frame
                // reaches the screen), put beside the other half; then the whole 640 x 360 rows -> tiles.
                const u32 hw = (u32)codedW_ / 2, sw = (u32)outW / 2;  // pixels across: a half, a halved half
                for (int side = 0; side < 2; ++side) {
                    C3D_SyncTextureCopy((u32*)(show->buf + side * hw * 2), GX_BUFFER_DIM(hw * 2 / 16, hw * 2 / 16), (u32*)halfRows_,
                                        GX_BUFFER_DIM(hw * 2 / 16, 0), hw * 2 * codedH_, GX_TRANSFER_RAW_COPY(1));
                    C3D_SyncDisplayTransfer((u32*)halfRows_, GX_BUFFER_DIM(hw, codedH_), (u32*)midTiled_, GX_BUFFER_DIM(hw, codedH_),
                                            GX_TRANSFER_OUT_TILED(1) | fmt565 | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
                    C3D_SyncDisplayTransfer((u32*)midTiled_, GX_BUFFER_DIM(hw, codedH_), (u32*)halfSmall_, GX_BUFFER_DIM(sw, outH),
                                            GX_TRANSFER_OUT_TILED(0) | fmt565 | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_XY));
                    C3D_SyncTextureCopy((u32*)halfSmall_, GX_BUFFER_DIM(sw * 2 / 16, 0), (u32*)(midLinear_ + side * sw * 2),
                                        GX_BUFFER_DIM(sw * 2 / 16, sw * 2 / 16), sw * 2 * outH, GX_TRANSFER_RAW_COPY(1));
                    ct[nct++] = svcGetSystemTick();
                }
                C3D_SyncDisplayTransfer((u32*)midLinear_, GX_BUFFER_DIM(outW, outH), (u32*)tileBuf_, GX_BUFFER_DIM(outW, outH), toTiles);
            } else {
                C3D_SyncDisplayTransfer((u32*)show->buf, GX_BUFFER_DIM(codedW_, codedH_), (u32*)tileBuf_, GX_BUFFER_DIM(outW, outH), toTiles);
            }
            // Rows of 8x8 tiles into the wider texture (units of 16 bytes).
            u32 line = (u32)outW * 8 * 2, gap = (u32)(tw_ - outW) * 8 * 2;
            u32 rows = (u32)(outH + 7) / 8;
            ct[nct++] = svcGetSystemTick();
            C3D_SyncTextureCopy((u32*)tileBuf_, GX_BUFFER_DIM(line / 16, 0), (u32*)tex_.data, GX_BUFFER_DIM(line / 16, gap / 16),
                                line * rows, GX_TRANSFER_RAW_COPY(1));
            ct[nct++] = svcGetSystemTick();
            const u64 ms = SYSCLOCK_ARM11 / 1000;
            if ((ct[nct - 1] - ct[0]) / ms > 200 && slowCopies_ < 20) {
                ++slowCopies_;
                char b[160];
                int k = 0;
                for (int i = 1; i < nct && k < (int)sizeof b - 8; ++i) k += snprintf(b + k, sizeof b - k, " %d", (int)((ct[i] - ct[i - 1]) / ms));
                applog::log("player: slow picture copy, ms per step:%s", b);
            }
        } else {
            // Already tiled by the colour converter: the rows in use go across by the GPU's copy engine (a CPU
            // memcpy of ~490 KB a picture for 3D took an Old 3DS ~100 ms of every second). Both are linear memory;
            // the converter wrote the slot by DMA, so no CPU cache holds it.
            // (rows of 8x8 tiles into the wider texture, units of 16 bytes, as above)
            texFirstRow_ = 0;
            const u32 line = (u32)dispW_ * 8 * 2, gap = (u32)(tw_ - dispW_) * 8 * 2;
            C3D_SyncTextureCopy((u32*)show->buf, GX_BUFFER_DIM(line / 16, 0), (u32*)tex_.data, GX_BUFFER_DIM(line / 16, gap / 16),
                                line * (u32)(dispH_ / 8), GX_TRANSFER_RAW_COPY(1));
        }
        haveFrame_ = true;
        ++texFrames_;
        shownPts_ = show->pts;
        if (consume) {
            // Inside a frame C3D_SyncTextureCopy / C3D_SyncDisplayTransfer only queue the copy (citro3d,
            // disassembled): it ran when the frame was drawn, after the slot was handed back here; the converter was
            // already writing the next picture into it, top rows first. Held until the next update.
            LightLock_Lock(&lock_);
            show->ready = false;
            heldSlot_ = show;
            LightLock_Unlock(&lock_);
        }
    }
}

void Player::draw(float x, float y, float w, float h, PictureMode mode, PictureFlip flip, int rotate) {
    rotate &= 3;
    const bool sideways = rotate & 1;  // a quarter turn: the picture's width runs down the screen
    if (!texReady_ || !haveFrame_) return;
    // A vertical flip is done when the next frames are written (rows bottom first
    // instead of top first); horizontal by swapping the texture's edges.
    flipV_ = flip == PictureFlip::Vertical || flip == PictureFlip::Both;
    // side by side: one eye is the left / right half of the frame
    int pw = sbs_ ? dispW_ / 2 : dispW_, col = sbs_ && eye_ ? pw : 0;
    int ph = dispH_, row = texFirstRow_;
    float aspect_ = sbs_ ? this->aspect_ / 2 : this->aspect_;
    // Black bars inside the picture (Old 3DS streams: the PC puts them there): the picture is the area inside them,
    // so Fit / Fill / Stretch / Original work as for any video (and ambient light gets the space beside it).
    int c0, c1, r0, r1;
    if (content(c0, c1, r0, r1)) {
        aspect_ *= ((float)(c1 - c0) / pw) / ((float)(r1 - r0) / ph);
        col += c0, pw = c1 - c0;
        row += r0, ph = r1 - r0;
    }
    const int linesAcross = ph;          // (Original: one video line per screen pixel)
    if (sideways) aspect_ = 1 / aspect_;  // as it stands on the screen
    float dw, dh;
    switch (mode) {
        case PictureMode::Stretch:
            dw = w;
            dh = h;
            break;
        case PictureMode::Fill:  // covers the screen, edges cut off
            dw = w;
            dh = w / aspect_;
            if (dh < h) { dh = h; dw = h * aspect_; }
            break;
        case PictureMode::Original:  // one video line per screen line
            if (sideways) {
                dw = (float)linesAcross;
                dh = dw / aspect_;
            } else {
                dh = (float)linesAcross;
                dw = dh * aspect_;
            }
            break;
        default:  // Fit: whole picture, black bars
            dw = w;
            dh = w / aspect_;
            if (dh > h) { dh = h; dw = h * aspect_; }
            break;
    }
    lastX_ = x + (w - dw) / 2;
    lastY_ = y + (h - dh) / 2;
    lastW_ = dw;
    lastH_ = dh;
    drawTexture(&tex_, pw, ph, row, x + (w - dw) / 2, y + (h - dh) / 2, dw, dh,
                flip == PictureFlip::Horizontal || flip == PictureFlip::Both, 0.1f, col, rotate);  // under the overlays (higher depth draws on top)
}

static inline int tiledIndex(int x, int y, int texW) {  // 8x8 tiles, top row first
    int tile = (y >> 3) * (texW >> 3) + (x >> 3);
    int m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    return tile * 64 + m;
}

bool Player::edgeColors(int side, int n, u32* out) {
    if (!texReady_ || !haveFrame_ || dispW_ < 16 || dispH_ < 16 || n <= 0) return false;
    // side by side: only this eye's half of the frame
    const int fw = sbs_ ? dispW_ / 2 : dispW_, x0 = sbs_ && eye_ ? fw : 0;
    const uint16_t* px = (const uint16_t*)tex_.data;
    if (texSeen_ != texFrames_) {  // the GPU wrote this picture: drop stale cached copies (once a picture)
        GSPGPU_InvalidateDataCache(tex_.data, (u32)tw_ * std::min(th_, (dispH_ + texFirstRow_ + 7) & ~7) * 2);  // (the rows in use)
        texSeen_ = texFrames_;
    }
    // the picture inside any black bars (texture rows: screen order)
    int c0 = 0, c1 = fw, r0 = 0, r1 = dispH_;
    content(c0, c1, r0, r1);
    const int cw = c1 - c0, ch = r1 - r0;
    const int depth = std::max(2, (side < 2 ? cw : ch) / 24);  // how far in from the edge
    for (int i = 0; i < n; ++i) {
        int r = 0, g = 0, b = 0, cnt = 0;
        int along = side < 2 ? ch : cw;
        int a0 = along * i / n, a1 = along * (i + 1) / n;
        for (int a = a0; a < a1; a += 2)
            for (int d = 0; d < depth; d += 2) {
                int x, y;
                if (side == 0) x = d, y = a;
                else if (side == 1) x = cw - 1 - d, y = a;
                else if (side == 2) x = a, y = d;
                else x = a, y = ch - 1 - d;
                x += x0 + c0;
                y += r0;
                uint16_t c = px[tiledIndex(x, texFirstRow_ + y, tw_)];
                r += (c >> 11) << 3;
                g += ((c >> 5) & 63) << 2;
                b += (c & 31) << 3;
                ++cnt;
            }
        out[i] = cnt ? ((u32)(r / cnt) << 16) | ((u32)(g / cnt) << 8) | (u32)(b / cnt) : 0;
    }
    return true;
}

void Player::setPictureHint(const int* pic2d, const int* pic3d) {
    for (int i = 0; i < 4; ++i) {
        hint_[0][i] = pic2d ? pic2d[i] : 0;
        hint_[1][i] = pic3d ? pic3d[i] : 0;
    }
}

// Black bars inside the picture: the rows/columns with anything brighter than black. Old 3DS streams from the PC
// (padded_: the PC puts them there), and bars baked into any video. What is found only ever grows (a dark scene
// can't shrink it); nothing is used until the area is at least a third of each side. Not padded_ (the bars came with
// the video): used once 5 looks (~2 s) agree, and only bars that are the same on both sides (letterboxing is
// centred; a dark edge on one side is picture: dark edges of a YouTube video were cut as "bars" by the PC's own bar
// search). bright(x, y): is this pixel of the left eye brighter than black.
template <class F>
void Player::scanBars(int w, int h, F bright) {
    if (w < 16 || h < 16) return;
    int r0 = h, r1 = 0, c0 = w, c1 = 0;
    for (int y = 0; y < h; y += 2)
        for (int x = 0; x < w; x += 4)
            if (bright(x, y)) {
                r0 = std::min(r0, y), r1 = std::max(r1, y + 2);
                c0 = std::min(c0, x), c1 = std::max(c1, x + 4);
            }
    if (r1 - r0 < h / 3 || c1 - c0 < w / 3) return;  // mostly dark: says nothing
    r1 = std::min(r1, h), c1 = std::min(c1, w);
    if (padded_) {
        c0 &= ~7, r0 &= ~7, c1 = std::min(w, (c1 + 7) & ~7), r1 = std::min(h, (r1 + 7) & ~7);  // the bars are 8-aligned
    } else {
        // what was seen so far (the edges of all the looks), kept apart until it is trusted
        if (looks_++ > 0) c0 = std::min(c0, bx0_), c1 = std::max(c1, bx1_), r0 = std::min(r0, by0_), r1 = std::max(r1, by1_);
        bx0_ = c0, bx1_ = c1, by0_ = r0, by1_ = r1;
        if (looks_ < 5) return;
        auto even = [](int& a0, int& a1, int len) {  // the same bar on both sides, else none on this axis
            int lo = a0, hi = len - a1, tol = std::max(4, len / 40);
            if ((lo < 2 && hi < 2) || std::abs(lo - hi) > tol) { a0 = 0, a1 = len; return; }
            int b = std::min(lo, hi);  // (the thinner: never cut picture)
            a0 = b, a1 = len - b;
        };
        even(c0, c1, w);
        even(r0, r1, h);
        if (c0 == 0 && r0 == 0) return;  // no bars
    }
    LightLock_Lock(&lock_);
    if (cx1_ > 0) c0 = std::min(c0, cx0_), c1 = std::max(c1, cx1_), r0 = std::min(r0, cy0_), r1 = std::max(r1, cy1_);
    const bool first = cx1_ == 0;
    cx0_ = c0, cx1_ = c1, cy0_ = r0, cy1_ = r1;
    LightLock_Unlock(&lock_);
    if (!padded_ && first) applog::log("player: black bars in the video: picture %d-%d x %d-%d of %dx%d", c0, c1, r0, r1, w, h);
}

void Player::findBars(const AVFrame* f) {
    // (swHalf_: the frame is full size, dispW_ / dispH_ half of it)
    const int k = swHalf_ ? 2 : 1;
    const int w = std::min((eyes_ || sbs_) ? dispW_ / 2 : dispW_, f->width / k), h = std::min(dispH_, f->height / k);
    const uint8_t* Y = f->data[0];
    const int ls = f->linesize[0];
    if (!Y) return;
    const int kBlack = 28;  // limited-range black is 16
    scanBars(w, h, [&](int x, int y) { return Y[(size_t)(y * k) * ls + x * k] > kBlack; });
}

// The hardware decoder's picture (RGB565 rows, codedW_ across; scaleHalf_: full size, shown at half)
void Player::findBarsHw(const u16* px) {
    const int w = sbs_ ? dispW_ / 2 : dispW_, h = dispH_, k = scaleHalf_ ? 2 : 1;
    scanBars(w, h, [&](int x, int y) {
        const u16 p = px[(size_t)(y * k) * codedW_ + x * k];
        const int r = (p >> 11) << 3, g = ((p >> 5) & 63) << 2, b = (p & 31) << 3;
        return std::max(r, std::max(g, b)) > 16;  // (in the bars: up to 8, compression noise)
    });
}

// The picture inside the black bars, in this eye's pixels, rows in texture (screen) order. false: no bars known.
bool Player::content(int& c0, int& c1, int& r0, int& r1) {
    LightLock_Lock(&lock_);
    bool ok = cx1_ > 0;
    if (ok) {
        c0 = cx0_, c1 = cx1_;
        r0 = flipV_ ? dispH_ - cy1_ : cy0_;
        r1 = flipV_ ? dispH_ - cy0_ : cy1_;
    }
    LightLock_Unlock(&lock_);
    return ok;
}

void Player::drawTexture(C3D_Tex* tex, int pw, int ph, int firstRow, float x, float y, float w, float h, bool flipH, float depth,
                         int firstCol, int rotate) {
    // Texture memory row 0 is the texture's top, v = 1.0. citro2d shows
    // subtexture.top at the top of the quad, and top must stay above bottom:
    // top < bottom means a sprite turned 90 degrees (Tex3DS_SubTextureRotated).
    Tex3DS_SubTexture sub;
    sub.width = (u16)pw;
    sub.height = (u16)ph;
    sub.left = (float)firstCol / tex->width;
    sub.right = (float)(firstCol + pw) / tex->width;
    sub.top = 1.0f - (float)firstRow / tex->height;
    sub.bottom = 1.0f - (float)(firstRow + ph) / tex->height;
    if (flipH) std::swap(sub.left, sub.right);
    C2D_Image img = {tex, &sub};
    if (rotate & 3) {  // turned about the middle of where it goes on screen (w x h: its size as it stands there)
        const bool sideways = rotate & 1;
        const float iw = sideways ? h : w, ih = sideways ? w : h;  // its size before turning
        C2D_DrawImageAtRotated(img, x + w / 2, y + h / 2, depth, (rotate & 3) * (float)M_PI_2, nullptr, iw / pw, ih / ph);
        return;
    }
    C2D_DrawImageAt(img, x, y, depth, nullptr, w / pw, h / ph);
}

void Player::togglePause() {
    LightLock_Lock(&lock_);
    paused_ = !paused_;
    if (!paused_) {
        wallBase_ = clock_;
        wallStart_ = osGetTime();
    }
    if (aIndex_ >= 0 && !preroll_) ndspChnSetPaused(kChannel, paused_);
    LightLock_Unlock(&lock_);
}

// The HOME Menu / sleep. The app gives the GPU away on suspend; the playback thread kept feeding the hardware
// decoder, Y2R and the DSP. Now it parks at the top of its loop (or where it waits for a free picture slot) until
// release().
bool Player::holdAndWait(int ms) {
    if (!thread_) return true;
    LightLock_Lock(&lock_);
    hold_ = true;
    if (s_audioOk && aIndex_ >= 0) ndspChnSetPaused(kChannel, true);
    LightLock_Unlock(&lock_);
    const u64 until = osGetTime() + ms;
    while (!held_ && !quit_ && osGetTime() < until) svcSleepThread(2000000LL);
    return held_ || quit_;
}

void Player::release() {
    if (!hold_) return;
    LightLock_Lock(&lock_);
    hold_ = false;
    if (!paused_ && !preroll_) {
        wallBase_ = clock_;
        wallStart_ = osGetTime();
        if (s_audioOk && aIndex_ >= 0) ndspChnSetPaused(kChannel, false);
    }
    LightLock_Unlock(&lock_);
}

void Player::seek(double seconds) {
    if (duration_ > 0) seconds = std::min(seconds, duration_ - 1);
    seconds = std::max(0.0, seconds);
    LightLock_Lock(&lock_);
    if (live_) {
        liveSeekTarget_ = seconds;
        liveSeekPending_ = true;
        LightLock_Unlock(&lock_);
        return;
    }
    if (net_.isHls() && net_.hlsDuration() <= 0) {  // live HLS: nothing to jump to
        LightLock_Unlock(&lock_);
        return;
    }
    seekTarget_ = seconds;
    seekPending_ = true;
    clock_ = seconds;
    ended_ = false;
    LightLock_Unlock(&lock_);
}

// ------------------------------------------------------------ decode thread --

void Player::threadMain(void* arg) { static_cast<Player*>(arg)->run(); }

void Player::flushQueues() {
    for (AVPacket* p : vq_) av_packet_free(&p);
    for (AVPacket* p : aq_) av_packet_free(&p);
    vq_.clear();
    aq_.clear();
    queuedBytes_ = 0;
}

int Player::queuedWaveBufs() {
    int n = 0;
    for (auto& w : wave_)
        if (w.status == NDSP_WBUF_QUEUED || w.status == NDSP_WBUF_PLAYING) ++n;
    return n;
}

int Player::freeWaveBufs() { return kWaveBufs - queuedWaveBufs(); }

// The sound stopped coming while the pictures go on. Playback then waited for sound forever. 10 s of pictures read
// with no sound packet: the stream is reopened at the spot playing (a helper stream: the helper starts again from
// there, sound included); twice at most for one stretch, then an error instead of loading for ever.
void Player::watchSound() {
    static const double kGap = 10;
    if (aIndex_ < 0 || vIndex_ < 0 || demuxEof_ || !aq_.empty() || seekPending_ || liveSeekPending_ || lastVPkt_ < -1e8) return;
    const double ref = lastAPkt_ > -1e8 ? lastAPkt_ : firstVPkt_;
    if (lastAPkt_ > -1e8 && soundFixes_ && lastAPkt_ > soundFixAt_ + 60) soundFixes_ = 0;  // (it came back and kept going)
    if (lastVPkt_ - ref < kGap) return;
    const double at = position();
    if (soundFixes_ >= 2) {
        applog::log("player: no sound in the stream from %.1f s (%.0f s of pictures read without any), reopened twice: giving up",
                    ref, lastVPkt_ - ref);
        LightLock_Lock(&lock_);
        if (error_.empty()) error_ = "The stream's sound stopped at " + std::to_string((int)ref) + " s (tried reopening it twice)";
        ended_ = true;
        LightLock_Unlock(&lock_);
        lastVPkt_ = -1e9;  // (once)
        return;
    }
    ++soundFixes_;
    soundFixAt_ = at;
    applog::log("player: the stream's sound stopped at %.1f s (%.0f s of pictures read without it, %d queued): reopening at %.1f s (try %d)",
                ref, lastVPkt_ - ref, (int)vq_.size(), at, soundFixes_);
    lastVPkt_ = lastAPkt_ = firstVPkt_ = -1e9;
    seek(at);
}

void Player::doSeek() {
    finishConversion(false);
    LightLock_Lock(&lock_);
    double target = seekTarget_;
    seekPending_ = false;
    preroll_ = true;
    rebuffering_ = false;
    for (Slot& s : activeSlots()) s.ready = false;
    eyeSlot_ = nullptr;
    LightLock_Unlock(&lock_);

    if (aIndex_ >= 0) {
        ndspChnSetPaused(kChannel, true);
        ndspChnWaveBufClear(kChannel);
        for (auto& w : wave_) w.status = NDSP_WBUF_DONE;
        staging_.clear();
        stagingPts_ = -1;
        stretch_.reset(sampleRate_);
    }
    flushQueues();
    if (net_.isHls()) {  // HLS: continue from the piece holding the target
        net_.hlsSeek(target);
        resetIo(fmt_, avio_, net_);
    } else {
        av_seek_frame(fmt_, -1, (int64_t)(target * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
    }
    if (fmt2_) {
        if (net2_.isHls()) {
            net2_.hlsSeek(target);
            resetIo(fmt2_, avio2_, net2_);
        } else {
            av_seek_frame(fmt2_, -1, (int64_t)((target - tsShift_) * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
        }
    }
    eof1_ = eof2_ = false;
    lastVRead_ = lastARead_ = -1e9;
    lastVPkt_ = lastAPkt_ = firstVPkt_ = -1e9;
    if (vdec_) avcodec_flush_buffers(vdec_);
    mobidec_flush(mobi_);
    if (adec_) avcodec_flush_buffers(adec_);
    if (bsf_) av_bsf_flush(bsf_);
    if (hw_) {
        mvdStop();
        if (!mvdStart()) {
            LightLock_Lock(&lock_);
            error_ = "hardware video decoder failed to restart";
            LightLock_Unlock(&lock_);
        }
        hwPts_.clear();
        hwNeedKey_ = true;
    }
    dropUntil_ = target - 0.05;
    demuxEof_ = drained_ = false;
    ended_ = false;
}

// Reads one packet into the audio or video queue. false at end of file.
// Seconds of video packets read ahead (waiting to be decoded).
double Player::queuedSeconds() const {
    if (vIndex_ < 0 || vq_.size() < 2) return 0;
    auto ts = [](const AVPacket* p) { return p->pts != AV_NOPTS_VALUE ? p->pts : p->dts; };
    int64_t a = ts(vq_.front()), b = ts(vq_.back());
    if (a == AV_NOPTS_VALUE || b == AV_NOPTS_VALUE) return 0;
    return (b - a) * av_q2d(fmt_->streams[vIndex_]->time_base) / (eyes_ ? 2 : 1);
}

bool Player::demuxOne() {
    AVPacket* pkt = av_packet_alloc();
    // Sound in its own file: read from whichever file is behind, so both stay about level.
    bool second = fmt2_ && !eof2_ && (eof1_ || lastARead_ < lastVRead_);
    int r = av_read_frame(second ? fmt2_ : fmt_, pkt);
    if (r < 0) {
        av_packet_free(&pkt);
        NetStream& n = second ? net2_ : net_;
        if (r != AVERROR_EOF && !quit_ && !n.error().empty()) {
            LightLock_Lock(&lock_);
            error_ = "network: " + n.error();
            LightLock_Unlock(&lock_);
        }
        if (!fmt2_) return false;
        (second ? eof2_ : eof1_) = true;
        return !(eof1_ && eof2_);
    }
    if (second) {
        if (pkt->stream_index == aIndex_) {
            int64_t t = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            if (t != AV_NOPTS_VALUE) lastARead_ = lastAPkt_ = aSecs(t);
            queuedBytes_ += pkt->size;
            aq_.push_back(pkt);
        } else {
            av_packet_free(&pkt);
        }
        return true;
    }
    if (fmt2_ && pkt->stream_index == vIndex_) {
        int64_t t = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
        if (t != AV_NOPTS_VALUE) lastVRead_ = vSecs(t);
    }
    if (pkt->stream_index == vIndex_) {
        int64_t t = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
        if (t != AV_NOPTS_VALUE) {
            lastVPkt_ = vSecs(t);
            if (firstVPkt_ < -1e8) firstVPkt_ = lastVPkt_;
        }
        queuedBytes_ += pkt->size;
        vq_.push_back(pkt);
    } else if (pkt->stream_index == aIndex_ && !fmt2_) {
        int64_t t = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (t != AV_NOPTS_VALUE) lastAPkt_ = aSecs(t);
        queuedBytes_ += pkt->size;
        aq_.push_back(pkt);
    } else if (fmt_->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
        storeSubtitle(pkt);
        av_packet_free(&pkt);
    } else {
        av_packet_free(&pkt);
    }
    return true;
}

Player::Slot* Player::waitFreeSlot() {
    for (;;) {
        LightLock_Lock(&lock_);
        if (!hold_)
            for (Slot& s : activeSlots())
                if (!s.ready && &s != eyeSlot_ && &s != heldSlot_) {  // (eyeSlot_: half made, waiting for its right eye)
                    held_ = false;
                    LightLock_Unlock(&lock_);
                    return &s;
                }
        LightLock_Unlock(&lock_);
        if (quit_ || seekPending_) return nullptr;
        if (hold_) held_ = true;  // (parked here: nothing touched until release)
        svcSleepThread(2000000LL);
    }
}

void Player::decodeVideo(AVPacket* pkt) {
    if (hw_) decodeVideoHw(pkt);
    else decodeVideoSw(pkt);
}

// --- hardware (New 3DS MVD) ---

bool Player::renderHwFrame() {
    if (hwPts_.empty()) return false;
    // Frames come out in display order: give each the smallest pending pts.
    auto it = std::min_element(hwPts_.begin(), hwPts_.end());
    double pts = *it;
    hwPts_.erase(it);
    bool late = !preroll_ && pts < clock_ - 0.15;
    if (late) ++lateFrames_;
    MVDSTD_Config cfg;
    if (pts < dropUntil_ || late) {
        // Not shown, but still taken out of the decoder: left there, the next request got this older picture under
        // the next one's time, and every picture after it was one behind (the video kept jumping back a frame).
        mvdstdGenerateDefaultConfig(&cfg, codedW_, codedH_, codedW_, codedH_, nullptr, (u32*)discardBuf_, (u32*)discardBuf_);
        mvdstdRenderVideoFrame(&cfg, true);
        return false;
    }

    Slot* s = waitFreeSlot();
    if (!s) return false;
    if (nalFed_ <= 12) {
        applog::log("mvd: taking out a picture");
        if (preroll_) applog::flushNow();  // (not once playing: these waits on the card made the first second's 12 late frames)
    }
    mvdstdGenerateDefaultConfig(&cfg, codedW_, codedH_, codedW_, codedH_, nullptr, (u32*)s->buf, (u32*)s->buf);
    Result r = mvdstdRenderVideoFrame(&cfg, true);
    if (r != MVD_STATUS_OK) return false;
    LightLock_Lock(&lock_);
    s->pts = pts;
    s->ready = true;
    LightLock_Unlock(&lock_);
    return true;
}

void Player::decodeVideoHw(AVPacket* pkt) {
    if (av_bsf_send_packet(bsf_, pkt) < 0) return;
    AVPacket* out = av_packet_alloc();
    while (av_bsf_receive_packet(bsf_, out) == 0) {
        int64_t ts = out->pts != AV_NOPTS_VALUE ? out->pts : out->dts;
        double pts = ts != AV_NOPTS_VALUE ? vSecs(ts) : clock_;
        bool frameDone = false;

        // Split the Annex B access unit into NAL units ("00 00 01" + NAL).
        const uint8_t* d = out->data;
        int n = out->size;
        int i = 0;
        auto nextStart = [&](int from) {
            for (int k = from; k + 2 < n; ++k)
                if (d[k] == 0 && d[k + 1] == 0 && d[k + 2] == 1) return k;
            return n;
        };
        i = nextStart(0);
        while (i < n) {
            int nalStart = i + 3;
            int nalEnd = nextStart(nalStart);
            int end = nalEnd;
            while (end > nalStart && d[end - 1] == 0) --end;  // trailing zero of a 4-byte start code
            int len = end - nalStart;
            int nalType = len > 0 ? d[nalStart] & 0x1F : 0;
            // SEI (6) and access unit delimiters (9) hold no picture. x264's
            // SEI at the start of a file left the first keyframe half decoded
            // (INCOMPLETEPROCESSING) and the picture grey until the next one.
            if (nalType == 6 || nalType == 9 || hwRejected_) len = 0;
            // A picture that depends on others, sent while the decoder holds no keyframe, crashed the system's decoder
            // service (and the app with it): an HLS stream began with a tiny black keyframe the decoder turned down,
            // and the next picture took it down. So those wait for a keyframe the decoder took.
            if (nalType == 1 && hwNeedKey_) {
                if (hwSkipped_++ < 3) applog::log("mvd: picture skipped: waiting for a keyframe the decoder takes");
                len = 0;
            }
            if (len > 0 && (size_t)len + 3 <= kNalBufSize) {
                nalBuf_[0] = 0;
                nalBuf_[1] = 0;
                nalBuf_[2] = 1;
                memcpy(nalBuf_ + 3, d + nalStart, len);
                GSPGPU_FlushDataCache(nalBuf_, len + 3);
                int type = d[nalStart] & 0x1F;
                // (the first units of each video logged and on the card first: an HLS stream crashed the system's
                // decoder service, taking the app with it, before the log got that far)
                const bool trace = nalFed_ < 12;
                if (trace) {
                    applog::log("mvd: unit %d: type %d, %d bytes", nalFed_, type, len);
                    if (preroll_) applog::flushNow();  // (as above)
                }
                ++nalFed_;
                Result r = mvdstdProcessVideoFrame(nalBuf_, len + 3, 0, nullptr);
                if (trace) applog::log("mvd: unit %d -> %08lx", nalFed_ - 1, (unsigned long)r);
                for (int again = 0; r == MVD_STATUS_INCOMPLETEPROCESSING && again < 4; ++again)
                    r = mvdstdProcessVideoFrame(nalBuf_, len + 3, 0, nullptr);
                if (nalLogged_ < 20 && (r == MVD_STATUS_INCOMPLETEPROCESSING || !MVD_CHECKNALUPROC_SUCCESS(r)))
                    applog::log("mvd: nal %d type %d len %d -> %08lx", nalLogged_++, type, len, (unsigned long)r);
                if (!MVD_CHECKNALUPROC_SUCCESS(r)) {
                    if (++hwErrors_ == 30) {
                        LightLock_Lock(&lock_);
                        error_ = "hardware decoder can't play this video; turn off hardware decoding in Settings";
                        LightLock_Unlock(&lock_);
                    }
                } else if ((type == 1 || type == 5) && r != MVD_STATUS_PARAMSET) {
                    frameDone = true;
                }
                if (type == 5 && !MVD_CHECKNALUPROC_SUCCESS(r)) {
                    // A keyframe turned down: sending it more crashed the decoder service (and the app). Nothing more
                    // goes to it; the main loop reopens the video with software decoding (hwRejected()).
                    if (!hwRejected_) applog::log("mvd: keyframe turned down (%08lx): switching to software decoding", (unsigned long)r);
                    hwRejected_ = true;
                } else if (type == 5) {
                    hwNeedKey_ = false;
                }
            }
            i = nalEnd;
        }
        if (frameDone) {
            hwPts_.push_back(pts);
            renderHwFrame();
        }
        av_packet_unref(out);
    }
    av_packet_free(&out);
}

// --- software (FFmpeg + Y2R colour conversion) ---

void Player::decodeVideoSw(AVPacket* pkt) {
    const bool h264 = !mobi_ && vdec_ && vdec_->codec_id == AV_CODEC_ID_H264;
    if (h264 && pkt) {
        const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (ts != AV_NOPTS_VALUE) {
            const double at = vSecs(ts);
            const bool spare = sparePicture(pkt->data, pkt->size, lengthBytes_);
            // After a jump: pictures before the target are only decoded for the ones made from them.
            if (spare && at < dropUntil_) return;
            // Falling behind: pictures no other one is made from are left out before they cost anything (keepup.h).
            if (!preroll_ && dropUntil_ < 0 && keep_.leaveOut(at - clock_, spare, (nSlots_ - 2) * frameSecs_)) {
                ++leftOut_;
                return;
            }
        }
    }
    if (!preroll_) {
        if (!lagging_ && vdec_ && dropUntil_ < 0 && !vq_.empty()) {
            int64_t ts = vq_.front()->pts != AV_NOPTS_VALUE ? vq_.front()->pts : vq_.front()->dts;
            // (other formats: more than 0.3 s behind, FFmpeg leaves out what it can until it has caught up)
            if (!h264 && ts != AV_NOPTS_VALUE && vSecs(ts) < clock_ - 0.3) lagging_ = true;
            // Pictures already coming out late: with frame threading the queued packets run several pictures ahead
            // of what's decoded, so the check above only fired after ~60 s of stutters (575 pictures shown late
            // in a 480p video's heavy first minute).
            const bool picturesLate = lateFrames_ + (int)shownLate_ >= 15 || leftOut_ >= 8;
            if ((lagging_ || picturesLate) && vdec_->skip_loop_filter != AVDISCARD_ALL) {
                // Decoding can't keep up (480p is near the New 3DS's limit): leave out the deblocking filter (~20-30%
                // of H.264 decoding; slightly blockier edges) for the rest of this video, as on the Old 3DS
                vdec_->skip_loop_filter = AVDISCARD_ALL;
                vdec_->flags2 |= AV_CODEC_FLAG2_FAST;
                applog::log("player: decoding fell behind at %.1f s: deblocking filter off from here", clock_);
            }
        }
        vdec_->skip_frame = lagging_ ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    }
    if (mobi_) {  // one packet, one picture, none held back (nothing to drain)
        if (!pkt) return;
        // Decoding itself can't keep up (a hard stretch; skipping the conversion of late pictures doesn't help then):
        // more than half a second behind, with a later keyframe already queued, go straight to that keyframe. The
        // picture holds still meanwhile instead of the video running ever later. Only at a left eye, so no half-made
        // pair is left waiting.
        // (A MobiClip I-frame: the top bit of byte 1, the decoder reads 16-bit words byte-swapped. FFmpeg's moflex
        // demuxer tests byte 0 for its key flag, which is set on almost every picture: measured on the helper's
        // stream, 630 of 635 flagged for 22 real I-frames; 3D has one every 240 pictures, both eyes.)
        auto intra = [](const AVPacket* q) { return q->size >= 2 && (q->data[1] & 0x80); };
        const int64_t pts0 = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (!preroll_ && dropUntil_ < 0 && pts0 != AV_NOPTS_VALUE && !(eyes_ && (pts0 & 1)) && !intra(pkt) &&
            vSecs(pts0) < clock_ - 0.5) {
            size_t key = 0;
            for (size_t i = 0; i < vq_.size() && !key; ++i) {
                const AVPacket* q = vq_[i];
                const int64_t t = q->pts != AV_NOPTS_VALUE ? q->pts : q->dts;
                if (intra(q) && t != AV_NOPTS_VALUE && !(eyes_ && (t & 1)) && vSecs(t) >= clock_ - 0.05)
                    key = i + 1;
            }
            if (key) {
                int dropped = 1;
                for (size_t i = 0; i + 1 < key; ++i) {
                    AVPacket* q = vq_.front();
                    vq_.pop_front();
                    queuedBytes_ -= q->size;
                    av_packet_free(&q);
                    ++dropped;
                }
                lateFrames_ += eyes_ ? dropped / 2 : dropped;
                ++keyJumps_;
                return;
            }
        }
        MobiPicture pic;
        if (mobidec_decode(mobi_, pkt->data, pkt->size, &pic) <= 0) return;
        // a view of the decoder's own picture (it stays valid for 5 more): frame_ owns nothing here
        for (int i = 0; i < 3; ++i) {
            frame_->data[i] = (uint8_t*)pic.data[i];
            frame_->linesize[i] = pic.linesize[i];
        }
        frame_->format = AV_PIX_FMT_YUV420P;
        frame_->width = vw_;
        frame_->height = vh_;
        frame_->pts = frame_->best_effort_timestamp = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        outputSwFrame(frame_);
        av_frame_unref(frame_);
        return;
    }
    // Far behind: more than a second behind, with a keyframe already queued that isn't late, straight to it. The
    // picture holds meanwhile instead of running ever later than the sound.
    if (pkt && !preroll_ && dropUntil_ < 0 && !eyes_) {
        auto when = [](const AVPacket* q) { return q->pts != AV_NOPTS_VALUE ? q->pts : q->dts; };
        const int64_t t0 = when(pkt);
        if (t0 != AV_NOPTS_VALUE && vSecs(t0) < clock_ - 1.0) {
            size_t key = 0;
            for (size_t i = 0; i < vq_.size() && !key; ++i) {
                const int64_t t = when(vq_[i]);
                if ((vq_[i]->flags & AV_PKT_FLAG_KEY) && t != AV_NOPTS_VALUE && vSecs(t) >= clock_ - 0.2) key = i + 1;
            }
            if (key) {
                int dropped = 1;
                for (size_t i = 0; i + 1 < key; ++i) {
                    AVPacket* q = vq_.front();
                    vq_.pop_front();
                    queuedBytes_ -= q->size;
                    av_packet_free(&q);
                    ++dropped;
                }
                avcodec_flush_buffers(vdec_);  // (the pictures it still holds are older still)
                lateFrames_ += dropped;
                if (++keyJumps_ <= 5) applog::log("player: %.1f s behind at %.1f s: on to the next keyframe (%d pictures left out)",
                                                  clock_ - vSecs(t0), clock_, dropped);
                return;
            }
        }
    }
    // Pictures that can't be decoded (Old 3DS: "get_buffer() failed" on every one, no memory for the pictures; the
    // sound played on alone and the video "ended" early): 60 packets in a row without one picture stops it with an
    // error.
    const int sent = avcodec_send_packet(vdec_, pkt);
    bool got = false;
    while (avcodec_receive_frame(vdec_, frame_) == 0) {
        got = true;
        outputSwFrame(frame_);
        av_frame_unref(frame_);
    }
    if (got) noPictures_ = 0;
    else if (pkt && sent < 0 && sent != AVERROR(EAGAIN) && ++noPictures_ == 60) {
        applog::log("player: 60 video packets without a picture (%s)", heapInfo().c_str());
        LightLock_Lock(&lock_);
        error_ = "the video can't be decoded (out of memory?)";
        LightLock_Unlock(&lock_);
    }
}

void Player::outputSwFrame(AVFrame* f) {
    const u64 outT0 = svcGetSystemTick();
    struct OutTime {  // the time spent here (copy + colour conversion), for the per-second line
        u64 t0; u64& sum;
        ~OutTime() { sum += svcGetSystemTick() - t0; }
    } outTime{outT0, outTicks_};
    u64 tw = svcGetSystemTick();
    finishConversion(true);  // the last picture's conversion ran while this one decoded
    outWaitTicks_ += svcGetSystemTick() - tw;
    int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
    double pts = ts != AV_NOPTS_VALUE ? vSecs(ts) : clock_;
    const bool rightEye = eyes_ && ts != AV_NOPTS_VALUE && (ts & 1);
    if (rightEye && !eyeSlot_) return;  // its left eye was skipped: so is this one
    // Late: skip converting and showing it (frame skip; every picture is still decoded, MobiClip needs that). A
    // MobiClip pair more than a picture behind goes, so a slow stretch catches up at once instead of running late.
    // But never starve the screen: with nothing new shown for 100 ms a late picture is shown anyway. (Decoding
    // that only just keeps up, a little behind, made every picture "late": all were decoded and dropped and the
    // picture froze for seconds, measured 8.6 s on an Old 3DS in 3D. Clownsec's player does the same.)
    // H.264: what comes out is shown, up to half a second late; what won't make it is left out before (decodeVideoSw).
    const double tooLate = mobi_ ? 0.05 : vdec_ && vdec_->codec_id == AV_CODEC_ID_H264 ? 0.5 : 0.1;
    bool late = !preroll_ && pts < clock_ - tooLate;
    if (late && !rightEye) {
        const u32 shown = lastShownMs_;
        keptLate_ = shown && (u32)osGetTime() - shown >= 100;
        if (keptLate_) late = false;
    } else if (late && rightEye && keptLate_) {
        late = false;
    }
    if (pts < dropUntil_ || late) {
        if (pts >= dropUntil_ && !rightEye) ++lateFrames_;
        if (rightEye) {  // give back the half-made picture
            LightLock_Lock(&lock_);
            eyeSlot_->pts = -1;
            eyeSlot_->ready = false;
            LightLock_Unlock(&lock_);
            eyeSlot_ = nullptr;
        }
        return;
    }
    if (lagging_ && pts >= clock_) lagging_ = false;
    if (!barsKnown_ && !rightEye && barCheck_++ % 12 == 0) findBars(f);
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) {
        LightLock_Lock(&lock_);
        error_ = std::string("unsupported pixel format ") + av_get_pix_fmt_name((AVPixelFormat)f->format);
        LightLock_Unlock(&lock_);
        return;
    }
    u64 ts0 = svcGetSystemTick();
    Slot* s = rightEye ? eyeSlot_ : waitFreeSlot();
    outSlotTicks_ += svcGetSystemTick() - ts0;
    if (!s) return;
    const u64 tc0 = svcGetSystemTick();

    // paired eyes: this frame is one eye, converted into its half of the picture
    const int w = eyes_ ? dispW_ / 2 : dispW_, h = dispH_;
    const int x0 = rightEye ? w : 0;
    // The converter reads by DMA from linear memory. The fast MobiClip decoder's pictures are already there, rows of
    // exactly the width: read in place. Otherwise the planes are copied, top row first, bottom first for Flip:
    // vertical (see drawTexture).
    uint8_t* y = y2rIn_;
    uint8_t* u = y + w * h;
    uint8_t* v = u + (w / 2) * (h / 2);
    int gapY = 0, gapC = 0;  // unused bytes after each row
    bool inPlace = false;
    if (picBytes_ && inPlaceOk_ && !mobi_ && !flipV_ && !swHalf_ && !eyes_ && f->buf[0] && f->height >= h && f->linesize[0] >= w &&
        f->linesize[1] >= w / 2 && f->linesize[2] == f->linesize[1])
        for (const uint8_t* m : picMem_) inPlace = inPlace || (m && f->buf[0]->data == m);
    if (inPlace) {  // decoded into linear memory: read where it is
        y = f->data[0], u = f->data[1], v = f->data[2];
        gapY = f->linesize[0] - w, gapC = f->linesize[1] - w / 2;
        GSPGPU_FlushDataCache(y, (u32)f->linesize[0] * h);
        GSPGPU_FlushDataCache(u, (u32)f->linesize[1] * (h / 2));
        GSPGPU_FlushDataCache(v, (u32)f->linesize[2] * (h / 2));
    } else if (mobi_ && !flipV_ && f->linesize[0] == w && f->linesize[1] == w / 2 && f->linesize[2] == w / 2 && f->height >= h) {
        y = f->data[0], u = f->data[1], v = f->data[2];
        GSPGPU_FlushDataCache(y, (u32)w * h);
        GSPGPU_FlushDataCache(u, (u32)(w / 2) * (h / 2));
        GSPGPU_FlushDataCache(v, (u32)(w / 2) * (h / 2));
    } else if (swHalf_) {  // each output pixel: the average of 2x2 (see setupVideo)
        bool topFirst = !flipV_;
        for (int r = 0; r < h; ++r) {
            const uint8_t* a = f->data[0] + (2 * r) * f->linesize[0];
            const uint8_t* b = a + f->linesize[0];
            uint8_t* d = y + (topFirst ? r : h - 1 - r) * w;
            for (int x = 0; x < w; ++x) d[x] = (uint8_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
        }
        const int cw = w / 2, ch = h / 2;
        for (int r = 0; r < ch; ++r) {
            int dst = (topFirst ? r : ch - 1 - r) * cw;
            for (int pl = 1; pl <= 2; ++pl) {
                const uint8_t* a = f->data[pl] + (2 * r) * f->linesize[pl];
                const uint8_t* b = a + f->linesize[pl];
                uint8_t* d = (pl == 1 ? u : v) + dst;
                for (int x = 0; x < cw; ++x) d[x] = (uint8_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
            }
        }
        GSPGPU_FlushDataCache(y2rIn_, (size_t)w * h * 3 / 2);
    } else {
        bool topFirst = !flipV_;
        int cw = std::min(w, f->linesize[0]);
        for (int r = 0; r < h; ++r) {
            int dst = topFirst ? r : h - 1 - r;
            memcpy(y + dst * w, f->data[0] + r * f->linesize[0], cw);
        }
        int cw2 = std::min(w / 2, f->linesize[1]);
        for (int r = 0; r < h / 2; ++r) {
            int dst = topFirst ? r : h / 2 - 1 - r;
            memcpy(u + dst * (w / 2), f->data[1] + r * f->linesize[1], cw2);
            memcpy(v + dst * (w / 2), f->data[2] + r * f->linesize[2], cw2);
        }
        GSPGPU_FlushDataCache(y2rIn_, (size_t)w * h * 3 / 2);
    }
    outCopyTicks_ += svcGetSystemTick() - tc0;

    Y2RU_ConversionParams p;
    memset(&p, 0, sizeof p);
    p.input_format = INPUT_YUV420_INDIV_8;
    p.output_format = OUTPUT_RGB_16_565;
    p.rotation = ROTATION_NONE;
    p.block_alignment = BLOCK_8_BY_8;  // output directly in GPU texture tiles
    p.input_line_width = (s16)w;
    p.input_lines = (s16)h;
    p.standard_coefficient = f->format == AV_PIX_FMT_YUVJ420P ? COEFFICIENT_ITU_R_BT_601 : COEFFICIENT_ITU_R_BT_601_SCALING;
    p.alpha = 0xFF;
    Y2RU_SetConversionParams(&p);
    Y2RU_SetSendingY(y, w * h, w, gapY);
    Y2RU_SetSendingU(u, (w / 2) * (h / 2), w / 2, gapC);
    Y2RU_SetSendingV(v, (w / 2) * (h / 2), w / 2, gapC);
    // One 8-line row of tiles per transfer (skipping the other eye's half).
    Y2RU_SetReceiving(s->buf + x0 * 8 * 2, w * h * 2, w * 8 * 2, (dispW_ - w) * 8 * 2);
    // The converter works on its own while the next picture decodes; finishConversion collects it.
    Handle done = 0;
    Y2RU_SetTransferEndInterrupt(true);
    Y2RU_GetTransferEndEvent(&done);
    Y2RU_StartConversion();
    convDone_ = done;
    convSlot_ = s;
    convPts_ = pts;
    convRight_ = rightEye;
    if (inPlace) av_frame_unref(convFrame_), av_frame_move_ref(convFrame_, f);  // (kept from the decoder until it's converted)
}

// FFmpeg asks for memory for a picture (from its decoding threads too).
int Player::givePicture(AVCodecContext* c, AVFrame* f, int flags) {
    Player* p = static_cast<Player*>(c->opaque);
    if (p && (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P)) {
        int w = f->width, h = f->height, align[AV_NUM_DATA_POINTERS];
        // Rows exactly as long as in FFmpeg's own pictures: H.264 reads earlier pictures with this one's row length, and
        // they may be of either kind (the same sums as update_frame_pool in FFmpeg's get_buffer.c).
        avcodec_align_dimensions2(c, &w, &h, align);
        while (w % align[0] || (w / 2) % align[1] || (w / 2) % align[2]) w += w & ~(w - 1);
        const size_t ySize = (size_t)w * h, cSize = ySize / 4;
        uint8_t* mem = nullptr;
        if (ySize + 2 * cSize <= p->picBytes_) {
            LightLock_Lock(&p->picLock_);
            for (int i = 0; i < kPicBufs && !mem; ++i)
                if (p->picMem_[i] && !p->picUsed_[i]) p->picUsed_[i] = true, mem = p->picMem_[i];
            LightLock_Unlock(&p->picLock_);
        }
        if (mem) {
            f->buf[0] = av_buffer_create(mem, p->picBytes_, takePicture, p, 0);
            if (f->buf[0]) {
                f->data[0] = mem, f->data[1] = mem + ySize, f->data[2] = mem + ySize + cSize;
                f->linesize[0] = w, f->linesize[1] = f->linesize[2] = w / 2;
                f->extended_data = f->data;
                return 0;
            }
            takePicture(p, mem);
        }
    }
    return avcodec_default_get_buffer2(c, f, flags);
}

void Player::takePicture(void* opaque, uint8_t* data) {
    Player* p = static_cast<Player*>(opaque);
    LightLock_Lock(&p->picLock_);
    for (int i = 0; i < kPicBufs; ++i)
        if (p->picMem_[i] == data) p->picUsed_[i] = false;
    LightLock_Unlock(&p->picLock_);
}

// The picture being converted: wait for the converter, then hand it to the display (keep), or drop it.
void Player::finishConversion(bool keep) {
    if (!convDone_) return;
    const Result waited = svcWaitSynchronization(convDone_, 200000000LL);
    svcCloseHandle(convDone_);
    convDone_ = 0;
    if (convFrame_ && convFrame_->buf[0]) {
        if (waited != 0 && inPlaceOk_) {  // (never seen; the copy has always worked)
            inPlaceOk_ = false;
            applog::log("player: the colour converter didn't finish a picture read in place: copying them from here");
        }
        av_frame_unref(convFrame_);
    }
    Slot* s = convSlot_;
    convSlot_ = nullptr;
    if (!keep) return;
    const bool rightEye = convRight_;
    const double pts = convPts_;

    if (eyes_ && !rightEye) {  // the left eye is in: the picture waits for its right
        if (eyeSlot_ && eyeSlot_ != s) {  // a right eye never came for the last one (a lost frame): drop it
            LightLock_Lock(&lock_);
            eyeSlot_->ready = false;
            LightLock_Unlock(&lock_);
        }
        eyeSlot_ = s;
        LightLock_Lock(&lock_);
        s->pts = -1;  // taken (waitFreeSlot won't hand it out), not ready yet
        LightLock_Unlock(&lock_);
        return;
    }
    eyeSlot_ = nullptr;
    LightLock_Lock(&lock_);
    s->pts = pts;
    s->ready = true;
    LightLock_Unlock(&lock_);
}

// --- audio ---

static inline float sampleAt(const AVFrame* f, int ch, int i, int channels) {
    switch (f->format) {
        case AV_SAMPLE_FMT_FLTP: return ((const float*)f->extended_data[ch])[i];
        case AV_SAMPLE_FMT_FLT: return ((const float*)f->extended_data[0])[i * channels + ch];
        case AV_SAMPLE_FMT_S16P: return ((const int16_t*)f->extended_data[ch])[i] / 32768.0f;
        case AV_SAMPLE_FMT_S16: return ((const int16_t*)f->extended_data[0])[i * channels + ch] / 32768.0f;
        case AV_SAMPLE_FMT_S32P: return ((const int32_t*)f->extended_data[ch])[i] / 2147483648.0f;
        case AV_SAMPLE_FMT_S32: return ((const int32_t*)f->extended_data[0])[i * channels + ch] / 2147483648.0f;
        case AV_SAMPLE_FMT_U8: return (((const uint8_t*)f->extended_data[0])[i * channels + ch] - 128) / 128.0f;
        case AV_SAMPLE_FMT_U8P: return (((const uint8_t*)f->extended_data[ch])[i] - 128) / 128.0f;
        default: return 0;
    }
}

// Above 100%: the samples are amplified, with a soft limiter instead of hard clipping (no crackle on loud parts).
static inline float boost(float v, float g) {
    if (g <= 1.0f) return v;
    v *= g;
    const float t = 0.6f, a = fabsf(v);  // the knee: louder than this is squeezed smoothly towards full scale
    if (a <= t) return v;
    float y = t + (1 - t) * tanhf((a - t) / (1 - t));
    return v < 0 ? -y : y;
}

// boost() for 16-bit samples without floating point (tanhf per sample took an Old 3DS ~10% of its processor at
// 400%): the gain as a whole-number multiply, the squeeze above the knee from a table of the same curve.
struct Boost16 {
    static const int kKnee = 19661;  // 0.6 of full scale
    static const int kStep = 3;      // table entry per 8 sample values above the knee
    float g = -1;
    int gq = 256;                    // gain, 8 fractional bits
    std::vector<int16_t> knee;       // |v| above the knee -> output
    void set(float gain) {
        if (gain == g) return;
        g = gain;
        gq = (int)lrintf(gain * 256);
        int maxV = (int)(32768.0f * gain) + 8;
        knee.assign(std::max(1, ((maxV - kKnee) >> kStep) + 2), 0);
        const float t = 0.6f;
        for (size_t i = 0; i < knee.size(); ++i) {
            float a = (kKnee + ((int)i << kStep)) / 32768.0f;
            float y = t + (1 - t) * tanhf((a - t) / (1 - t));
            knee[i] = (int16_t)std::min(32767L, lrintf(y * 32767.0f));
        }
    }
    inline int16_t operator()(int16_t in) const {
        int v = (in * gq) >> 8, a = v < 0 ? -v : v;
        if (a <= kKnee) return (int16_t)v;
        size_t i = std::min(knee.size() - 1, (size_t)((a - kKnee) >> kStep));
        return v < 0 ? (int16_t)-knee[i] : knee[i];
    }
};
static Boost16 s_boost16;

static inline int16_t toS16(float v) {
    v = v * 32767.0f;
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return (int16_t)lrintf(v);
}

void Player::audioFrameToPcm(AVFrame* f) {
    int channels = f->ch_layout.nb_channels;
    if (channels <= 0) return;
    int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
    double pts = ts != AV_NOPTS_VALUE ? aSecs(ts) : -1;

    int skip = 0;
    if (pts >= 0 && pts < dropUntil_) {
        skip = (int)((dropUntil_ - pts) * f->sample_rate);
        if (skip >= f->nb_samples) return;
        pts += skip / (double)f->sample_rate;
    }
    int fl = 0, fr = channels > 1 ? 1 : 0, fc = -1, bl = -1, br = -1;
    if (channels > 2) {
        fl = av_channel_layout_index_from_channel(&f->ch_layout, AV_CHAN_FRONT_LEFT);
        fr = av_channel_layout_index_from_channel(&f->ch_layout, AV_CHAN_FRONT_RIGHT);
        fc = av_channel_layout_index_from_channel(&f->ch_layout, AV_CHAN_FRONT_CENTER);
        bl = av_channel_layout_index_from_channel(&f->ch_layout, AV_CHAN_SIDE_LEFT);
        if (bl < 0) bl = av_channel_layout_index_from_channel(&f->ch_layout, AV_CHAN_BACK_LEFT);
        br = av_channel_layout_index_from_channel(&f->ch_layout, AV_CHAN_SIDE_RIGHT);
        if (br < 0) br = av_channel_layout_index_from_channel(&f->ch_layout, AV_CHAN_BACK_RIGHT);
        if (fl < 0) fl = 0;
        if (fr < 0) fr = 1;
    }
    const float g = volume_;  // above 1: boost()
    // 16-bit mono/stereo: copied as they are up to 100% (the volume is then the DSP's mix), above it Boost16; no floating point.
    // (ADPCM and the fixed-point MP3 decoder give 16-bit samples; per sample float work cost an Old 3DS ~10% of its
    // processor.)
    if (channels <= 2 && (f->format == AV_SAMPLE_FMT_S16P || f->format == AV_SAMPLE_FMT_S16)) {
        const bool amp = g > 1.0f;
        if (amp) s_boost16.set(g);
        const bool planar = f->format == AV_SAMPLE_FMT_S16P;
        const int16_t* L = (const int16_t*)f->extended_data[0];
        const int16_t* R = planar && channels > 1 ? (const int16_t*)f->extended_data[1] : L;
        const int step = planar ? 1 : channels, rOff = planar || channels < 2 ? 0 : 1;
        const int n = f->nb_samples - skip;
        framePcm_.resize(n * 2);
        int16_t* out = framePcm_.data();
        if (amp) {
            for (int k = 0, i = skip; k < n; ++k, ++i) {
                out[2 * k] = s_boost16(L[i * step]);
                out[2 * k + 1] = s_boost16(R[i * step + rOff]);
            }
        } else {
            for (int k = 0, i = skip; k < n; ++k, ++i) {
                out[2 * k] = L[i * step];
                out[2 * k + 1] = R[i * step + rOff];
            }
        }
        pushPcm(out, n, pts);
        return;
    }
    // AAC (floating point, YouTube's): the plain mono / stereo case without a function call and a few comparisons per
    // sample. Rounded, and held to 16 bits by one instruction.
    if (channels <= 2 && f->format == AV_SAMPLE_FMT_FLTP) {
        const bool amp = g > 1.0f;
        if (amp) s_boost16.set(g);
        const float* L = (const float*)f->extended_data[0];
        const float* R = channels > 1 ? (const float*)f->extended_data[1] : L;
        const int n = f->nb_samples - skip;
        framePcm_.resize(n * 2);
        int16_t* out = framePcm_.data();
        auto s16 = [](float v) { return (int16_t)__ssat((int)(v * 32768.0f + 65536.5f) - 65536, 16); };
        for (int k = 0, i = skip; k < n; ++k, ++i) {
            const int16_t l = s16(L[i]), r = channels > 1 ? s16(R[i]) : l;
            out[2 * k] = amp ? s_boost16(l) : l;
            out[2 * k + 1] = amp ? s_boost16(r) : r;
        }
        pushPcm(out, n, pts);
        return;
    }
    framePcm_.clear();
    for (int i = skip; i < f->nb_samples; ++i) {
        float l = sampleAt(f, fl, i, channels), r = sampleAt(f, fr, i, channels);
        if (channels > 2) {
            float c = fc >= 0 ? sampleAt(f, fc, i, channels) * 0.707f : 0;
            float sl = bl >= 0 ? sampleAt(f, bl, i, channels) * 0.707f : 0;
            float sr = br >= 0 ? sampleAt(f, br, i, channels) * 0.707f : 0;
            l = (l + c + sl) * 0.5f;
            r = (r + c + sr) * 0.5f;
        }
        framePcm_.push_back(toS16(boost(l, g)));
        framePcm_.push_back(toS16(boost(r, g)));
    }
    pushPcm(framePcm_.data(), (int)framePcm_.size() / 2, pts);
}

void Player::pushPcm(const int16_t* p, int frames, double pts) {
    if (frames <= 0) return;
    if ((pts >= 0 || stretch_.holding()) && stretch_.feed(p, frames, pts, rate_)) {
        if (!stretch_.out.empty()) stagePcm(stretch_.out.data(), (int)stretch_.out.size() / 2, stretch_.outPts, stretch_.outRate);
        stretch_.out.clear();
        return;
    }
    stagePcm(p, frames, pts, 1.0);
}

void Player::stagePcm(const int16_t* p, int frames, double pts, double rate) {
    if (staging_.empty()) stagingPts_ = pts;
    stagingRate_ = rate;
    staging_.insert(staging_.end(), p, p + frames * 2);
    submitPcm(false);
}

void Player::submitPcm(bool flush) {
    while ((int)staging_.size() >= kWaveSamples * 2 || (flush && !staging_.empty())) {
        // Wait for a free buffer (playback drains them).
        while (wave_[nextWave_].status == NDSP_WBUF_QUEUED || wave_[nextWave_].status == NDSP_WBUF_PLAYING) {
            if (quit_ || seekPending_) { staging_.clear(); return; }
            svcSleepThread(2000000LL);
        }
        int frames = std::min((int)staging_.size() / 2, kWaveSamples);
        ndspWaveBuf& w = wave_[nextWave_];
        memcpy((void*)w.data_vaddr, staging_.data(), frames * 4);
        DSP_FlushDataCache(w.data_vaddr, frames * 4);
        w.nsamples = frames;
        w.looping = false;
        wavePts_[nextWave_] = stagingPts_ >= 0 ? stagingPts_ : clock_;
        waveRate_[nextWave_] = stagingRate_;
        ndspChnWaveBufAdd(kChannel, &w);
        nextWave_ = (nextWave_ + 1) % kWaveBufs;
        staging_.erase(staging_.begin(), staging_.begin() + frames * 2);
        if (stagingPts_ >= 0) stagingPts_ += frames * stagingRate_ / (double)sampleRate_;
    }
}

bool Player::decodeAudio(AVPacket* pkt) {
    if (avcodec_send_packet(adec_, pkt) < 0 && pkt) return false;
    while (avcodec_receive_frame(adec_, frame_) == 0) {
        audioFrameToPcm(frame_);
        av_frame_unref(frame_);
    }
    return true;
}

void Player::run() {
    applog::log("player: playback thread on core %d", svcGetProcessorID());
    while (!quit_) {
        if (hold_) {  // HOME Menu / sleep: hands off the decoder, Y2R and the DSP (holdAndWait)
            held_ = true;
            svcSleepThread(10000000LL);
            continue;
        }
        held_ = false;
        if (pendingAudio_ >= 0) {
            int a = pendingAudio_;
            switchAudio(a);
            pendingAudio_ = -1;
        }
        if (seekPending_) doSeek();
        watchSound();

        // Leave preroll once enough is buffered (see kPrerollSecs).
        if (preroll_) {
            if (!prerollSince_) prerollSince_ = osGetTime();
            bool patient = osGetTime() - prerollSince_ < kPrerollMaxMs * prerollScale_;
            int ready = 0;
            LightLock_Lock(&lock_);
            for (Slot& s : activeSlots())
                if (s.ready) ++ready;
            LightLock_Unlock(&lock_);
            bool full = queuedBytes_ >= kMaxQueuedBytes - 512 * 1024;
            bool videoOk = demuxEof_ || (ready > 0 && (!patient || ((ready >= std::min(nSlots_, (int)kPrerollSlots) || vIndex_ < 0) &&
                                                                   (queuedSeconds() >= prerollSecs_ * prerollScale_ || full))));
            bool audioOk = aIndex_ < 0 || demuxEof_ || queuedWaveBufs() >= (patient ? kWaveBufs - 3 : 4) || (full && queuedWaveBufs() >= 4);
            // The sound ran dry mid-video with seconds of the video already here (the decoder fell behind for a
            // moment): on again once 2 pictures and ~0.4 s of sound are ready, not the whole start-up wait.
            if (rebuffering_ && queuedSeconds() >= 3 && ready >= std::min(nSlots_, 2) && queuedWaveBufs() >= 4)
                videoOk = audioOk = true;
            if (videoOk && audioOk) {
                if (rebuffering_)
                    applog::log("player: on again after %llu ms of rebuffering", (unsigned long long)(osGetTime() - prerollSince_));
                rebuffering_ = false;
                prerollSince_ = 0;
                LightLock_Lock(&lock_);
                double start = clock_;
                for (Slot& s : activeSlots())
                    if (s.ready && s.pts < start) start = s.pts;
                if (aIndex_ >= 0) {
                    for (int i = 0; i < kWaveBufs; ++i)
                        if (wave_[i].status == NDSP_WBUF_QUEUED && wavePts_[i] < start) start = wavePts_[i];
                }
                if (dropUntil_ > 0) start = std::max(start, (double)dropUntil_);
                clock_ = start;
                wallBase_ = start;
                wallStart_ = osGetTime();
                preroll_ = false;
                dropUntil_ = -1;
                lateFrames_ = 0, shownLate_ = 0, keyJumps_ = 0, gaps_ = 0, maxGapMs_ = 0, lastNewPicAt_ = 0, lastShownMs_ = 0;
                loggedLate_ = loggedShownLate_ = loggedJumps_ = loggedGaps_ = 0, summaryAt_ = osGetTime() + 30000;
                keep_.reset();
                leftOut_ = loggedLeftOut_ = 0, loggedShown_ = shownNew_, worstLate_ = 0;
                startedAt_ = osGetTime();
                if (aIndex_ >= 0 && !paused_) ndspChnSetPaused(kChannel, false);
                LightLock_Unlock(&lock_);
            }
        } else if (aIndex_ >= 0 && !demuxEof_ && queuedWaveBufs() == 0 && !paused_) {
            // Sound ran dry: rebuffer.
            applog::log("player: sound ran dry at %.1f s (queue %.1f s, %d sound packets): rebuffering", clock_,
                        queuedSeconds(), (int)aq_.size());
            LightLock_Lock(&lock_);
            preroll_ = true;
            rebuffering_ = true;
            ndspChnSetPaused(kChannel, true);
            LightLock_Unlock(&lock_);
        }

        if (paused_ && !preroll_) {
            svcSleepThread(10000000LL);
            continue;
        }

        bool worked = false;
        auto usNow = [] { return svcGetSystemTick() / (u64)(SYSCLOCK_ARM11 / 1000000); };
        if (!preroll_ && !diagAt_) diagFrom_ = osGetTime(), diagAt_ = diagFrom_ + 1000, demuxUs_ = vdecUs_ = adecUs_ = outTicks_ = 0, demuxN_ = vdecN_ = holdN_ = 0;
        if (diagAt_ && osGetTime() >= diagAt_) {  // what the decode thread spent the last second on
            // Every second in the first 6 s after a start; after that only a second with trouble (late or skipped
            // pictures, a keyframe jump, a stutter, 1 or no picture ready) and a summary every 30 s.
            const u64 nowMs = osGetTime();
            const bool trouble = (unsigned)lateFrames_ != loggedLate_ || shownLate_ != loggedShownLate_ ||
                                 keyJumps_ != loggedJumps_ || gaps_ != loggedGaps_ || leftOut_ != loggedLeftOut_ ||
                                 (!hw_ && minReady_ <= 1);
            const bool summary = nowMs >= summaryAt_;
            if (!hw_ && !mobi_ && vdec_ && !paused_ && !rebuffering_ && !tooSlow_) {
                const int late = (lateFrames_ - (int)loggedLate_) + (int)(shownLate_ - loggedShownLate_);
                // Of the second, without waiting for a free slot (that's being ahead). The video's time has the
                // copies in it: added again here, a decoder busy for 0.6 s counted as flat out. Struggling ones
                // measured 910-1030 ms, ones with pictures to spare 300-700 (/22 logs).
                const u64 slotUs = outSlotTicks_ / (SYSCLOCK_ARM11 / 1000000);
                const bool flatOut = vdecUs_ > slotUs && vdecUs_ - slotUs > 850000;
                if (vdec_->codec_id == AV_CODEC_ID_H264) {
                    // Pictures are left out now rather than late: what counts is what reached the screen. (The next
                    // half second is already here: not the network's doing.)
                    const double due = (nowMs - diagFrom_) / 1000.0 / frameSecs_ * rate_;
                    const bool behind = keep_.strained() || leftOut_ != loggedLeftOut_;
                    const bool poor = shownNew_ - loggedShown_ < due * 0.7 || keyJumps_ != loggedJumps_ || worstLate_ > 0.3;
                    if (behind && poor && vq_.size() >= 6 && queuedSeconds() >= 0.5 && vdec_->skip_loop_filter == AVDISCARD_ALL)
                        ++heavySecs_;
                    else if (heavySecs_ > 0) --heavySecs_;
                } else if (late >= 4 && flatOut && vdec_->skip_loop_filter == AVDISCARD_ALL) ++heavySecs_;
                else if (heavySecs_ > 0 && late == 0) --heavySecs_;
                if (heavySecs_ >= 10) {
                    tooSlow_ = true;
                    applog::log("player: software decoding can't keep up with %dp at %.0f s", vh_, clock_);
                }
            }
            // (trouble that goes on: every fifth second after the first 20. Each line is also work for the SD card)
            if (trouble && !startedAt_) ++troubleLines_;
            const bool say = startedAt_ || (trouble && (troubleLines_ <= 20 || troubleLines_ % 5 == 0)) || summary;
            const unsigned leftOutNow = leftOut_ - loggedLeftOut_, shownNow = shownNew_ - loggedShown_;
            const int worstMs = (int)(worstLate_ * 1000);
            loggedLeftOut_ = leftOut_, loggedShown_ = shownNew_, worstLate_ = 0;
            if (summary) summaryAt_ = nowMs + 30000;
            loggedLate_ = lateFrames_, loggedShownLate_ = shownLate_, loggedJumps_ = keyJumps_, loggedGaps_ = gaps_;
            int ready = 0;
            LightLock_Lock(&lock_);
            for (Slot& s : activeSlots())
                if (s.ready) ++ready;
            LightLock_Unlock(&lock_);
            static unsigned cardSeen = 0;  // (the log's SD card writes this second: see applog::cardBusyMs)
            const unsigned cardNow = applog::cardBusyMs(), cardMs = cardNow - cardSeen;
            cardSeen = cardNow;
            if (say)
            applog::log("player: %s%.0f s: %u pictures shown, %u left out, latest %d ms | read %d in %d ms, video %d in %d ms (%s; out %d ms), "
                        "audio %d ms, held %d | queue %.1f s (%d v, %d a), "
                        "%d frames ready (fewest %d), %d sound bufs, net %d KB ahead, late %d, shown late %u, key jumps %u, "
                        "stutters %u (longest %d ms) | out: converter %d, slot %d, copy %d ms | card %u ms",
                        startedAt_ ? "" : trouble ? "TROUBLE at " : "at ", clock_, shownNow, leftOutNow, worstMs,
                        demuxN_, (int)(demuxUs_ / 1000), vdecN_, (int)(vdecUs_ / 1000), hw_ ? "hw" : mobi_ ? "fast mobiclip" : "ffmpeg",
                        (int)(outTicks_ / (SYSCLOCK_ARM11 / 1000)), (int)(adecUs_ / 1000), holdN_,
                        queuedSeconds(), (int)vq_.size(), (int)aq_.size(), ready, minReady_ == 99 ? ready : minReady_, queuedWaveBufs(), net_.bufferedAheadKB(),
                        (int)lateFrames_, shownLate_, keyJumps_, gaps_, maxGapMs_,
                        (int)(outWaitTicks_ / (SYSCLOCK_ARM11 / 1000)), (int)(outSlotTicks_ / (SYSCLOCK_ARM11 / 1000)),
                        (int)(outCopyTicks_ / (SYSCLOCK_ARM11 / 1000)), cardMs);
            outWaitTicks_ = outSlotTicks_ = outCopyTicks_ = 0;
            minReady_ = 99;
            demuxUs_ = vdecUs_ = adecUs_ = outTicks_ = 0, demuxN_ = vdecN_ = holdN_ = 0;
            diagFrom_ = osGetTime();
            diagAt_ = preroll_ ? 0 : diagFrom_ + 1000;
        }
        // Several sound packets a pass: one a pass (each pass also decodes a picture, ~30 a second) was fewer
        // than the 43 AAC packets a second of 44.1 kHz sound, so the sound drained while pictures decoded
        // back-to-back and playback stopped to rebuffer every few seconds.
        for (int k = 0; k < 8 && aIndex_ >= 0 && !aq_.empty() && freeWaveBufs() >= 2; ++k) {
            AVPacket* p = aq_.front();
            aq_.pop_front();
            queuedBytes_ -= p->size;
            u64 t0 = usNow();
            decodeAudio(p);
            adecUs_ += usNow() - t0;
            av_packet_free(&p);
            worked = true;
        }
        if (vq_.empty() && convSlot_) finishConversion(true);  // no next picture to wait for
        if (!vq_.empty()) {
            // room for the next picture: a slot neither ready, nor being converted, nor waiting for its right eye
            // (a right eye goes into its left eye's slot)
            bool slotFree = (convSlot_ && eyes_ && !convRight_) || (!convSlot_ && eyeSlot_);
            LightLock_Lock(&lock_);
            for (Slot& s : activeSlots())
                if (!s.ready && &s != convSlot_ && &s != eyeSlot_ && &s != heldSlot_) slotFree = true;
            LightLock_Unlock(&lock_);
            if (!slotFree && convSlot_) finishConversion(true);  // nothing to decode meanwhile: collect it now
            if (slotFree) {
                AVPacket* p = vq_.front();
                vq_.pop_front();
                queuedBytes_ -= p->size;
                u64 t0 = usNow();
                decodeVideo(p);
                vdecUs_ += usNow() - t0, ++vdecN_;
                av_packet_free(&p);
                worked = true;
            }
        }
        bool needMore = (aIndex_ >= 0 && aq_.empty()) || vq_.empty() || queuedBytes_ < 2 * 1024 * 1024 ||
                        (preroll_ && queuedSeconds() < prerollSecs_ * prerollScale_);
        // A read waits for the network when the data isn't there yet, and nothing gets decoded meanwhile (only
        // 3 frames are ready ahead): right after starting or a jump, while the download is only just ahead, that
        // stuttered. So while enough is queued, read only once the next stretch has arrived.
        bool stocked = vq_.size() >= 6 && queuedSeconds() >= 0.4 && (aIndex_ < 0 || aq_.size() >= 4);
        bool hold = !preroll_ && stocked && net_.wouldWait(32 * 1024);  // practically nothing downloaded yet
        if (hold) ++holdN_;
        // Up to 6 packets a pass while what's needed has already arrived: one a pass (each pass also decodes a
        // picture) read only as fast as pictures decode, and with the sound packets on top the queue ran dry when
        // decoding was the slow part (an Old 3DS in 3D: a rebuffer every minute or two).
        for (int k = 0; k < 6 && !demuxEof_ && needMore && queuedBytes_ < kMaxQueuedBytes && !hold; ++k) {
            if (k > 0 && net_.wouldWait(32 * 1024)) break;  // the rest isn't downloaded yet: decode meanwhile
            u64 t0 = usNow();
            if (!demuxOne()) demuxEof_ = true;
            demuxUs_ += usNow() - t0, ++demuxN_;
            worked = true;
            needMore = (aIndex_ >= 0 && aq_.empty()) || vq_.empty() || queuedBytes_ < 2 * 1024 * 1024 ||
                       (preroll_ && queuedSeconds() < prerollSecs_ * prerollScale_);
        }

        if (demuxEof_ && vq_.empty() && aq_.empty()) {
            if (!drained_) {
                if (vdec_) decodeVideoSw(nullptr), finishConversion(true);
                if (adec_) decodeAudio(nullptr);
                if (aIndex_ >= 0) {
                    if (stretch_.holding()) {  // (the stretcher's last piece too)
                        stretch_.drain();
                        if (!stretch_.out.empty()) stagePcm(stretch_.out.data(), (int)stretch_.out.size() / 2, stretch_.outPts, 1.0);
                        stretch_.out.clear();
                    }
                    submitPcm(true);
                }
                drained_ = true;
            }
            bool framesLeft = false;
            LightLock_Lock(&lock_);
            for (Slot& s : activeSlots())
                if (s.ready) framesLeft = true;
            LightLock_Unlock(&lock_);
            if (!framesLeft && (aIndex_ < 0 || queuedWaveBufs() == 0) && !preroll_) ended_ = true;
        }
        if (!worked) svcSleepThread(4000000LL);
    }
}
