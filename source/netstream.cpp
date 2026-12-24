#include "netstream.h"
#include "brand.h"

#include <malloc.h>
#include "memwatch.h"
#include "applog.h"
#include "http.h"
#include "youtube.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cctype>
#include <cctype>
#include <cstring>
#include <vector>

namespace {
// The download thread. Old 3DS: core 1 (the system's core). New 3DS: core 0 below the UI thread (0x30), not core 1:
// a picture-decoding thread runs on core 1 there, and the download (TLS) at a higher priority on the same core
// slowed decoding to just real time (~970 ms a second of 480p) for the first minute, while the queue filled: stutters.
Thread startDownloadThread(ThreadFunc fn, void* arg) {
    Thread t = applog::oldConsole() ? threadCreate(fn, arg, 32 * 1024, 0x2F, 1, false)
                                    : threadCreate(fn, arg, 32 * 1024, 0x31, 0, false);
    if (!t) t = threadCreate(fn, arg, 32 * 1024, 0x2F, 0, false);
    return t;
}
// A PC helper stream's reader (New 3DS): one step below the video's start (0x31, core 0). At the same priority on
// the same core, a reader that never paused (curl's loop while the helper sent nothing) left the start no time at
// all: it stopped after "video file read" for good, and quitting froze behind it (being tested).
Thread startLiveThread(ThreadFunc fn, void* arg) {
    if (applog::oldConsole()) return startDownloadThread(fn, arg);
    Thread t = threadCreate(fn, arg, 32 * 1024, 0x32, 0, false);
    return t ? t : startDownloadThread(fn, arg);
}
}  // namespace

namespace {

struct RangeWrite {
    uint8_t* dst;
    int cap;
    int len;
};

size_t writeRange(char* data, size_t size, size_t nmemb, void* user) {
    auto* w = static_cast<RangeWrite*>(user);
    size_t n = size * nmemb;
    if (w->len + (int)n > w->cap) return 0;  // server ignored the range
    memcpy(w->dst + w->len, data, n);
    w->len += (int)n;
    return n;
}

size_t discard(char*, size_t size, size_t nmemb, void*) { return size * nmemb; }

// Captures the total size from "Content-Range: bytes 0-0/12345".
size_t headerTotal(char* data, size_t size, size_t nmemb, void* user) {
    size_t n = size * nmemb;
    static const char key[] = "content-range:";
    if (n > sizeof key) {
        bool match = true;
        for (size_t i = 0; i + 1 < sizeof key && match; ++i)
            match = (char)tolower((unsigned char)data[i]) == key[i];
        if (match) {
            std::string line(data, n);
            size_t slash = line.find('/');
            if (slash != std::string::npos) *static_cast<int64_t*>(user) = strtoll(line.c_str() + slash + 1, nullptr, 10);
        }
    }
    return n;
}

// Other servers for a YouTube video link: its "mn" list names the video's servers (the link's own first), and a
// server's address is "rr<mvi>---<name>.googlevideo.com".
std::vector<std::string> googlevideoBackups(const std::string& url) {
    std::vector<std::string> out;
    size_t hs = url.find("://");
    if (hs == std::string::npos) return out;
    hs += 3;
    size_t he = url.find('/', hs);
    if (he == std::string::npos) return out;
    std::string host = url.substr(hs, he - hs);
    static const char kSuffix[] = ".googlevideo.com";
    const size_t ks = sizeof kSuffix - 1;
    if (host.size() <= ks || host.compare(host.size() - ks, ks, kSuffix) != 0) return out;
    auto param = [&](const char* name) {
        std::string key = std::string("&") + name + "=", alt = std::string("?") + name + "=";
        size_t p = url.find(key);
        if (p == std::string::npos) p = url.find(alt);
        if (p == std::string::npos) return std::string();
        p += key.size();
        size_t e = url.find('&', p);
        return url.substr(p, e == std::string::npos ? std::string::npos : e - p);
    };
    std::string mn = param("mn"), mvi = param("mvi");
    if (mn.empty() || mvi.empty()) return out;
    size_t from = 0;
    while (from <= mn.size()) {
        size_t c = mn.find("%2C", from);
        std::string name = mn.substr(from, c == std::string::npos ? std::string::npos : c - from);
        std::string h = "rr" + mvi + "---" + name + ".googlevideo.com";
        if (!name.empty() && h != host) out.push_back(url.substr(0, hs) + h + url.substr(he));
        if (c == std::string::npos) break;
        from = c + 3;
    }
    return out;
}

// YouTube video servers that didn't answer this session: tried last (each costs an 8 s wait; the picture and the
// sound file, and every reopen, would wait again).
LightLock s_deadLock;
bool s_deadInit = false;
std::vector<std::string> s_deadHosts;
std::vector<long long> s_deadSince;  // when each was found dead (seconds), for the file
bool s_deadLoaded = false;
// (deadhosts.txt, the first try, also noted a working server whose TLS handshake was only slow: not read)
const char* kDeadFile = APP_DIR "/servers_down.txt";
const long long kDeadForSecs = 3 * 24 * 3600;  // a network (a hotspot, the ISP's YouTube cache) can change

void loadDeadLocked() {  // (s_deadLock held)
    if (s_deadLoaded) return;
    s_deadLoaded = true;
    FILE* f = fopen(kDeadFile, "r");
    if (!f) return;
    char line[256];
    long long now = (long long)time(nullptr);
    while (fgets(line, sizeof line, f)) {
        char host[200];
        long long since = 0;
        if (sscanf(line, "%199s %lld", host, &since) == 2 && now - since < kDeadForSecs)
            s_deadHosts.push_back(host), s_deadSince.push_back(since);
    }
    fclose(f);
}

void saveDeadLocked() {
    FILE* f = fopen(kDeadFile, "w");
    if (!f) return;
    for (size_t i = 0; i < s_deadHosts.size(); ++i) fprintf(f, "%s %lld\n", s_deadHosts[i].c_str(), s_deadSince[i]);
    fclose(f);
}

std::string hostOf(const std::string& url) {
    size_t hs = url.find("://");
    if (hs == std::string::npos) return "";
    hs += 3;
    size_t he = url.find('/', hs);
    return url.substr(hs, he == std::string::npos ? std::string::npos : he - hs);
}

void deadLock() {
    LightLock_Lock(&s_deadLock);  // (made in NetStream's constructor: the player's streams exist from the start)
}

bool isDead(const std::string& url) {
    std::string h = hostOf(url);
    deadLock();
    loadDeadLocked();
    bool dead = std::find(s_deadHosts.begin(), s_deadHosts.end(), h) != s_deadHosts.end();
    LightLock_Unlock(&s_deadLock);
    return dead;
}

void markDead(const std::string& url) {
    std::string h = hostOf(url);
    deadLock();
    loadDeadLocked();
    if (std::find(s_deadHosts.begin(), s_deadHosts.end(), h) == s_deadHosts.end()) {
        s_deadHosts.push_back(h);
        s_deadSince.push_back((long long)time(nullptr));
        saveDeadLocked();
        applog::log("net: %s noted as not answering (skipped for 3 days)", h.c_str());
    }
    LightLock_Unlock(&s_deadLock);
}

bool isGooglevideo(const std::string& url) {
    std::string h = hostOf(url);
    static const char kSuffix[] = ".googlevideo.com";
    const size_t ks = sizeof kSuffix - 1;
    return h.size() > ks && h.compare(h.size() - ks, ks, kSuffix) == 0;
}

struct Probe;
int probeProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t);

