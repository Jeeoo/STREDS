#include "youtube.h"

#include <3ds.h>

#include <algorithm>
#include <cstdlib>
#include <memory>

#include "http.h"
#include "json.h"
#include "applog.h"
#include "ytapi.h"
#include "ytkeys.h"

namespace youtube {

namespace {

// YouTube's own public key for its InnerTube API (the one its apps use): ytkeys.
std::string playerUrl() { return "https://m.youtube.com/youtubei/v1/player?key=" + ytkeys::key() + "&prettyPrint=false"; }

LightLock s_lock;
bool s_lockInit = false;
std::string s_visitor;
u64 s_visitorAt = 0;

void lock() {
    if (!s_lockInit) LightLock_Init(&s_lock), s_lockInit = true;  // (first use is from one thread at start-up)
    LightLock_Lock(&s_lock);
}

// YouTube's visitor id: the phone-app request is turned down more often without one. Kept for 6 hours.
std::string visitorData() {
    lock();
    std::string v = s_visitor;
    bool fresh = !v.empty() && osGetTime() - s_visitorAt < 6ull * 3600 * 1000;
    LightLock_Unlock(&s_lock);
    if (fresh) return v;
    http::Response r = http::request("https://www.youtube.com/sw.js_data", nullptr,
                                     {"Origin: https://www.youtube.com", "Referer: https://www.youtube.com/"});
    if (!r.ok) return v;
    std::string body = r.body;
    if (body.compare(0, 5, ")]}'\n") == 0) body.erase(0, 5);
    Json j;
    if (!Json::parse(body, j)) return v;
    v = j[(size_t)0][2][(size_t)0][(size_t)0][13].str();
    lock();
    if (v.empty()) {
        v = s_visitor;
        LightLock_Unlock(&s_lock);
        return v;
    }
    s_visitor = v;
    s_visitorAt = osGetTime();
    LightLock_Unlock(&s_lock);
    return v;
}

void forgetVisitor() {
    lock();
    s_visitor.clear();
    s_visitorAt = 0;
    LightLock_Unlock(&s_lock);
}

bool plainId(const std::string& id) {
    if (id.empty() || id.size() > 32) return false;
    for (char c : id)
        if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
    return true;
}

}  // namespace

// The player request as one of YouTube's apps sends it (FourthTube's requests; their links need no signature work).
// 1 VISIONOS (first): its separate picture and sound files read through to the end. 2 ANDROID (with an iPhone's
// details): its separate files answer only the first 1-3 MB (HTTP 403 past that, measured); its 360p file with
// picture and sound in one reads through (some videos VISIONOS turns down play so). 0 IOS: lists the subtitles and a
// dubbed video's languages, but its separate files stop at ~1.8 MB too (measured from the PC and on the console:
// Shorts died with HTTP 403 when they looped), and it has no combined file: the last resort for playing; captions()
// asks it for the subtitles. 3 ANDROID_VR signed in (its files stop at ~2.3 MB).
static const char* kClientNames[] = {"IOS", "VISIONOS", "ANDROID", "ANDROID_VR (signed in)"};
// visitor: 0 the kept visitor id, 2 none. bearer: signed in, asked as the account's VR app (which = 3).
static bool fetchAs(const std::string& id, int which, Video& out, int visitor = 0, const std::string& bearer = "") {
    out = Video();
    out.id = id;
    if (!plainId(id)) { out.error = "not a YouTube video id"; return false; }
    std::string client =
        which == 0 ? "\"clientName\":\"IOS\",\"clientVersion\":\"20.10.4\",\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\","
                     "\"osName\":\"iPhone\",\"userAgent\":\"com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)\","
                     "\"osVersion\":\"18.3.2.22D82\""
        : which == 1 ? "\"clientName\":\"VISIONOS\",\"clientVersion\":\"0.1\",\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\","
                       "\"osName\":\"iPhone\",\"userAgent\":\"com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)\","
                       "\"osVersion\":\"2.2.22N842\""
        : which == 3 ? "\"clientName\":\"ANDROID_VR\",\"clientVersion\":\"1.65.10\",\"deviceMake\":\"Oculus\",\"deviceModel\":\"Quest 3\","
                       "\"osName\":\"Android\",\"osVersion\":\"14\",\"androidSdkVersion\":\"34\","
                       "\"userAgent\":\"com.google.android.apps.youtube.vr.oculus/1.65.10 (Linux; U; Android 14) gzip\""
        : "\"clientName\":\"ANDROID\",\"clientVersion\":\"20.10.38\",\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone9,1\","
          "\"osName\":\"iPhone\",\"userAgent\":\"com.google.ios.youtube/19.01.1 (iPhone9,1; U; CPU iOS 15_0_0 like Mac OS X;)\","
          "\"osVersion\":\"15.0.0.19A346\"";
    std::string body = "{\"videoId\":" + Json::quote(id) + ",\"context\":{\"client\":{\"hl\":\"en\",\"gl\":\"US\"," + client +
                       (visitor == 2 ? std::string() : ",\"visitorData\":" + Json::quote(visitorData())) +
                       "}},\"contentCheckOk\":true,\"racyCheckOk\":true,"
                       "\"playbackContext\":{\"contentPlaybackContext\":{\"signatureTimestamp\":\"0\"}}}";
    u64 t0 = osGetTime();
    std::vector<std::string> headers;
    if (!bearer.empty()) headers.push_back("Authorization: Bearer " + bearer);
    if (bearer.empty() && !ytkeys::ready()) { out.error = "YouTube's keys aren't downloaded yet"; return false; }
    http::Response r = http::request(bearer.empty() ? playerUrl() : "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
                                     &body, headers);
    out.limited = which != 1;
    applog::log("youtube: %s asked as %s%s in %llu ms", id.c_str(), kClientNames[which],
                visitor == 2 ? " (no visitor id)" : "", osGetTime() - t0);
    if (!r.ok) applog::log("youtube: turned down: %s", r.error.c_str());
    if (!r.ok) { out.error = "YouTube: " + r.error; return false; }
    Json j;
    if (!Json::parse(r.body, j)) { out.error = "YouTube sent something unreadable"; return false; }
    const Json& ps = j["playabilityStatus"];
    const Json& vd = j["videoDetails"];
    out.title = vd["title"].str();
    out.duration = atof(vd["lengthSeconds"].str("0").c_str());
    out.live = vd["isLive"].boolean();
    const Json& sd = j["streamingData"];
    out.hlsUrl = sd["hlsManifestUrl"].str();
    if (ps["status"].str() != "OK" && out.hlsUrl.empty()) {
        out.error = "YouTube: " + ps["reason"].str(ps["status"].str("no video"));
        applog::log("youtube: turned down: %s", out.error.c_str());
        return false;
    }
    // subtitles: the uploader's first, then the auto-generated ones
    const Json& caps = j["captions"]["playerCaptionsTracklistRenderer"]["captionTracks"];
    for (int pass = 0; pass < 2; ++pass)
        for (size_t i = 0; i < caps.size(); ++i) {
            const Json& c = caps[i];
            bool asr = c["kind"].str() == "asr";
            if (asr != (pass == 1) || c["baseUrl"].str().empty()) continue;
            Caption cap;
            cap.lang = langCode(c["languageCode"].str());
            const Json& nm = c["name"];
            cap.name = nm["simpleText"].str();
            for (size_t k = 0; cap.name.empty() && k < nm["runs"].size(); ++k) cap.name += nm["runs"][k]["text"].str();
            if (cap.name.empty()) cap.name = c["languageCode"].str();
            std::string u = c["baseUrl"].str();
            size_t f = u.find("&fmt=");
            if (f != std::string::npos) u.erase(f, u.find('&', f + 1) == std::string::npos ? std::string::npos : u.find('&', f + 1) - f);
            cap.url = u + "&fmt=vtt";
            out.captions.push_back(cap);
        }
    int audioItag = 0;
    auto take = [&](const Json& list, bool muxed) {
        for (size_t i = 0; i < list.size(); ++i) {
            const Json& f = list[i];
            std::string url = f["url"].str(), mime = f["mimeType"].str();
            if (url.empty() || f["type"].str() == "FORMAT_STREAM_TYPE_OTF") continue;
            int itag = (int)f["itag"].num();
            if (mime.compare(0, 6, "audio/") == 0) {
                if (mime.find("mp4a") == std::string::npos) continue;
                const Json& at = f["audioTrack"];
                if (at.isObject() && !at["id"].str().empty()) {  // a dubbed video: one per language (140 first)
                    AudioTrack* t = nullptr;
                    for (AudioTrack& a : out.audio)
                        if (a.id == at["id"].str()) t = &a;
                    if (!t) {
                        out.audio.push_back(AudioTrack());
                        t = &out.audio.back();
                        t->id = at["id"].str();
                        std::string code = t->id.substr(0, t->id.find('.'));
                        t->lang = langCode(code);
                        t->name = at["displayName"].str(code);
                        t->isDefault = at["audioIsDefault"].boolean();
                    } else if (itag != 140) {
                        continue;
                    }
                    t->url = url;
                    if (!t->isDefault) continue;
                }
                // AAC: 140 (128 kbit/s) first, else the first AAC one
                if (out.audioUrl.empty() || (itag == 140 && audioItag != 140)) out.audioUrl = url, audioItag = itag;
                continue;
            }
            if (mime.compare(0, 6, "video/") != 0) continue;
            Format v;
            v.width = (int)f["width"].num();
            v.height = versionLines(v.width, (int)f["height"].num());
            v.fps = (int)f["fps"].num(30);
            v.itag = itag;
            v.h264 = mime.find("avc1") != std::string::npos;
            v.muxed = muxed;
            v.url = url;
            if (v.height > 0) out.video.push_back(v);
        }
    };
    take(sd["formats"], true);
    take(sd["adaptiveFormats"], false);
    if (out.audioUrl.empty() && !out.audio.empty()) out.audioUrl = out.audio[0].url;  // (none marked the default)
    if (out.audio.size() == 1 || out.limited) out.audio.clear();  // (one language, or its files stop early: no choice)
    // Highest first; at one height: what the 3DS plays first (H.264, then one file over two).
    std::stable_sort(out.video.begin(), out.video.end(), [](const Format& a, const Format& b) {
        if (a.height != b.height) return a.height > b.height;
        if (a.h264 != b.h264) return a.h264;
        return a.muxed && !b.muxed;
    });
    if (out.video.empty() && out.hlsUrl.empty()) { out.error = "YouTube gave no video links"; return false; }
    return true;
}

namespace {
struct Cached {
    Video v;
    u64 at = 0;
    u64 keepMs = 30ull * 60 * 1000;  // (its links last about 6 hours)
};
std::vector<Cached> s_cache;  // (s_lock) the last few answers: listing the sources and playing one ask once
}  // namespace

bool fetch(const std::string& id, Video& out) {
    lock();
    for (auto it = s_cache.begin(); it != s_cache.end(); ++it)
        if (it->v.id == id) {
            if (osGetTime() - it->at < it->keepMs) {
                out = it->v;
                LightLock_Unlock(&s_lock);
                return true;
            }
            s_cache.erase(it);
            break;
        }
    LightLock_Unlock(&s_lock);
    bool ok = false, first = true, whole = false;
    std::vector<Caption> caps;
    static const int order[] = {1, 2, 0};  // VISIONOS, ANDROID (its combined file), IOS (the first ~2 MB at least)
    for (int k = 0; k < 3; ++k) {  // the next app's answer when one gave nothing that plays through
        const int which = order[k];
        Video v;
        bool got = fetchAs(id, which, v);
        // About 1 in 6 of the visitor ids YouTube gives out is bad: VISIONOS answers HTTP 400 to it for every video,
        // for as long as it's kept (6 hours), and the other apps' files stop after a few MB: every video ended at
        // about 1 minute with HTTP 403. So: another id. The same, twice at most, for "Sign in to confirm you're not
        // a bot": that too is about the id (the next one played on the console), and the other apps were asked in
        // between, 16 s before a video started.
        auto doubted = [&v] { return v.error.find("not a bot") != std::string::npos; };
        for (int again = 0; which == 1 && !got && again < (doubted() ? 2 : 4) && (doubted() || v.error.find("HTTP 4") != std::string::npos); ++again) {
            applog::log("youtube: asking for another visitor id");
            forgetVisitor();
            got = fetchAs(id, which, v);
        }
        if (caps.empty()) caps = v.captions;
        bool usable = false;  // (separate files of an app whose files stop early don't count)
        for (const Format& f : v.video)
            usable = usable || (playsHere(f, applog::oldConsole()) && (f.muxed || (!v.limited && !v.audioUrl.empty())));
        if (which == 0 && !got) continue;
        if (got && (usable || !v.hlsUrl.empty())) {
            out = std::move(v);
            ok = whole = true;
            break;
        }
        if (first || (got && !ok)) out = std::move(v), ok = got;  // (else the first one's answer, for its error)
        first = false;
    }
    // "Sign in to confirm you're not a bot": YouTube doubts this console's visitor id (the PC, asking the same, got
    // the video: Old 3DS). Fresh ones (above), then none, then (signed in) as the account.
    for (int attempt = 0; !ok && out.error.find("bot") != std::string::npos && attempt < 2; ++attempt) {
        Video v;
        if (attempt == 0) {
            ok = fetchAs(id, 1, v, 2);
        } else {
            std::string token = ytapi::playerToken();
            if (token.empty()) break;
            ok = fetchAs(id, 3, v, 0, token);
        }
        if (caps.empty()) caps = v.captions;
        if (ok) out = std::move(v);
    }
    if (out.captions.empty()) out.captions = std::move(caps);
    if (ok && out.video.empty() && out.hlsUrl.empty()) ok = false, out.error = "YouTube gave no video links";
    if (!ok) return false;
    Cached c{out, osGetTime()};
    if (out.limited && !whole) {
        // (playing it again asks again; kept just long enough for one start, which looks twice: its links, then its
        // languages.)
        applog::log("youtube: %s: only links that stop after a few MB", id.c_str());
        c.keepMs = 15 * 1000;
    }
    lock();
    if (s_cache.size() >= 8) s_cache.erase(s_cache.begin());
    s_cache.push_back(std::move(c));
    LightLock_Unlock(&s_lock);
    return true;
}

bool captions(const std::string& id, std::vector<Caption>& out) {
    static std::vector<std::pair<std::string, std::pair<u64, std::vector<Caption>>>> kept;  // (s_lock)
    lock();
    for (auto& k : kept)
        if (k.first == id && osGetTime() - k.second.first < 30ull * 60 * 1000) {
            out = k.second.second;
            LightLock_Unlock(&s_lock);
            return true;
        }
    LightLock_Unlock(&s_lock);
    Video v;
    // An answer kept from playing it may have them already. Not fetch() itself: with nothing kept (a video played
    // through the PC helper) it asked YouTube as all three apps, ~6 s of the console's Wi-Fi while the video was
    // still loading (log). One request is enough for the subtitles.
    bool have = false;
    lock();
    for (const Cached& c : s_cache)
        if (c.v.id == id && osGetTime() - c.at < 30ull * 60 * 1000) v = c.v, have = true;
    LightLock_Unlock(&s_lock);
    if (have && !v.captions.empty()) {
        out = v.captions;
        return true;
    }
    v = Video();
    if (!fetchAs(id, 0, v) && v.captions.empty()) return false;
    out = v.captions;
    lock();
    if (kept.size() >= 8) kept.erase(kept.begin());
    kept.push_back({id, {osGetTime(), out}});
    LightLock_Unlock(&s_lock);
    return true;
}

int versionLines(int width, int height) { return width > height ? std::max(height, (width * 9 + 8) / 16) : height; }

bool playsHere(const Format& f, bool oldConsole) {
    if (!f.h264 || f.fps > 31) return false;
    // Software decoding (the hardware decoder showed YouTube's pictures out of order: a stutter back every few
    // pictures): the New 3DS manages 480p, the Old 3DS 360p.
    return f.height <= (oldConsole ? 360 : 480);
}

std::string sourceUrl(const std::string& id, int height) { return "yt:" + id + ":" + std::to_string(height); }

bool isSource(const std::string& url) { return url.compare(0, 3, "yt:") == 0; }

static std::string s_audioChoice;  // (s_lock) setAudioChoice's

void setAudioChoice(const std::string& idOrLang) {
    lock();
    s_audioChoice = idOrLang;
    LightLock_Unlock(&s_lock);
}

std::string langCode(const std::string& yl) {
    static const char* map[][2] = {
        {"en", "eng"}, {"es-419", "spn"}, {"es", "spa"}, {"fr", "fre"}, {"de", "ger"}, {"it", "ita"}, {"pt-BR", "pob"},
        {"pt", "por"}, {"ru", "rus"}, {"pl", "pol"}, {"tr", "tur"}, {"nl", "dut"}, {"sv", "swe"}, {"nb", "nor"},
        {"no", "nor"}, {"da", "dan"}, {"fi", "fin"}, {"el", "gre"}, {"iw", "heb"}, {"he", "heb"}, {"ar", "ara"},
        {"hi", "hin"}, {"ja", "jpn"}, {"ko", "kor"}, {"zh-Hant", "zht"}, {"zh-TW", "zht"}, {"zh", "chi"}, {"vi", "vie"},
        {"th", "tha"}, {"id", "ind"}, {"ms", "may"}, {"cs", "ces"}, {"hu", "hun"}, {"ro", "rum"}, {"bg", "bul"},
        {"hr", "hrv"}, {"sr", "srp"}, {"uk", "ukr"}};
    for (auto& m : map)  // whole code first ("pt-BR"), then its language ("pt")
        if (yl == m[0]) return m[1];
    std::string base = yl.substr(0, yl.find('-'));
    for (auto& m : map)
        if (base == m[0]) return m[1];
    return yl;
}

// The sound for separate picture files: the chosen track, else the video's default.
static std::string soundFor(const Video& v) {
    lock();
    std::string want = s_audioChoice;
    LightLock_Unlock(&s_lock);
    if (!want.empty()) {
        for (const AudioTrack& a : v.audio)
            if (a.id == want) return a.url;
        for (const AudioTrack& a : v.audio)  // a language: its original first ("en.4" is YouTube's original)
            if (a.lang == want && a.isDefault) return a.url;
        for (const AudioTrack& a : v.audio)
            if (a.lang == want) return a.url;
    }
    return v.audioUrl;
}

// The links given out lately, and their video (freshLink).
struct GivenLink {
    std::string url, id;
};
static std::vector<GivenLink> s_given;  // (s_lock)
static void noteGiven(const std::string& id, const std::string& url) {
    if (url.empty()) return;
    lock();
    for (auto it = s_given.begin(); it != s_given.end(); ++it)
        if (it->url == url) { s_given.erase(it); break; }
    if (s_given.size() >= 16) s_given.erase(s_given.begin());
    s_given.push_back({url, id});
    LightLock_Unlock(&s_lock);
}
static std::string param(const std::string& url, const char* name) {
    std::string key = std::string(name) + "=";
    for (size_t at = url.find('?'); at != std::string::npos; at = url.find('&', at + 1))
        if (url.compare(at + 1, key.size(), key) == 0) {
            size_t s = at + 1 + key.size(), e = url.find('&', s);
            return url.substr(s, e == std::string::npos ? std::string::npos : e - s);
        }
    return "";
}

static bool pickLinks(const Video& v, int height, bool exact, std::string& videoUrl, std::string& audioUrl, std::string& err);
static bool pick(const Video& v, int height, bool exact, std::string& videoUrl, std::string& audioUrl, std::string& err) {
    if (!pickLinks(v, height, exact, videoUrl, audioUrl, err)) return false;
    noteGiven(v.id, videoUrl);
    noteGiven(v.id, audioUrl);
    return true;
}

static bool hasLink(const Video& v, const std::string& url) {
    for (const Format& f : v.video)
        if (f.url == url) return true;
    for (const AudioTrack& a : v.audio)
        if (a.url == url) return true;
    return v.audioUrl == url;
}

static std::string freshLinkNow(const std::string& oldUrl) {
    std::string id;
    lock();
    for (const GivenLink& g : s_given)
        if (g.url == oldUrl) id = g.id;
    // A new answer, not the one with the link that stopped. (One without it is newer: the picture's thread asked for it
    // while the sound's waited here; both links stop at the same time.)
    for (auto it = s_cache.begin(); !id.empty() && it != s_cache.end();)
        it = it->v.id == id && hasLink(it->v, oldUrl) ? s_cache.erase(it) : std::next(it);
    LightLock_Unlock(&s_lock);
    const std::string itag = param(oldUrl, "itag"), clen = param(oldUrl, "clen");
    if (id.empty() || itag.empty()) return "";
    Video v;
    if (!fetch(id, v)) return "";
    std::vector<std::string> urls;
    for (const Format& f : v.video) urls.push_back(f.url);
    urls.push_back(v.audioUrl);
    for (const AudioTrack& a : v.audio) urls.push_back(a.url);
    // The same file only: one of another length is another file (another language's sound, a new encode), and going on
    // in the middle of it gives the player garbage. (Neither link says its length: the combined files.)
    for (const std::string& u : urls)
        if (!u.empty() && u != oldUrl && param(u, "itag") == itag && param(u, "clen") == clen) {
            noteGiven(id, u);
            return u;
        }
    return "";
}

// On a thread of its own: the video's network threads have 32 KB of stack, YouTube's request (TLS, a big JSON answer)
// needs more. A video closed meanwhile doesn't wait for it: the answer is dropped then.
namespace {
struct Fresh {
    std::string oldUrl, url;
    volatile bool done = false;
};
int s_freshRunning = 0;  // (atomic)
void freshMain(void* arg) {
    std::shared_ptr<Fresh>* p = static_cast<std::shared_ptr<Fresh>*>(arg);
    static LightLock one = 1;  // (1: unlocked, as LightLock_Init sets it)
    LightLock_Lock(&one);
    (*p)->url = freshLinkNow((*p)->oldUrl);
    LightLock_Unlock(&one);
    __sync_synchronize();
    (*p)->done = true;
    delete p;
    __atomic_fetch_sub(&s_freshRunning, 1, __ATOMIC_SEQ_CST);
}
}  // namespace

std::string freshLink(const std::string& oldUrl, const volatile bool& quit) {
    auto f = std::make_shared<Fresh>();
    f->oldUrl = oldUrl;
    auto* p = new std::shared_ptr<Fresh>(f);
    __atomic_fetch_add(&s_freshRunning, 1, __ATOMIC_SEQ_CST);
    if (!threadCreate(freshMain, p, 128 * 1024, 0x31, 0, true)) {
        __atomic_fetch_sub(&s_freshRunning, 1, __ATOMIC_SEQ_CST);
        delete p;
        applog::log("youtube: no room to ask for a new link");
        return "";
    }
    while (!f->done) {
        if (quit) return "";
        svcSleepThread(20000000LL);
    }
    __sync_synchronize();
    return f->url;
}

bool busy() { return __atomic_load_n(&s_freshRunning, __ATOMIC_SEQ_CST) > 0; }

static bool pickLinks(const Video& v, int height, bool exact, std::string& videoUrl, std::string& audioUrl, std::string& err) {
    // live: its HLS link (a live's answer lists separate files too, which don't play as files; only the ANDROID app
    // gets a live's link, VISIONOS is turned down with the bot check)
    if (height == 0 || (!v.hlsUrl.empty() && (v.live || v.video.empty()))) {
        if (v.hlsUrl.empty()) { err = "this YouTube video isn't live"; return false; }
        videoUrl = v.hlsUrl;
        audioUrl.clear();
        return true;
    }
    lock();
    const bool chosen = !s_audioChoice.empty();
    LightLock_Unlock(&s_lock);
    // Separate files that stop early, or the Old 3DS (two streams' network buffers left FFmpeg no memory for its
    // pictures, sound only): the combined file, if there's one of those heights
    if (v.limited || (applog::oldConsole() && !chosen))
        for (const Format& f : v.video)
            if (f.muxed && playsHere(f, applog::oldConsole()) && (exact ? f.height == height : f.height <= height)) {
                videoUrl = f.url;
                audioUrl.clear();
                return true;
            }
    for (const Format& f : v.video) {
        if (!playsHere(f, applog::oldConsole()) || (exact ? f.height != height : f.height > height)) continue;
        if (!f.muxed && v.audioUrl.empty()) continue;
        if (f.muxed && !v.audio.empty() && chosen) continue;  // (a chosen language: separate files)
        videoUrl = f.url;
        audioUrl = f.muxed ? "" : soundFor(v);
        return true;
    }
    err = "YouTube has no " + std::to_string(height) + "p H.264 version of this video";
    return false;
}

bool resolve(const std::string& source, std::string& videoUrl, std::string& audioUrl, std::string& err) {
    if (!isSource(source)) { err = "not a YouTube source"; return false; }
    size_t c = source.rfind(':');
    std::string id = source.substr(3, c - 3);
    int height = atoi(source.c_str() + c + 1);
    Video v;
    if (!fetch(id, v)) { err = v.error; return false; }
    applog::log("youtube: %s %dp", id.c_str(), height);
    if (height == kOldAuto) {
        // (an Old 3DS's download) up to 240p; the combined 360p file when the 240p ones stop early or there are none
        height = -240;
        if (v.limited || !pick(v, 240, false, videoUrl, audioUrl, err)) height = -360;
    }
    if (height < 0) return pick(v, -height, false, videoUrl, audioUrl, err);  // the best up to -height (sourceUrl's "best")
    return pick(v, height, true, videoUrl, audioUrl, err);
}

int nextBelow(const std::string& id, int height) {
    Video v;
    bool have = false;
    lock();
    for (const Cached& c : s_cache)
        if (c.v.id == id) v = c.v, have = true;
    LightLock_Unlock(&s_lock);
    if (!have) return -1;
    std::string video, audio, err;
    if (height <= 1 || !pickLinks(v, height - 1, false, video, audio, err)) return 0;
    for (const Format& f : v.video)
        if (f.url == video) return v.limited && !f.muxed ? 0 : f.height;  // (a separate file that stops early isn't one)
    return 0;  // (a live's HLS link)
}

bool resolveBest(const std::string& id, int maxHeight, std::string& videoUrl, std::string& audioUrl, std::string& err) {
    Video v;
    if (!fetch(id, v)) { err = v.error; return false; }
    return pick(v, maxHeight, false, videoUrl, audioUrl, err);
}

}  // namespace youtube
