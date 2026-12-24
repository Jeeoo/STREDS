#include "streamfilter.h"

#include <cctype>
#include <cstring>
#include <initializer_list>

static bool isAlnum(char c) { return std::isalnum((unsigned char)c) != 0; }

static bool startsWithAt(const std::string& s, size_t i, const char* word) {
    for (size_t k = 0; word[k]; ++k)
        if (i + k >= s.size() || s[i + k] != word[k]) return false;
    return true;
}

std::vector<int> findResolutions(const std::string& raw) {
    std::string t;
    t.reserve(raw.size());
    for (char c : raw) t += (char)std::tolower((unsigned char)c);

    std::vector<int> found;
    auto add = [&](int r) {
        for (int x : found)
            if (x == r) return;
        found.push_back(r);
    };

    for (size_t i = 0; i < t.size(); ++i) {
        bool boundaryBefore = (i == 0) || !isAlnum(t[i - 1]);

        // Word tags: 4k / uhd / 2160 handled below; "4k" and "uhd" here.
        if (boundaryBefore && (startsWithAt(t, i, "4k") || startsWithAt(t, i, "uhd"))) {
            size_t len = t[i] == '4' ? 2 : 3;
            if (i + len >= t.size() || !isAlnum(t[i + len])) add(2160);
        }

        if (!std::isdigit((unsigned char)t[i]) || !boundaryBefore) continue;

        size_t j = i;
        int a = 0;
        while (j < t.size() && std::isdigit((unsigned char)t[j]) && j - i < 5) a = a * 10 + (t[j++] - '0');
        size_t digits = j - i;
        if (digits < 3 || digits > 4) { i = j; continue; }

        // "720p" / "720i"
        if (j < t.size() && (t[j] == 'p' || t[j] == 'i') && (j + 1 >= t.size() || !isAlnum(t[j + 1]))) {
            add(a);
            i = j;
            continue;
        }
        // "1280x720"
        if (j < t.size() && t[j] == 'x') {
            size_t k = j + 1;
            int b = 0;
            while (k < t.size() && std::isdigit((unsigned char)t[k]) && k - j <= 5) b = b * 10 + (t[k++] - '0');
            size_t bd = k - (j + 1);
            if (bd >= 3 && bd <= 4 && (k >= t.size() || !isAlnum(t[k]))) add(b);
            i = k;
            continue;
        }
        i = j;
    }
    return found;
}

// Lower-case words of the labels. Codec spellings that contain separators
// ("H.264", "H 265", "DD+", "E-AC3") are joined first so they become one word.
static std::vector<std::string> words(const std::string& raw) {
    std::string t;
    for (char c : raw) t += (char)std::tolower((unsigned char)c);

    static const char* joins[][2] = {
        {"h.264", "h264"}, {"h 264", "h264"}, {"h-264", "h264"}, {"h.265", "h265"}, {"h 265", "h265"},
        {"h-265", "h265"}, {"dd+", "ddp"},    {"e-ac3", "eac3"}, {"e-ac-3", "eac3"}, {"ac-3", "ac3"},
        {"10-bit", "10bit"}, {"10 bit", "10bit"}, {"true-hd", "truehd"}, {"he-aac", "aac"},
    };
    for (auto& j : joins) {
        size_t len = strlen(j[0]);
        for (size_t pos = t.find(j[0]); pos != std::string::npos; pos = t.find(j[0], pos + 1))
            t.replace(pos, len, j[1]);
    }

    std::vector<std::string> out;
    std::string cur;
    for (char c : t) {
        if (isAlnum(c)) cur += c;
        else if (!cur.empty()) { out.push_back(cur); cur.clear(); }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// "aac", "aac2", "ddp5", ... : the word is `base` optionally followed by digits.
static bool isCodecWord(const std::string& w, const char* base) {
    size_t n = strlen(base);
    if (w.compare(0, n, base) != 0) return false;
    for (size_t i = n; i < w.size(); ++i)
        if (!std::isdigit((unsigned char)w[i])) return false;
    return true;
}

static bool anyOf(const std::string& w, std::initializer_list<const char*> bases) {
    for (const char* b : bases)
        if (isCodecWord(w, b)) return true;
    return false;
}

// File extension at the end of a URL path or file name ("" if none).
static std::string extensionOf(std::string path) {
    path = path.substr(0, path.find_first_of("?#"));
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos) path = path.substr(slash + 1);
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || path.size() - dot > 6) return "";
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) {
        if (!isAlnum(c)) return "";  // "YTS.MX]", "x264-GRP": not an extension
        c = (char)std::tolower((unsigned char)c);
    }
    return ext;
}