// One server asked for the file's first byte (size, type, where redirects lead). Several run at once (a YouTube
// link's server and its backups): the first to answer wins, the others are stopped.
struct Probe {
    std::string url;
    CURL* c = nullptr;
    CURLcode rc = CURLE_OK;
    long status = 0;
    int64_t total = -1;
    uint8_t buf[16];
    RangeWrite w{buf, (int)sizeof buf, 0};
    std::string type, effective;
    volatile bool stop = false, done = false;
    volatile bool tcp = false;  // the server took the connection (a slow TLS handshake after that isn't "dead")
    volatile bool noTcp = false;  // given up: no connection after kNoTcpMs
    u64 t0 = 0;
    bool quick = false;  // give up on a server that hasn't taken the connection after kNoTcpMs
    const volatile bool* cancel = nullptr;
    Thread thread = nullptr;
};

// The hotspot's TCP connects took 1-3 s; a server that hasn't taken the connection in 5 s doesn't answer.
const u64 kNoTcpMs = 5000;

bool connectFailure(CURLcode rc) {
    return rc == CURLE_COULDNT_CONNECT || rc == CURLE_OPERATION_TIMEDOUT || rc == CURLE_COULDNT_RESOLVE_HOST;
}

void setCommon(CURL* c);

void runProbe(Probe& p, bool racing) {
    p.t0 = osGetTime();
    p.c = curl_easy_init();
    if (!p.c) { p.rc = CURLE_FAILED_INIT; p.done = true; return; }
    setCommon(p.c);
    // (the connect timeout covers the TLS handshake too: up to ~10 s on the 3DS seen, longer with several at once)
    if (racing) curl_easy_setopt(p.c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(p.c, CURLOPT_URL, p.url.c_str());
    curl_easy_setopt(p.c, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(p.c, CURLOPT_WRITEFUNCTION, writeRange);
    curl_easy_setopt(p.c, CURLOPT_WRITEDATA, &p.w);
    curl_easy_setopt(p.c, CURLOPT_HEADERFUNCTION, headerTotal);
    curl_easy_setopt(p.c, CURLOPT_HEADERDATA, &p.total);
    curl_easy_setopt(p.c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(p.c, CURLOPT_XFERINFOFUNCTION, probeProgress);
    curl_easy_setopt(p.c, CURLOPT_XFERINFODATA, &p);
    p.rc = curl_easy_perform(p.c);
    curl_easy_getinfo(p.c, CURLINFO_RESPONSE_CODE, &p.status);
    char* e = nullptr;
    curl_easy_getinfo(p.c, CURLINFO_EFFECTIVE_URL, &e);
    p.effective = e ? e : p.url;
    char* t = nullptr;
    curl_easy_getinfo(p.c, CURLINFO_CONTENT_TYPE, &t);
    p.type = t ? t : "";
    curl_easy_setopt(p.c, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(p.c, CURLOPT_XFERINFOFUNCTION, nullptr);
    curl_easy_setopt(p.c, CURLOPT_WRITEDATA, nullptr);
    curl_easy_setopt(p.c, CURLOPT_HEADERDATA, nullptr);
    __dmb();
    p.done = true;
}

int probeProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    Probe* p = static_cast<Probe*>(user);
    if (!p->tcp) {
        curl_off_t t = 0;
        curl_easy_getinfo(p->c, CURLINFO_CONNECT_TIME_T, &t);
        if (t > 0) p->tcp = true;
    }
    if (p->quick && !p->tcp && osGetTime() - p->t0 > kNoTcpMs) {
        p->noTcp = true;
        return 1;
    }
    return p->stop || (p->cancel && *p->cancel) ? 1 : 0;
}

void probeMain(void* arg) { runProbe(*static_cast<Probe*>(arg), true); }

void setCommon(CURL* c) {
    curl_easy_setopt(c, CURLOPT_USERAGENT, APP_NAME "/0.2");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);   // abort if <1 KB/s ...
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);      // ... for 20 s
    curl_easy_setopt(c, CURLOPT_CAINFO, "romfs:/cacert.pem");
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 128L * 1024L);
    // DNS answers and TLS sessions shared with the app's other requests: the sound file's connection to the same
    // YouTube server resumes the picture file's TLS session instead of a full handshake (seconds on the 3DS)
    if (void* sh = http::shareHandle()) curl_easy_setopt(c, CURLOPT_SHARE, (CURLSH*)sh);
}

