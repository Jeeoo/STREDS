// YouTube on the 3DS itself, without the PC helper: asks YouTube's InnerTube "player" API the way its apps do (the
// requests FourthTube, a 3DS YouTube app, makes), which answers with direct video links (no signature to decode).
// The 3DS plays the H.264 ones up to 480p (360p on an Old 3DS), decoded in software: the separate picture files with
// the AAC sound file next to them, or itag 18 (360p, picture and sound in one file).
#pragma once
#include <string>
#include <vector>

namespace youtube {

struct Format {
    int height = 0, width = 0, fps = 30;
    int itag = 0;
    bool h264 = false;   // avc1: the 3DS can decode it
    bool muxed = false;  // picture and sound in one file
    std::string url;
};

struct Caption {
    std::string lang;     // ISO 639-2 ("eng"), as the subtitle settings
    std::string name;     // "English (auto-generated)"
    std::string url;      // WebVTT
};

struct AudioTrack {
    std::string id;       // YouTube's ("en.4")
    std::string lang;     // ISO 639-2
    std::string name;     // "English original"
    std::string url;      // AAC
    bool isDefault = false;
};

struct Video {
    std::string id, title, error;
    double duration = 0;
    std::vector<Format> video;  // highest first
    std::string audioUrl;       // AAC sound for the separate picture files ("" if none): the default track's
    std::vector<AudioTrack> audio;   // a video dubbed in several languages: one each (else empty)
    std::vector<Caption> captions;   // YouTube's subtitles (the uploader's, then auto-generated)
    bool limited = false;            // its separate files answer only the first ~2 MB (all but VISIONOS's)
    std::string hlsUrl;         // live videos
    bool live = false;
};

// The version a picture of this size belongs to: 360 for 640x360 and for a wide film's 640x266. (Until only the
// lines counted: "360p" of a wide film was YouTube's 480p, 854x356, a third more work for the 3DS than 640x360.)
int versionLines(int width, int height);

// The 3DS decodes this version itself, in software: H.264 at 30 pictures a second, up to 480p (Old 3DS 360p).
bool playsHere(const Format& f, bool oldConsole);

// One request (plus a small one, cached, the first time; a second if the first gave nothing playable). Answers
// are kept 30 minutes, so listing a video's sources and then playing one asks YouTube once. Blocking.
bool fetch(const std::string& id, Video& out);

// Source address the player resolves at play time (YouTube's links expire after some hours):
// "yt:<id>:<height>" (height 0 = live; negative: the best this console plays itself up to -height).
// A height for sourceUrl: what an Old 3DS downloads for offline (a file can't step down when it's too heavy): up to 240p,
// or the combined 360p file where YouTube's 240p can't be read to the end.
constexpr int kOldAuto = -241;
std::string sourceUrl(const std::string& id, int height);
bool isSource(const std::string& url);
// Picks the links for a "yt:" source: picture (or both) and, for separate files, the sound. Blocking.
bool resolve(const std::string& source, std::string& videoUrl, std::string& audioUrl, std::string& err);
// Links for a YouTube video at the best height up to maxHeight that the 3DS plays itself.
// The video's subtitles (the iOS app's answer: the only one listing them; asked apart, kept 30 minutes). Blocking.
bool captions(const std::string& id, std::vector<Caption>& out);
// The audio track the next resolve() picks ("" = the video's default; else an AudioTrack::id, or a language
// "eng" that picks that language's track when the video has one).
void setAudioChoice(const std::string& idOrLang);
// "en" / "pt-BR" / "zh-Hant" -> the settings' ISO 639-2 ("eng" / "pob" / "zht"); unknown: as given.
std::string langCode(const std::string& youtubeLang);
// The next lower version of a video the 3DS plays itself, below height: 0 = none, -1 = not known (no kept answer).
int nextBelow(const std::string& id, int height);
bool resolveBest(const std::string& id, int maxHeight, std::string& videoUrl, std::string& audioUrl, std::string& err);
// A link resolve() gave out that now answers HTTP 403 (mid-video): the same file's link from a new answer, or "".
// Blocking (the network thread asks) until quit; asked one at a time.
std::string freshLink(const std::string& oldUrl, const volatile bool& quit);
bool busy();  // a freshLink request nobody waits for is still running (quitting: the network stays up)

}  // namespace youtube