StreamVerdict judgeStream(const StreamLabels& s, bool requireKnownAudio, StreamFormat* formatOut) {
    StreamFormat fmt;
    if (formatOut) *formatOut = fmt;

    bool http = s.url.compare(0, 7, "http://") == 0 || s.url.compare(0, 8, "https://") == 0;
    bool magnet = s.url.compare(0, 7, "magnet:") == 0;  // torrent, streamed from peers
    if (!http && !magnet) return StreamVerdict::NotDirectHttp;

    const std::string labels = s.name + "\n" + s.title + "\n" + s.description + "\n" + s.filename;
    std::vector<std::string> w = words(labels);
    std::vector<int> res = findResolutions(labels);

    // Moflex: the 3DS's native format (Mobiclip video + 3DS audio), so the
    // H.264/MP3 rules don't apply. Usually 400x240 and often untagged: any
    // resolution up to 720p, or none, is fine.
    bool moflex = extensionOf(s.url) == "moflex" || extensionOf(s.filename) == "moflex";
    for (const std::string& x : w)
        if (x == "moflex") moflex = true;
    if (moflex) {
        for (int r : res) {
            if (r > 720) return StreamVerdict::WrongResolution;
            if (r > fmt.resolution) fmt.resolution = r;
        }
        fmt.container = "MOFLEX";
        if (formatOut) *formatOut = fmt;
        return StreamVerdict::Accept;
    }

    // HLS (.m3u8): the player picks the version this console plays from the playlist itself, so the labels'
    // resolution doesn't matter (the app checks what it gets: resolution 0 = "check it").
    bool hlsLink = false;
    for (const std::string& ext : {extensionOf(s.url), extensionOf(s.filename)})
        if (ext == "m3u8") hlsLink = true;
    for (const std::string& x : w)
        if (x == "m3u8" || x == "hls") hlsLink = true;
    if (hlsLink && http) {
        fmt.container = "HLS";
        if (formatOut) *formatOut = fmt;
        return StreamVerdict::Accept;
    }

    // Resolution: 360p, 480p or 720p only. None named: direct links are checked by the app (resolution 0);
    // torrents can't be checked before downloading, so they need one.
    if (res.empty() && !http) return StreamVerdict::NoResolution;
    for (int r : res) {
        if (r != 360 && r != 480 && r != 720) return StreamVerdict::WrongResolution;
        if (r > fmt.resolution) fmt.resolution = r;
    }

    // Container: a stream that names another container (file extension or
    // label) is rejected. Most labels name none: those are allowed, and the
    // player checks the actual file when it opens.
    std::string container;
    for (const std::string& ext : {extensionOf(s.url), extensionOf(s.filename)}) {
        if (ext == "mp4" || ext == "m4v") { if (container.empty()) container = "MP4"; }
        else if (ext == "mkv") { if (container.empty()) container = "MKV"; }
        else if (ext == "avi") { if (container.empty()) container = "AVI"; }  // H.264 inside plays; XviD/DivX is caught below
        else if (ext == "ts") { if (container.empty()) container = "TS"; }
        else if (ext == "webm" || ext == "m2ts" || ext == "wmv" ||
                 ext == "flv" || ext == "mov" || ext == "iso" || ext == "rar" || ext == "zip" || ext == "mpg" ||
                 ext == "mpeg" || ext == "vob" || ext == "rmvb")
            return StreamVerdict::NotMp4;
    }
    for (const std::string& x : w) {
        if (x == "mp4") { if (container.empty()) container = "MP4"; }
        else if (x == "mkv") { if (container.empty()) container = "MKV"; }
        else if (x == "avi") { if (container.empty()) container = "AVI"; }
        else if (x == "webm" || x == "m2ts" || x == "wmv" || x == "flv" ||
                 x == "iso" || x == "rmvb")
            return StreamVerdict::NotMp4;
    }

    // Video: any other codec or a 10-bit profile named rejects the stream.
    // H.264 named or nothing named is allowed (nothing named: the app reads the file's header first).
    for (const std::string& x : w)
        if (x == "x264" || x == "h264" || x == "avc") fmt.h264 = true;
    for (const std::string& x : w) {
        if (x == "x265" || x == "h265" || x == "hevc" || x == "av1" || x == "vp9" || x == "vp8" ||
            x == "xvid" || x == "divx" || x == "mpeg2" || x == "10bit" || x == "hi10p" || x == "hi10")
            return StreamVerdict::NotH264;
    }

    // Audio: AAC, AC3 (DD), E-AC3 (DD+/DDP), MP3 or WAV; any other named codec
    // rejects the stream. "Atmos" alone is fine: streaming Atmos is E-AC3, and
    // TrueHD Atmos is caught by "truehd".
    bool aac = false, ac3 = false, eac3 = false, mp3 = false, wav = false;
    for (const std::string& x : w) {
        if (isCodecWord(x, "aac")) aac = true;
        else if (anyOf(x, {"eac3", "ddp"})) eac3 = true;
        else if (anyOf(x, {"ac3", "dd"})) ac3 = true;
        else if (x == "mp3") mp3 = true;
        else if (x == "wav") wav = true;
        else if (anyOf(x, {"dts", "truehd", "opus", "flac", "vorbis", "pcm", "lpcm"}))
            return StreamVerdict::WrongAudio;
    }
    if (eac3) fmt.audio = "E-AC3";
    else if (ac3) fmt.audio = "AC3";
    else if (aac) fmt.audio = "AAC";
    else if (mp3) fmt.audio = "MP3";
    else if (wav) fmt.audio = "WAV";
    else if (requireKnownAudio) return StreamVerdict::UnknownAudio;

    fmt.container = container;
    if (formatOut) *formatOut = fmt;
    return StreamVerdict::Accept;
}

const char* verdictName(StreamVerdict v) {
    switch (v) {
        case StreamVerdict::Accept: return "accepted";
        case StreamVerdict::NotDirectHttp: return "external link (YouTube, website...)";
        case StreamVerdict::NoResolution: return "resolution unknown";
        case StreamVerdict::WrongResolution: return "not 360p/480p/720p";
        case StreamVerdict::NotMp4: return "other container (WebM, WMV, ISO...)";
        case StreamVerdict::NotH264: return "other video codec (HEVC/x265, AV1, 10-bit...)";
        case StreamVerdict::WrongAudio: return "audio not AAC/AC3/E-AC3/MP3/WAV";
        case StreamVerdict::UnknownAudio: return "audio unknown";
        case StreamVerdict::NoSeeders: return "torrent with no seeders";
        case StreamVerdict::VerdictCount: break;
    }
    return "?";
}