// Where a request's time went (the 3DS's TLS handshakes are slow): "dns 120, connect 300, tls 2100, first byte 2600 ms".
std::string timings(CURL* c) {
    curl_off_t dns = 0, con = 0, tls = 0, first = 0;
    curl_easy_getinfo(c, CURLINFO_NAMELOOKUP_TIME_T, &dns);
    curl_easy_getinfo(c, CURLINFO_CONNECT_TIME_T, &con);
    curl_easy_getinfo(c, CURLINFO_APPCONNECT_TIME_T, &tls);
    curl_easy_getinfo(c, CURLINFO_STARTTRANSFER_TIME_T, &first);
    char b[96];
    snprintf(b, sizeof b, "dns %lld, connect %lld, tls %lld, first byte %lld ms", (long long)dns / 1000, (long long)con / 1000,
             (long long)tls / 1000, (long long)first / 1000);
    return b;
}

}  // namespace

NetStream::NetStream() {
    if (!s_deadInit) LightLock_Init(&s_deadLock), s_deadInit = true;
    LightLock_Init(&lock_);
    CondVar_Init(&cond_);
}

NetStream::~NetStream() { close(); }

static LightLock s_relayLock;
static bool s_relayInit = false;
static std::string s_relay;
void setVideoRelay(const std::string& base) {
    if (!s_relayInit) LightLock_Init(&s_relayLock), s_relayInit = true;
    LightLock_Lock(&s_relayLock);
    if (s_relay != base) {
        s_relay = base;
        applog::log("net: YouTube's videos %s", base.empty() ? "straight from YouTube" : ("through the PC helper (" + base + ")").c_str());
    }
    LightLock_Unlock(&s_relayLock);
}
static std::string viaRelay(const std::string& url) {
    if (!s_relayInit || !isGooglevideo(url)) return url;
    LightLock_Lock(&s_relayLock);
    std::string base = s_relay;
    LightLock_Unlock(&s_relayLock);
    if (base.empty()) return url;
    std::string esc;
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char ch : url) {
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') esc += (char)ch;
        else esc += '%', esc += hex[ch >> 4], esc += hex[ch & 15];
    }
    return base + "/yt?u=" + esc;
}

