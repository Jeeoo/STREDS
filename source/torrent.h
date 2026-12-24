// Streams one file of a torrent, straight to the player, on the 3DS itself.
//
// - Peers come from the trackers in the magnet link, a few public trackers,
//   the DHT network and peer exchange.
// - The torrent's file list comes from peers (magnet links don't carry it).
// - Pieces are fetched in playback order: the piece being read first, then a
//   window ahead of it. Every piece is checked against its SHA-1 hash.
// - Pieces are kept in RAM only (a few dozen MB); seeking back past what is
//   kept downloads again. Kept pieces are shared with peers that ask.
#pragma once
#include <3ds.h>

#include <cstdint>
#include <string>
#include <vector>

namespace torrent {

// Builds the link the app stores for a torrent stream:
// magnet:?xt=urn:btih:<hex>&so=<fileIdx>&tr=<tracker>...
std::string makeMagnet(const std::string& infoHashHex, int fileIdx, const std::vector<std::string>& trackers,
                       const std::string& name);
bool isMagnet(const std::string& url);

}  // namespace torrent

class TorrentStream {
public:
    TorrentStream();
    ~TorrentStream();

    // Finds peers, gets the torrent's file list and picks the video file.
    // Blocks until ready, failure, or *cancel turning true.
    bool open(const std::string& magnet, std::string& err, const volatile bool* cancel);
    void close();

    // Same contract as NetStream.
    int read(uint8_t* buf, int size);
    int64_t seek(int64_t pos);
    int64_t size() const { return size_; }
    int64_t position() const { return pos_; }
    void abort();
    bool waiting() const { return waiting_; }
    int bufferedAheadKB();
    std::string error();
    // One line for the screen: "Torrent: 9 peers, 640 KB/s".
    std::string status();

    struct Impl;

private:
    Impl* d_ = nullptr;
    LightLock life_;  // status() may run on another thread while d_ goes away
    int64_t size_ = 0;
    volatile int64_t pos_ = 0;
    volatile bool waiting_ = false;
};
