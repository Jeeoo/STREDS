// Decides which Stremio stream results the 3DS client will offer.
// Rule: only direct HTTP(S) or torrent (magnet) streams tagged 360p/480p/720p are accepted, and
// only if their labels name no container other than MP4/MKV, no video codec
// other than H.264 and no audio codec other than AAC, AC3, E-AC3, MP3 or WAV.
// Unnamed container/codec is allowed (the player checks the file); unnamed
// audio can be refused with requireKnownAudio. Moflex (the 3DS's native video format) is
// accepted too, at any resolution up to 720p or none named.
#pragma once
#include <string>
#include <vector>

enum class StreamVerdict {
    Accept,
    NotDirectHttp,    // YouTube id, external website link, ... (not HTTP or torrent)
    NoResolution,     // no resolution tag found in the stream's labels
    WrongResolution,  // 1080p, 4K, 576p, ... or a mix that includes one of these
    NotMp4,           // WebM, WMV, ISO, ... named (MP4, MKV, AVI, TS and HLS are fine)
    NotH264,          // HEVC/x265, AV1, VP9, XviD, 10-bit, ... named
    WrongAudio,       // DTS, TrueHD, Opus, FLAC, ...
    UnknownAudio,     // audio not named (only when requireKnownAudio is on)
    NoSeeders,        // torrent whose label says 0 seeders
    VerdictCount
};

// requireKnownAudio (a setting): false accepts a stream whose labels name no
// audio codec (most don't); true requires AAC, AC3, E-AC3, MP3 or WAV to be named.

struct StreamLabels {
    std::string name, title, description, filename, url;
};

struct StreamFormat {
    int resolution = 0;     // 0 when none is named (moflex, HLS, direct links: the app checks those)
    std::string container;  // "MP4", "MKV", "AVI", "TS", "HLS", "MOFLEX" or "" when the labels don't say
    std::string audio;  // "AAC", "MP3", "WAV" or "" when the labels don't say
    bool h264 = false;  // the labels name H.264 (x264 / h264 / AVC); else the file's header is read first
};

// Every vertical resolution mentioned in the text ("720p", "1280x720", "4K" -> 2160).
std::vector<int> findResolutions(const std::string& text);

StreamVerdict judgeStream(const StreamLabels& s, bool requireKnownAudio, StreamFormat* formatOut = nullptr);

const char* verdictName(StreamVerdict v);