bool NetStream::open(const std::string& urlIn, std::string& err, const volatile bool* cancel, bool live) {
    const std::string url = viaRelay(urlIn);
    close();
    origUrl_ = urlIn;
    refreshed_ = 0;
    quit_ = false;
    aborted_ = false;
    failed_ = false;
    pos_ = 0;
    size_ = -1;
    live_ = false;
    hls_ = false;
    hlsAudio_.clear();
    hlsHeight_ = 0;
    playlist_ = hls::Playlist();

    if (url.compare(0, 6, "sdmc:/") == 0 || url.compare(0, 7, "romfs:/") == 0) {  // a file on the SD card (offline videos), or the app's own (the intro)
        file_ = fopen(url.c_str(), "rb");
        if (!file_) { err = "the file isn't on the SD card any more"; return false; }
        setvbuf(file_, nullptr, _IOFBF, 64 * 1024);
        fseek(file_, 0, SEEK_END);
        size_ = ftell(file_);
        fseek(file_, 0, SEEK_SET);
        url_ = url;
        return true;
    }

    if (live) {
        if (!allocRing()) { err = "out of memory for the network buffer"; return false; }
        live_ = true;
        liveDone_ = false;
        writeOff_ = 0;
        error_.clear();
        url_ = url;
        liveStart_ = osGetTime();
        liveChecked_ = false;
        thread_ = startLiveThread(liveMain, this);
        if (!thread_) { err = "couldn't start the network thread"; close(); return false; }
        return true;
    }

    if (torrent::isMagnet(url)) {
        torrentActive_ = true;
        bool ok = torrent_.open(url, err, cancel);
        torrentActive_ = false;
        torrentOpen_ = ok;
        if (ok && cancel && *cancel) torrent_.abort();  // canceled just as it opened
        return ok;
    }

    if (hls::looksLikeUrl(url)) return openHls(url, err);

    // Probe: one-byte range request resolves redirects and the file size. YouTube's video servers: when the one a
    // link names doesn't answer, its backups (seen: an ISP's YouTube cache answering only over IPv6, which the 3DS
    // doesn't have, while the link's second server answered at once).
    std::vector<std::string> tries{url};
    for (const std::string& alt : googlevideoBackups(url)) tries.push_back(alt);
    std::stable_partition(tries.begin(), tries.end(), [](const std::string& u) { return !isDead(u); });
    // Servers not known to be dead are asked at once (the first two: a link's own server and its first backup);
    // the first to answer is used. Before, a dead one cost an 8 s wait, for the picture and the sound file each.
    // Known-dead ones are tried afterwards, one at a time, only if none of those answered.
    size_t alive = 0;
    while (alive < tries.size() && !isDead(tries[alive])) ++alive;
    // (Asking two at once was tried: the 3DS's TLS handshakes then ran past 20 s, each connection slowing the
    // others; one at a time, with a quick give-up on a server that doesn't take the connection.)
    const size_t racers = 0;
    (void)alive;
    const u64 raceT0 = osGetTime();
    Probe probes[2];
    Probe* win = nullptr;
    if (racers == 2) {
        for (size_t i = 0; i < 2; ++i) {
            probes[i].url = tries[i];
            probes[i].cancel = cancel;
            // On the app's own cores (the TLS handshake is mostly processor work; core 1, the system's, gives an
            // app 30%: four handshakes there at once all ran past their time limit). New 3DS: 2 and 0.
            probes[i].thread = threadCreate(probeMain, &probes[i], 64 * 1024, 0x2F, i == 0 && !applog::oldConsole() ? 2 : 0, false);
            if (!probes[i].thread) probes[i].thread = threadCreate(probeMain, &probes[i], 64 * 1024, 0x2F, 0, false);
            if (!probes[i].thread) runProbe(probes[i], true);  // (no thread: in turn)
        }
        for (;;) {
            bool pending = false;
            for (Probe& p : probes) {
                if (!p.done) { pending = true; continue; }
                __dmb();
                if (!win && !connectFailure(p.rc) && p.rc != CURLE_ABORTED_BY_CALLBACK) win = &p;
            }
            if (win || !pending) break;
            svcSleepThread(10000000LL);
        }
        for (Probe& p : probes)
            if (&p != win) p.stop = true;
        for (Probe& p : probes)
            if (p.thread) threadJoin(p.thread, U64_MAX), threadFree(p.thread), p.thread = nullptr;
        for (Probe& p : probes) {
            if (&p == win) continue;
            curl_off_t connected = 0;
            if (p.c) curl_easy_getinfo(p.c, CURLINFO_CONNECT_TIME_T, &connected);
            const bool tcp = p.tcp || connected > 0;
            // Didn't answer: never took the connection (refused, unknown, or timed out before connecting), or
            // still not connected when the other had answered completely after 3 s or more.
            if ((connectFailure(p.rc) && !tcp) || (win && !tcp && osGetTime() - raceT0 >= 3000)) {
                applog::log("net: video server %s didn't answer (%s)", hostOf(p.url).c_str(),
                            connectFailure(p.rc) ? curl_easy_strerror(p.rc) : "the other one answered first");
                markDead(p.url);
            }
            if (p.c) curl_easy_cleanup(p.c), p.c = nullptr;
        }
    }
    // The rest in turn (or the only one): a single server, or the known-dead ones after the race failed.
    for (size_t t = win ? tries.size() : racers == 2 ? 2 : 0; t < tries.size() && !win; ++t) {
        Probe& p = probes[0];  // (reset in place: its write target points into it)
        if (p.c) curl_easy_cleanup(p.c);
        p.c = nullptr, p.rc = CURLE_OK, p.status = 0, p.total = -1, p.w = RangeWrite{p.buf, (int)sizeof p.buf, 0};
        p.type.clear(), p.effective.clear(), p.stop = false, p.done = false, p.thread = nullptr;
        p.tcp = false, p.noTcp = false;
        p.url = tries[t];
        p.cancel = cancel;
        p.quick = t + 1 < tries.size();  // (the last one gets the full time)
        runProbe(p, tries.size() > 1);
        if (t + 1 < tries.size() && (connectFailure(p.rc) || p.noTcp)) {
            applog::log("net: video server %s didn't answer (%s), trying the next", hostOf(p.url).c_str(),
                        p.noTcp ? "no connection in 5 s" : curl_easy_strerror(p.rc));
            if (!p.tcp) markDead(p.url);
            if (cancel && *cancel) break;
            continue;
        }
        win = &p;
    }
    if (!win) win = &probes[0];  // (canceled: its error below)
    if (win->c && (win->rc == CURLE_OK || win->rc == CURLE_WRITE_ERROR))
        applog::log("net: server answered in %llu ms (%s)", osGetTime() - raceT0, timings(win->c).c_str());
    CURL* kept = win->c;  // the probe's connection, reused for the pieces (one TLS handshake fewer)
    win->c = nullptr;
    for (Probe& p : probes)
        if (p.c) curl_easy_cleanup(p.c), p.c = nullptr;
    const CURLcode rc = win->rc;
    const long status = win->status;
    const int64_t total = win->total;
    std::string type = win->type;
    uint8_t probe[16];
    memcpy(probe, win->buf, sizeof probe);
    struct { int len; } w{win->w.len};
    url_ = win->effective.empty() ? win->url : win->effective;
    struct Keep {  // cleaned up unless handed to the piece reader
        CURL*& c;
        ~Keep() { if (c) curl_easy_cleanup(c); }
    } keep{kept};
    for (char& ch : type) ch = (char)tolower((unsigned char)ch);

    if (type.find("mpegurl") != std::string::npos || (w.len >= 1 && probe[0] == '#')) return openHls(url_, err);
    if (status == 200 || (rc == CURLE_WRITE_ERROR && status < 300)) {
        // No range requests: read it once, in order (no seeking).
        if (!allocRing()) { err = "out of memory for the network buffer"; return false; }
        live_ = true;
        liveDone_ = false;
        writeOff_ = 0;
        error_.clear();
        thread_ = startLiveThread(liveMain, this);
        if (!thread_) { err = "couldn't start the network thread"; close(); return false; }
        return true;
    }
    if (rc != CURLE_OK) { err = curl_easy_strerror(rc); return false; }
    if (status != 206) { err = "video server replied HTTP " + std::to_string(status); return false; }
    if (total <= 0) { err = "video server didn't report the file size"; return false; }
    size_ = total;
    // YouTube's servers: pieces asked for in the address ("&range=", as YouTube's own players and FourthTube do)
    // answered in about half the time of a Range header (measured).
    rangeParam_ = isGooglevideo(url_) && url_.find('?') != std::string::npos;

    // 6 MB of pieces (2 MB for a second stream); memory short (the Old 3DS): half, then 4 pieces, before giving up
    // (the Old 3DS: 3 MB from the start, its heap is ~16 MB with the app open, and FFmpeg's pictures need room too)
    for (slotCount_ = small_ ? 4 : applog::oldConsole() || memwatch::shortGiven() ? 6 : kSlots;; slotCount_ = std::max(4, slotCount_ / 2)) {
        bool all = true;
        for (int i = 0; i < kSlots; ++i) {
            free(slots_[i].data);
            slots_[i] = Slot();
        }
        for (int i = 0; i < slotCount_ && all; ++i) all = (slots_[i].data = (uint8_t*)malloc(kBlockSize)) != nullptr;
        if (all) break;
        struct mallinfo mi = mallinfo();
        applog::log("net: no room for %d pieces of 512 KB (%u KB free in the heap, in pieces)", slotCount_,
                    (unsigned)(mi.fordblks / 1024));
        if (slotCount_ == 4) {
            for (int i = 0; i < kSlots; ++i) free(slots_[i].data), slots_[i] = Slot();
            err = "out of memory for the network buffer";
            close();
            return false;
        }
    }
    curl_ = kept;
    kept = nullptr;
    if (!curl_) { err = "curl init failed"; close(); return false; }
    curl_easy_setopt((CURL*)curl_, CURLOPT_HEADERDATA, nullptr);

    // Network thread: prefer the system core so decoding keeps core 0.
    thread_ = startDownloadThread(threadMain, this);
    if (!thread_) { err = "couldn't start the network thread"; close(); return false; }
    return true;
}

