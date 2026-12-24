// HLS (.m3u8) playlists: which version of a stream to play, and its list of pieces.
#pragma once
#include <string>
#include <vector>

namespace hls {

struct Segment {
    std::string url;
    double start = 0, duration = 0;  // seconds from the playlist's first piece
    long long seq = 0;               // media sequence number
};

struct Playlist {
    std::vector<Segment> segments;
    std::string initUrl;      // fMP4 streams: the header piece (EXT-X-MAP)
    bool ended = false;       // EXT-X-ENDLIST: a whole video (else live, refreshed)
    bool encrypted = false;   // EXT-X-KEY other than NONE (not supported)
    double target = 6;        // EXT-X-TARGETDURATION
    double total = 0;         // seconds (whole videos)
};

struct Variant {
    std::string url, audioUrl;  // audioUrl: a separate sound playlist (EXT-X-MEDIA TYPE=AUDIO), or ""
    int width = 0, height = 0;
    long bandwidth = 0;
    std::string codecs;
};

bool looksLikeUrl(const std::string& url);           // ".m3u8" in the path
bool isPlaylist(const std::string& text);            // starts with #EXTM3U
bool isMaster(const std::string& text);              // lists versions (EXT-X-STREAM-INF)
std::string resolveUrl(const std::string& base, const std::string& ref);

// The version the 3DS plays best: H.264 (or codecs unknown) up to maxHeight, the highest such; else the lowest.
bool pickVariant(const std::string& text, const std::string& baseUrl, int maxHeight, Variant& out);
bool parseMedia(const std::string& text, const std::string& baseUrl, Playlist& out);

// Downloads a playlist (follows redirects); finalUrl = where it ended up (base for relative links).
bool fetchText(const std::string& url, std::string& text, std::string& finalUrl, std::string& err);

// The media playlist for an HLS address (master or not): variant picked for maxHeight. Blocking.
bool open(const std::string& url, int maxHeight, Variant& variant, Playlist& media, std::string& mediaUrl, std::string& err);

}  // namespace hls
