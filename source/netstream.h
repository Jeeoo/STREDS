// Random-access file reader for playback.
// HTTP(S): a background thread downloads fixed-size blocks ahead of the read
// position with HTTP Range requests, so the demuxer can read and seek freely.
// magnet: links are handed to TorrentStream (same behavior, from peers).
#pragma once
#include <algorithm>
#include <3ds.h>

#include <cstdint>
#include <cstdio>
#include <string>

#include "hls.h"
#include "torrent.h"

// YouTube's video links go through the PC helper while it's found ("http://<PC>:11477", "" = straight from YouTube):
// the PC downloads and starts a stalled connection again within seconds.
void setVideoRelay(const std::string& base);

class NetStream {
public:
    NetStream();
    ~NetStream();

    // Resolves redirects and the file size. Blocking; a torrent stops early
    // when *cancel turns true.
    // live: a stream with no size or seeking (the PC helper's converted video),
    // read in order through a ring buffer; small jumps back are allowed.
    bool open(const std::string& url, std::string& err, const volatile bool* cancel = nullptr, bool live = false);
    void close();

    // Blocking read at the current position. Returns bytes read, 0 at end of
    // file, -1 on error or abort().
    int read(uint8_t* buf, int size);
    int64_t seek(int64_t pos);  // absolute position; returns it, or -1
    int64_t size() const { return torrentOpen_ ? torrent_.size() : live_ ? -1 : size_; }
    bool isFile() const { return file_ != nullptr; }
    int64_t position() const { return torrentOpen_ ? torrent_.position() : pos_; }

    // Unblocks a waiting read() (used when playback is stopped).
    void abort();
    bool waiting() const { return torrentOpen_ ? torrent_.waiting() : waiting_; }  // a read is waiting for data
    int bufferedAheadKB();                      // contiguous downloaded data after pos
    // Would reading `bytes` from the current position wait for the network? (Never near the end of the file.)
    bool wouldWait(int bytes);
    std::string error();
    std::string status();  // torrent progress line, "" for HTTP

    // Before open(): a small buffer (a separate sound file next to the picture).
    void setSmall(bool small) { small_ = small; }
    // While open: gives back pieces of the buffer that aren't in use, down to 4 (the decoder has no room). How many.
    int giveRoom();
    // Before open(): HLS streams play the version up to this height (H.264).
    void setMaxHeight(int h) { maxHeight_ = h; }
    // HLS (.m3u8): read as one stream of its pieces, in order (size() is -1).
    bool isHls() const { return hls_; }
    double hlsDuration() const { return hls_ && playlist_.ended ? playlist_.total : 0; }  // 0: live
    int hlsHeight() const { return hlsHeight_; }
    std::string hlsAudioUrl() const { return hlsAudio_; }  // separate sound playlist, or ""
    // Whole HLS videos: continue from the piece holding `seconds` (drops what was read ahead). Returns where that
    // piece starts, or -1.
    double hlsSeek(double seconds);

private:
    struct Slot {
        int64_t block = -1;
        int len = 0;
        bool ready = false;
        uint64_t lastUse = 0;
        uint8_t* data = nullptr;
    };

    static void threadMain(void* arg);
    void run();
    static void liveMain(void* arg);
    void liveRun();
    static size_t liveWrite(char* data, size_t size, size_t nmemb, void* user);
    int liveRead(uint8_t* buf, int size);

    static const int kRing = 4 * 1024 * 1024;
    int ringSize_ = kRing;   // (allocRing: smaller when memory is short)
    int ring() const { return ringSize_; }
    bool allocRing();
    bool small_ = false;
    int maxHeight_ = 720;
    bool openHls(const std::string& url, std::string& err);
    static void hlsMain(void* arg);
    void hlsRun();
    bool hls_ = false;
    hls::Playlist playlist_;
    std::string mediaUrl_, hlsAudio_;
    int hlsHeight_ = 0;
    volatile int hlsGen_ = 0, writerGen_ = 0, hlsSeekIdx_ = 0;
    int64_t segWritten_ = 0;
    static const int kKeepBehind = 512 * 1024;
    bool live_ = false;
    volatile bool liveDone_ = false;
    u64 liveStart_ = 0;          // when the live stream (the PC helper's) was asked for: no data at all for long = fail
    void* liveCurl_ = nullptr;   // its transfer (the answer's status, to keep an error's text out of the picture)
    bool liveChecked_ = false;   // its status looked at (first data)
    uint8_t* ring_ = nullptr;
    int64_t writeOff_ = 0;
    bool fetch(Slot& slot, int64_t block);
    Slot* findReady(int64_t block);
    Slot* pickVictim(int64_t want);

    static const int kBlockSize = 512 * 1024;
    static const int kSlots = 12;      // 6 MB cache
    static const int kAhead = 8;       // blocks to prefetch past the read position
    int slotCount_ = kSlots;  // (open: fewer when memory is short, 4 at least)
    int slots() const { return slotCount_; }
    int ahead() const { return small_ ? 2 : std::min(kAhead, slotCount_ - 3); }

    std::string url_;
    std::string origUrl_;  // as open() was given it (a YouTube link: youtube::freshLink on HTTP 403)
    int refreshed_ = 0;        // new links in a row (0 again once one has worked for a minute)
    u64 refreshedAt_ = 0;
    int64_t size_ = 0;
    bool rangeParam_ = false;  // pieces asked for with "&range=a-b" in the address (YouTube's servers)
    volatile int64_t pos_ = 0;
    volatile bool quit_ = false, aborted_ = false, failed_ = false, waiting_ = false;
    std::string error_;
    uint64_t useCounter_ = 0;
    Slot slots_[kSlots];
    LightLock lock_;
    CondVar cond_;
    Thread thread_ = nullptr;
    void* curl_ = nullptr;
    volatile int64_t fetching_ = -1;   // block the thread is downloading
    TorrentStream torrent_;
    FILE* file_ = nullptr;  // a file on the SD card ("sdmc:/..."): offline videos
    volatile bool torrentActive_ = false;  // open() is working on a torrent
    volatile bool torrentOpen_ = false;    // reads go to torrent_
};