void NetStream::close() {
    if (file_) {
        fclose(file_);
        file_ = nullptr;
    }
    if (torrentOpen_) {
        torrentOpen_ = false;
        torrent_.close();
    }
    if (thread_) {
        LightLock_Lock(&lock_);
        quit_ = true;
        aborted_ = true;
        CondVar_Broadcast(&cond_);
        LightLock_Unlock(&lock_);
        threadJoin(thread_, U64_MAX);
        threadFree(thread_);
        thread_ = nullptr;
    }
    if (curl_) {
        curl_easy_cleanup((CURL*)curl_);
        curl_ = nullptr;
    }
    for (Slot& s : slots_) {
        free(s.data);
        s = Slot();
    }
    free(ring_);
    ring_ = nullptr;
    live_ = false;
    hls_ = false;
}

// ---- live streams ----

void NetStream::liveMain(void* arg) { static_cast<NetStream*>(arg)->liveRun(); }

size_t NetStream::liveWrite(char* data, size_t size, size_t nmemb, void* user) {
    auto* self = static_cast<NetStream*>(user);
    size_t n = size * nmemb, done = 0;
    if (!self->hls_ && !self->liveChecked_ && self->liveCurl_) {  // an error answer (the PC helper says what failed)
        long status = 0;
        curl_easy_getinfo((CURL*)self->liveCurl_, CURLINFO_RESPONSE_CODE, &status);
        if (status >= 400) {
            LightLock_Lock(&self->lock_);
            if (self->error_.size() < 400) self->error_.append(data, std::min(n, 400 - self->error_.size()));
            LightLock_Unlock(&self->lock_);
            return n;  // (not into the picture's buffer)
        }
        self->liveChecked_ = true;
    }
    LightLock_Lock(&self->lock_);
    while (done < n) {
        if (self->quit_ || (self->hls_ && self->writerGen_ != self->hlsGen_)) { LightLock_Unlock(&self->lock_); return 0; }
        // Room: keep kKeepBehind bytes before the read position for small jumps back.
        int64_t used = self->writeOff_ - std::max<int64_t>(0, self->pos_ - kKeepBehind);
        int64_t room = self->ring() - used;
        if (room <= 0) {
            CondVar_WaitTimeout(&self->cond_, &self->lock_, 100000000LL);
            continue;
        }
        size_t k = (size_t)std::min<int64_t>(room, (int64_t)(n - done));
        size_t at = (size_t)(self->writeOff_ % self->ring());
        size_t first = std::min(k, (size_t)self->ring() - at);
        memcpy(self->ring_ + at, data + done, first);
        if (k > first) memcpy(self->ring_, data + done + first, k - first);
        self->writeOff_ += k;
        self->segWritten_ += k;
        done += k;
        CondVar_Broadcast(&self->cond_);
    }
    LightLock_Unlock(&self->lock_);
    return n;
}

static int liveProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return *static_cast<volatile bool*>(user) ? 1 : 0;  // quit_: stop now
}

void NetStream::liveRun() {
    CURL* c = curl_easy_init();
    CURLcode rc = CURLE_FAILED_INIT;
    long status = 0;
    if (c) {
        setCommon(c);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 0L);  // pausing playback stalls the transfer on purpose
        curl_easy_setopt(c, CURLOPT_URL, url_.c_str());
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, liveWrite);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, this);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, liveProgress);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, (void*)&quit_);
        liveCurl_ = c;
        rc = curl_easy_perform(c);
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        liveCurl_ = nullptr;
        curl_easy_cleanup(c);
    }
    LightLock_Lock(&lock_);
    if (!quit_ && !failed_) {
        std::string body = error_;  // (an error answer's text, kept by liveWrite)
        while (!body.empty() && isspace((unsigned char)body.back())) body.pop_back();
        if (rc != CURLE_OK) {
            failed_ = true;
            error_ = curl_easy_strerror(rc);
        } else if (status != 200) {
            failed_ = true;
            error_ = body.empty() ? "server replied HTTP " + std::to_string(status) : body;
        } else if (writeOff_ == 0) {
            failed_ = true;
            error_ = "the PC helper sent no video";
        }
        if (failed_) applog::log("live stream: %s (HTTP %ld)", error_.c_str(), status);
    }
    liveDone_ = true;
    CondVar_Broadcast(&cond_);
    LightLock_Unlock(&lock_);
}

int NetStream::liveRead(uint8_t* buf, int size) {
    if (size <= 0) return 0;
    LightLock_Lock(&lock_);
    int result = -1;
    for (;;) {
        if (aborted_) break;
        int64_t pos = pos_;
        if (pos < writeOff_ - ring()) { failed_ = true; error_ = "jumped back too far in a live stream"; break; }
        int64_t avail = writeOff_ - pos;
        if (avail > 0) {
            int n = (int)std::min<int64_t>(avail, size);
            size_t at = (size_t)(pos % ring());
            size_t first = std::min((size_t)n, (size_t)ring() - at);
            memcpy(buf, ring_ + at, first);
            if ((size_t)n > first) memcpy(buf + first, ring_, n - first);
            pos_ = pos + n;
            result = n;
            CondVar_Broadcast(&cond_);
            break;
        }
        if (liveDone_) { result = failed_ ? -1 : 0; break; }
        // Nothing at all after 90 s: the PC helper's converter is stuck (it used to wait here for ever)
        if (!hls_ && writeOff_ == 0 && liveStart_ && osGetTime() - liveStart_ > 90000) {
            failed_ = true;
            error_ = "the PC helper sent no video for 90 s (its converter is stuck)";
            applog::log("live stream: %s", error_.c_str());
            aborted_ = true;
            break;
        }
        waiting_ = true;
        CondVar_WaitTimeout(&cond_, &lock_, 200000000LL);
    }
    waiting_ = false;
    LightLock_Unlock(&lock_);
    return result;
}

void NetStream::abort() {
    if (torrentOpen_) torrent_.abort();
    LightLock_Lock(&lock_);
    aborted_ = true;
    CondVar_Broadcast(&cond_);
    LightLock_Unlock(&lock_);
}

std::string NetStream::status() { return torrentOpen_ || torrentActive_ ? torrent_.status() : ""; }

std::string NetStream::error() {
    if (torrentOpen_) return torrent_.error();
    LightLock_Lock(&lock_);
    std::string e = error_;
    LightLock_Unlock(&lock_);
    return e;
}

NetStream::Slot* NetStream::findReady(int64_t block) {
    for (Slot& s : slots_)
        if (s.block == block && s.ready) return &s;
    return nullptr;
}

int NetStream::read(uint8_t* buf, int size) {
    if (file_) {
        if (aborted_) return -1;
        size_t n = fread(buf, 1, size > 0 ? (size_t)size : 0, file_);
        pos_ += n;
        return n > 0 ? (int)n : ferror(file_) ? -1 : 0;
    }
    if (torrentOpen_) return torrent_.read(buf, size);
    if (live_) return liveRead(buf, size);
    if (size <= 0) return 0;
    LightLock_Lock(&lock_);
    int result = -1;
    for (;;) {
        if (aborted_) break;
        int64_t pos = pos_;
        if (pos >= size_) { result = 0; break; }
        int64_t block = pos / kBlockSize;
        Slot* s = findReady(block);
        if (s) {
            int off = (int)(pos - block * kBlockSize);
            int n = s->len - off;
            if (n <= 0) { failed_ = true; error_ = "short read from server"; break; }
            if (n > size) n = size;
            memcpy(buf, s->data + off, n);
            s->lastUse = ++useCounter_;
            pos_ = pos + n;
            result = n;
            CondVar_Broadcast(&cond_);  // let the prefetcher move on
            break;
        }
        if (failed_) break;
        waiting_ = true;
        CondVar_Broadcast(&cond_);
        CondVar_WaitTimeout(&cond_, &lock_, 200000000LL);
    }
    waiting_ = false;
    LightLock_Unlock(&lock_);
    return result;
}

int64_t NetStream::seek(int64_t pos) {
    if (file_) {
        if (pos < 0 || pos > size_ || fseek(file_, (long)pos, SEEK_SET) != 0) return -1;
        pos_ = pos;
        return pos;
    }
    if (torrentOpen_) return torrent_.seek(pos);
    if (live_) {
        LightLock_Lock(&lock_);
        bool ok = pos >= 0 && pos >= writeOff_ - ring();
        if (ok) {
            pos_ = pos;
            CondVar_Broadcast(&cond_);
        }
        LightLock_Unlock(&lock_);
        return ok ? pos : -1;
    }
    if (pos < 0 || pos > size_) return -1;
    LightLock_Lock(&lock_);
    pos_ = pos;
    CondVar_Broadcast(&cond_);
    LightLock_Unlock(&lock_);
    return pos;
}

bool NetStream::wouldWait(int bytes) {
    if (file_) return false;
    if (live_ && !torrentOpen_) {
        LightLock_Lock(&lock_);
        bool w = !liveDone_ && writeOff_ - pos_ < bytes;
        LightLock_Unlock(&lock_);
        return w;
    }
    int64_t left = size() - position();  // the rest of the file
    int64_t need = std::min<int64_t>(bytes, std::max<int64_t>(0, left));
    return need > 0 && (int64_t)bufferedAheadKB() * 1024 < need;
}

int NetStream::bufferedAheadKB() {
    if (file_) return (int)(std::max<int64_t>(0, size_ - pos_) / 1024);
    if (torrentOpen_) return torrent_.bufferedAheadKB();
    if (live_) {
        LightLock_Lock(&lock_);
        int kb = (int)(std::max<int64_t>(0, writeOff_ - pos_) / 1024);
        LightLock_Unlock(&lock_);
        return kb;
    }
    LightLock_Lock(&lock_);
    int64_t pos = pos_;
    int64_t block = pos / kBlockSize;
    int64_t bytes = 0;
    for (Slot* s = findReady(block); s; s = findReady(++block)) {
        bytes += s->len - (block == pos / kBlockSize ? pos - block * kBlockSize : 0);
        if (s->len < kBlockSize) break;
    }
    LightLock_Unlock(&lock_);
    return (int)(bytes / 1024);
}

NetStream::Slot* NetStream::pickVictim(int64_t want) {
    Slot* best = nullptr;
    for (Slot& s : slots_) {
        if (!s.data) continue;  // (a small buffer uses only the first few)
        if (s.block < 0) return &s;
        bool keep = s.block >= want - 1 && s.block < want + ahead();  // keep one block behind for small rewinds
        if (keep) continue;
        if (!best || s.lastUse < best->lastUse) best = &s;
    }
    return best;
}

int NetStream::giveRoom() {
    if (live_ || file_ || torrentOpen_) return 0;
    int given = 0;
    LightLock_Lock(&lock_);
    for (int i = kSlots - 1; i >= 0 && slotCount_ > 4; --i) {
        Slot& s = slots_[i];
        if (!s.data || (s.block >= 0 && !s.ready)) continue;  // (being filled)
        if (s.block >= 0 && s.block == pos_ / kBlockSize) continue;  // (being read)
        free(s.data);
        s = Slot();
        --slotCount_, ++given;
    }
    LightLock_Unlock(&lock_);
    return given;
}

void NetStream::threadMain(void* arg) { static_cast<NetStream*>(arg)->run(); }

void NetStream::run() {
    const int64_t lastBlock = (size_ - 1) / kBlockSize;
    LightLock_Lock(&lock_);
    while (!quit_) {
        int64_t want = pos_ / kBlockSize;
        int64_t target = -1;
        for (int64_t b = want; b <= lastBlock && b < want + ahead(); ++b) {
            bool have = false;
            for (Slot& s : slots_)
                if (s.block == b && s.ready) have = true;
            if (!have) { target = b; break; }
        }
        Slot* slot = target >= 0 ? pickVictim(want) : nullptr;
        if (!slot) {
            CondVar_WaitTimeout(&cond_, &lock_, 100000000LL);
            continue;
        }
        slot->block = target;
        slot->ready = false;
        slot->len = 0;
        fetching_ = target;
        LightLock_Unlock(&lock_);

        bool ok = false;
        for (int attempt = 0; attempt < 4 && !ok && !quit_; ++attempt) {
            ok = fetch(*slot, target);
            if (!ok && !quit_) svcSleepThread(500000000LL * (attempt + 1));
        }

        LightLock_Lock(&lock_);
        fetching_ = -1;
        if (ok) {
            slot->ready = true;
            slot->lastUse = ++useCounter_;
        } else {
            slot->block = -1;
            if (!quit_) {
                // A block the reader is waiting for failed repeatedly: give up.
                if (target == pos_ / kBlockSize) failed_ = true;
            }
        }
        CondVar_Broadcast(&cond_);
    }
    LightLock_Unlock(&lock_);
}

namespace {
struct Progress {
    NetStream* self;
    volatile bool* quit;
};
int onProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return *static_cast<Progress*>(user)->quit ? 1 : 0;
}
}  // namespace

bool NetStream::fetch(Slot& slot, int64_t block) {
    CURL* c = (CURL*)curl_;
    int64_t start = block * kBlockSize;
    int64_t end = start + kBlockSize - 1;
    if (end >= size_) end = size_ - 1;
    char range[64];
    snprintf(range, sizeof range, "%lld-%lld", (long long)start, (long long)end);

    RangeWrite w{slot.data, kBlockSize, 0};
    Progress prog{this, &quit_};
    if (rangeParam_) {
        std::string u = url_ + "&range=" + range;
        curl_easy_setopt(c, CURLOPT_URL, u.c_str());
        curl_easy_setopt(c, CURLOPT_RANGE, nullptr);
    } else {
        curl_easy_setopt(c, CURLOPT_URL, url_.c_str());
        curl_easy_setopt(c, CURLOPT_RANGE, range);
    }
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeRange);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &w);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, discard);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, onProgress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &prog);
    // A block is fetched only when wanted, so a stall is never on purpose: given up after 5 s (it was 20, from
    // setCommon: a YouTube video rebuffered after its 14 s head start ran out while one block stalled).
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 5L);
    const u64 fetchT0 = osGetTime();
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (rc != CURLE_OK && !quit_)
        applog::log("net: block %lld failed after %llu ms (%s, %ld KB of %d): trying again", (long long)block,
                    osGetTime() - fetchT0, curl_easy_strerror(rc), (long)(w.len >> 10), kBlockSize >> 10);

    int expected = (int)(end - start + 1);
    if (rc == CURLE_OK && (status == 206 || (rangeParam_ && status == 200)) && w.len == expected) {
        slot.len = w.len;
        if (refreshed_ && osGetTime() - refreshedAt_ > 60000) refreshed_ = 0;  // (a long video may need more than 3)
        return true;
    }
    LightLock_Lock(&lock_);
    if (rc != CURLE_OK) error_ = curl_easy_strerror(rc);
    else if (status != 206 && !(rangeParam_ && status == 200)) error_ = "video server replied HTTP " + std::to_string(status);
    else error_ = "incomplete download";
    LightLock_Unlock(&lock_);
    // YouTube's link stopped being accepted part-way (HTTP 403 after minutes of playing): a new one for the same
    // file, then this piece again (run() tries it up to 4 times).
    if (rc == CURLE_OK && status == 403 && refreshed_ < 3 && isGooglevideo(origUrl_) && !quit_) {
        ++refreshed_;
        const u64 t0 = osGetTime();
        std::string fresh = youtube::freshLink(origUrl_, quit_);
        refreshedAt_ = osGetTime();
        applog::log("net: HTTP 403 at %lld KB: %s (%llu ms)", (long long)(start >> 10),
                    fresh.empty() ? "no new link" : "a new link from YouTube", osGetTime() - t0);
        if (!fresh.empty() && !quit_) {
            origUrl_ = fresh;
            url_ = viaRelay(fresh);
            rangeParam_ = isGooglevideo(url_) && url_.find('?') != std::string::npos;
            return fetch(slot, block);
        }
    }
    return false;
}

// ---- HLS ----

// The read-once buffer: 4 MB (1 MB for a second stream), smaller when memory is short.
bool NetStream::allocRing() {
    for (ringSize_ = small_ ? kRing / 4 : memwatch::shortGiven() ? kRing / 2 : kRing; ringSize_ >= kRing / 16; ringSize_ /= 2) {
        ring_ = (uint8_t*)malloc(ringSize_);
        if (ring_) return true;
        struct mallinfo mi = mallinfo();
        applog::log("net: no room for a %d KB buffer (%u KB free in the heap, in pieces)", ringSize_ / 1024,
                    (unsigned)(mi.fordblks / 1024));
    }
    ringSize_ = kRing;
    return false;
}

bool NetStream::openHls(const std::string& url, std::string& err) {
    hls::Variant v;
    if (!hls::open(url, maxHeight_, v, playlist_, mediaUrl_, err)) return false;
    hlsAudio_ = v.audioUrl;
    hlsHeight_ = v.height;
    applog::log("hls: %dx%d %s, %d pieces, %s%s%s", v.width, v.height, v.codecs.c_str(), (int)playlist_.segments.size(),
                playlist_.ended ? "whole video" : "live", playlist_.initUrl.empty() ? "" : ", fMP4", v.audioUrl.empty() ? "" : ", sound apart");
    if (!allocRing()) { err = "out of memory for the network buffer"; return false; }
    hls_ = true;
    live_ = true;
    liveDone_ = false;
    writeOff_ = 0;
    error_.clear();
    url_ = mediaUrl_;
    // live: start a few pieces from the end (as players do), whole videos at the start
    hlsSeekIdx_ = playlist_.ended ? 0 : std::max(0, (int)playlist_.segments.size() - 3);
    hlsGen_ = 1;
    writerGen_ = 0;
    thread_ = startDownloadThread(hlsMain, this);
    if (!thread_) { err = "couldn't start the network thread"; close(); return false; }
    return true;
}

double NetStream::hlsSeek(double seconds) {
    if (!hls_ || !playlist_.ended) return -1;
    LightLock_Lock(&lock_);
    int idx = 0;
    const auto& segs = playlist_.segments;
    for (size_t i = 0; i < segs.size(); ++i)
        if (segs[i].start <= seconds) idx = (int)i;
    hlsSeekIdx_ = idx;
    ++hlsGen_;
    writeOff_ = pos_;  // drop what was read ahead
    liveDone_ = false;
    failed_ = false;
    double at = segs.empty() ? 0 : segs[idx].start;
    CondVar_Broadcast(&cond_);
    LightLock_Unlock(&lock_);
    return at;
}

void NetStream::hlsMain(void* arg) { static_cast<NetStream*>(arg)->hlsRun(); }

void NetStream::hlsRun() {
    CURL* c = curl_easy_init();
    if (!c) {
        LightLock_Lock(&lock_);
        failed_ = true, error_ = "curl init failed", liveDone_ = true;
        CondVar_Broadcast(&cond_);
        LightLock_Unlock(&lock_);
        return;
    }
    setCommon(c);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 0L);  // a full buffer (pause) stalls the transfer on purpose
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, liveWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, this);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, liveProgress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, (void*)&quit_);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");

    int gen = -1, idx = 0, failures = 0;
    bool initSent = false;
    long long lastSeq = playlist_.segments.empty() ? -1 : playlist_.segments.back().seq;
    LightLock_Lock(&lock_);
    while (!quit_) {
        if (gen != hlsGen_) {  // start, or a jump
            gen = hlsGen_;
            idx = hlsSeekIdx_;
            failures = 0;
            segWritten_ = 0;
        }
        if (idx >= (int)playlist_.segments.size()) {
            if (playlist_.ended) {  // the whole video is in: wait (a jump back restarts)
                liveDone_ = true;
                CondVar_Broadcast(&cond_);
                CondVar_WaitTimeout(&cond_, &lock_, 200000000LL);
                continue;
            }
            // live: look for new pieces (about every half piece length)
            std::string url = mediaUrl_;
            LightLock_Unlock(&lock_);
            std::string text, base, e;
            hls::Playlist fresh;
            bool ok = hls::fetchText(url, text, base, e) && hls::parseMedia(text, base, fresh);
            LightLock_Lock(&lock_);
            if (gen != hlsGen_) continue;
            int added = 0;
            if (ok) {
                if (fresh.ended) playlist_.ended = true;
                for (const hls::Segment& sg : fresh.segments)
                    if (sg.seq > lastSeq) {
                        playlist_.segments.push_back(sg);
                        lastSeq = sg.seq;
                        ++added;
                    }
                // keep the list short (live streams run for days)
                if (playlist_.segments.size() > 64 && idx > 32) {
                    playlist_.segments.erase(playlist_.segments.begin(), playlist_.segments.begin() + 32);
                    idx -= 32;
                }
            }
            if (!added && !playlist_.ended) {
                u64 waitNs = (u64)(std::max(1.0, std::min(10.0, playlist_.target / 2)) * 1e9);
                CondVar_WaitTimeout(&cond_, &lock_, (s64)waitNs);
            }
            continue;
        }
        bool init = !initSent && !playlist_.initUrl.empty();
        std::string url = init ? playlist_.initUrl : playlist_.segments[idx].url;
        writerGen_ = gen;
        int64_t resume = segWritten_;
        LightLock_Unlock(&lock_);

        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)resume);  // a retry continues where it broke
        CURLcode rc = curl_easy_perform(c);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);

        LightLock_Lock(&lock_);
        if (quit_) break;
        if (gen != hlsGen_) continue;
        if (idx < 3 || rc != CURLE_OK || status < 200 || status >= 300)
            applog::log("hls: piece %d%s: %s, HTTP %ld, %lld bytes", idx, init ? " (header)" : "", curl_easy_strerror(rc), status,
                        (long long)segWritten_);
        if (rc == CURLE_OK && status >= 200 && status < 300) {
            if (init) initSent = true;
            else ++idx;
            segWritten_ = 0;
            failures = 0;
            continue;
        }
        ++failures;
        if (failures >= 4) {
            if (!playlist_.ended && !init) {  // live: skip the piece
                ++idx;
                segWritten_ = 0;
                failures = 0;
                continue;
            }
            failed_ = true;
            error_ = rc != CURLE_OK ? curl_easy_strerror(rc) : "stream server replied HTTP " + std::to_string(status);
            liveDone_ = true;
            CondVar_Broadcast(&cond_);
            // wait for a jump (which retries) or the end
            while (!quit_ && gen == hlsGen_) CondVar_WaitTimeout(&cond_, &lock_, 200000000LL);
            continue;
        }
        CondVar_WaitTimeout(&cond_, &lock_, 500000000LL * failures);
    }
    liveDone_ = true;
    CondVar_Broadcast(&cond_);
    LightLock_Unlock(&lock_);
    curl_easy_cleanup(c);
}

