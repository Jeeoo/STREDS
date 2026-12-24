#include "probe.h"
#include "brand.h"

#include <3ds.h>
#include <curl/curl.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <cstring>
#include <map>

#include "hls.h"
#include "http.h"
#include "applog.h"

namespace probe {

namespace {

LightLock s_lock;
CondVar s_cond;
bool s_init = false;
Thread s_thread = nullptr;
volatile bool s_quit = false;
std::vector<std::string> s_queue;
std::map<std::string, Result> s_results;
unsigned s_version = 0;

// ---- a small random-access reader over HTTP range requests (64 KB pieces, 4 kept) ----

struct Reader {
    std::string url;
    CURL* curl = nullptr;
    int64_t size = -1, pos = 0;
    bool noRange = false;
    static const int kPiece = 64 * 1024;
    struct Piece {
        int64_t index = -1;
        int len = 0;
        uint8_t data[kPiece];
    };
    Piece pieces[4];
    int next = 0, fetched = 0;
};

struct Buf {
    uint8_t* dst;
    int cap, len;
};

size_t onWrite(char* data, size_t size, size_t nmemb, void* user) {
    auto* b = static_cast<Buf*>(user);
    size_t n = size * nmemb;
    size_t k = std::min<size_t>(n, (size_t)(b->cap - b->len));
    memcpy(b->dst + b->len, data, k);
    b->len += (int)k;
    return k == n ? n : 0;  // (a server ignoring the range: stop at the piece)
}

size_t onHeader(char* data, size_t size, size_t nmemb, void* user) {
    size_t n = size * nmemb;
    if (n > 14 && strncasecmp(data, "content-range:", 14) == 0) {
        std::string line(data, n);
        size_t slash = line.find('/');
        if (slash != std::string::npos) *static_cast<int64_t*>(user) = strtoll(line.c_str() + slash + 1, nullptr, 10);
    }
    return n;
}

int progress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) { return s_quit ? 1 : 0; }

Reader::Piece* getPiece(Reader& r, int64_t index) {
    for (auto& p : r.pieces)
        if (p.index == index) return &p;
    if (++r.fetched > 48) return nullptr;  // 3 MB at most per link
    Reader::Piece& p = r.pieces[r.next];
    r.next = (r.next + 1) % 4;
    p.index = -1;
    Buf b{p.data, Reader::kPiece, 0};
    int64_t total = -1;
    char range[64];
    snprintf(range, sizeof range, "%lld-%lld", (long long)index * Reader::kPiece, (long long)(index + 1) * Reader::kPiece - 1);
    curl_easy_setopt(r.curl, CURLOPT_URL, r.url.c_str());
    curl_easy_setopt(r.curl, CURLOPT_RANGE, range);
    curl_easy_setopt(r.curl, CURLOPT_WRITEFUNCTION, onWrite);
    curl_easy_setopt(r.curl, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(r.curl, CURLOPT_HEADERFUNCTION, onHeader);
    curl_easy_setopt(r.curl, CURLOPT_HEADERDATA, &total);
    CURLcode rc = curl_easy_perform(r.curl);
    long status = 0;
    curl_easy_getinfo(r.curl, CURLINFO_RESPONSE_CODE, &status);
    if (status == 200) {  // no range requests: only the start of the file is readable
        r.noRange = true;
        if (index != 0 || b.len == 0) return nullptr;
    } else if ((rc != CURLE_OK && rc != CURLE_WRITE_ERROR) || status != 206 || b.len == 0) {
        return nullptr;
    }
    if (total > 0) r.size = total;
    p.index = index;
    p.len = b.len;
    return &p;
}

int readFn(void* opaque, uint8_t* buf, int size) {
    auto* r = static_cast<Reader*>(opaque);
    if (s_quit) return AVERROR_EXIT;
    if (r->size >= 0 && r->pos >= r->size) return AVERROR_EOF;
    Reader::Piece* p = getPiece(*r, r->pos / Reader::kPiece);
    if (!p) return AVERROR(EIO);
    int off = (int)(r->pos - p->index * Reader::kPiece);
    int n = std::min(size, p->len - off);
    if (n <= 0) return AVERROR_EOF;
    memcpy(buf, p->data + off, n);
    r->pos += n;
    return n;
}

int64_t seekFn(void* opaque, int64_t offset, int whence) {
    auto* r = static_cast<Reader*>(opaque);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return r->size;
    int64_t t = whence == SEEK_SET ? offset : whence == SEEK_CUR ? r->pos + offset : whence == SEEK_END && r->size >= 0 ? r->size + offset : -1;
    if (t < 0 || (r->noRange && t >= Reader::kPiece)) return -1;
    r->pos = t;
    return t;
}

void readHeader(const std::string& url, Result& res) {
    Reader* r = new Reader();
    r->url = url;
    r->curl = curl_easy_init();
    if (!r->curl) { res.error = "curl init failed"; delete r; return; }
    curl_easy_setopt(r->curl, CURLOPT_USERAGENT, APP_NAME "/0.2");
    curl_easy_setopt(r->curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(r->curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(r->curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(r->curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(r->curl, CURLOPT_CAINFO, "romfs:/cacert.pem");
    if (http::shareHandle()) curl_easy_setopt(r->curl, CURLOPT_SHARE, http::shareHandle());
    curl_easy_setopt(r->curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(r->curl, CURLOPT_XFERINFOFUNCTION, progress);

    const int kIo = 16 * 1024;
    uint8_t* iobuf = (uint8_t*)av_malloc(kIo);
    AVIOContext* io = iobuf ? avio_alloc_context(iobuf, kIo, 0, r, readFn, nullptr, seekFn) : nullptr;
    AVFormatContext* f = avformat_alloc_context();
    if (!io || !f) {
        res.error = "out of memory";
    } else {
        f->pb = io;
        f->flags |= AVFMT_FLAG_CUSTOM_IO;
        f->probesize = 1 << 20;
        f->max_analyze_duration = AV_TIME_BASE;
        if (avformat_open_input(&f, "probe", nullptr, nullptr) < 0) {
            f = nullptr;
            res.error = "not a video file the 3DS knows";
        } else {
            int v = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            if (v < 0 || f->streams[v]->codecpar->height <= 0) {  // (TS, AVI: found by reading a little)
                avformat_find_stream_info(f, nullptr);
                v = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            }
            if (v < 0) {
                res.error = "no picture in it";
            } else {
                AVCodecParameters* par = f->streams[v]->codecpar;
                res.width = par->width;
                res.height = par->height;
                res.codec = avcodec_get_name(par->codec_id);
                const char* name = f->iformat ? f->iformat->name : "";
                res.container = strstr(name, "mp4") ? "MP4" : strstr(name, "matroska") ? "MKV" : !strcmp(name, "mpegts") ? "TS"
                              : !strcmp(name, "avi") ? "AVI" : !strcmp(name, "moflex") ? "MOFLEX" : "";
                res.ok = res.height > 0;
                if (!res.ok) res.error = "picture size unknown";
            }
        }
    }
    if (f) avformat_close_input(&f);
    if (io) {
        av_freep(&io->buffer);
        avio_context_free(&io);
    } else if (iobuf) {
        av_free(iobuf);
    }
    curl_easy_cleanup(r->curl);
    delete r;
}

void check(const std::string& url, Result& res) {
    bool o3ds = applog::oldConsole();
    int maxH = o3ds ? 480 : 720;
    if (hls::looksLikeUrl(url)) {
        hls::Variant v;
        hls::Playlist media;
        std::string mediaUrl, err;
        if (!hls::open(url, maxH, v, media, mediaUrl, err)) {
            res.error = err;
            return;
        }
        res.container = "HLS";
        if (v.height > 0) {
            res.width = v.width, res.height = v.height, res.ok = true;
            std::string c = v.codecs;
            res.codec = c.empty() || c.find("avc") != std::string::npos ? "h264" : c.substr(0, c.find('.'));
        } else if (media.initUrl.empty() && !media.segments.empty()) {  // no sizes listed: read the first piece
            readHeader(media.segments[0].url, res);
            res.container = "HLS";
        } else {
            res.ok = true;  // fMP4 pieces without sizes: let the player find out
            res.codec = "h264";
        }
    } else {
        readHeader(url, res);
    }
    if (res.ok) res.playable = res.container == "MOFLEX" || res.codec == "mobiclip" || (res.codec == "h264" && res.height <= 720);
}

void threadMain(void*) {
    LightLock_Lock(&s_lock);
    while (!s_quit) {
        std::string url;
        while (!s_queue.empty() && url.empty()) {
            url = s_queue.front();
            s_queue.erase(s_queue.begin());
            if (s_results.count(url)) url.clear();
        }
        if (url.empty()) {
            CondVar_WaitTimeout(&s_cond, &s_lock, 500000000LL);
            continue;
        }
        LightLock_Unlock(&s_lock);
        Result res;
        check(url, res);
        if (!res.ok && !s_quit) {  // once more (a network hiccup, or memory busy while a video opened)
            svcSleepThread(2000000000LL);
            res = Result();
            check(url, res);
        }
        res.done = true;
        applog::log("probe: %s %dx%d %s %s", res.ok ? "ok" : "failed", res.width, res.height, res.codec.c_str(),
                    res.error.c_str());
        LightLock_Lock(&s_lock);
        if (!s_quit || res.ok) s_results[url] = res;
        ++s_version;
    }
    LightLock_Unlock(&s_lock);
}

}  // namespace

void request(const std::vector<std::string>& urls) {
    if (!s_init) {
        LightLock_Init(&s_lock);
        CondVar_Init(&s_cond);
        s_init = true;
    }
    LightLock_Lock(&s_lock);
    s_queue = urls;
    CondVar_Broadcast(&s_cond);
    LightLock_Unlock(&s_lock);
    if (!s_thread && !urls.empty()) {
        s_quit = false;
        s_thread = threadCreate(threadMain, nullptr, 192 * 1024, 0x38, 1, false);  // (the system core on an Old 3DS)
        if (!s_thread) s_thread = threadCreate(threadMain, nullptr, 192 * 1024, 0x38, 0, false);
    }
}

bool result(const std::string& url, Result& out) {
    if (!s_init) return false;
    LightLock_Lock(&s_lock);
    auto it = s_results.find(url);
    bool found = it != s_results.end();
    if (found) out = it->second;
    LightLock_Unlock(&s_lock);
    return found;
}

unsigned version() {
    if (!s_init) return 0;
    LightLock_Lock(&s_lock);
    unsigned v = s_version;
    LightLock_Unlock(&s_lock);
    return v;
}

void stop() {
    if (!s_thread) return;
    LightLock_Lock(&s_lock);
    s_quit = true;
    s_queue.clear();
    CondVar_Broadcast(&s_cond);
    LightLock_Unlock(&s_lock);
    threadJoin(s_thread, U64_MAX);
    threadFree(s_thread);
    s_thread = nullptr;
}

std::string label(const Result& r) {
    if (!r.ok) return "?";
    std::string t = r.height > 0 ? std::to_string(r.height) + "p" : "";  // (size not found: no "0p")
    if (!r.codec.empty() && r.codec != "h264" && r.codec != "mobiclip") {
        std::string c = r.codec;
        for (char& ch : c) ch = (char)toupper((unsigned char)ch);
        t += (t.empty() ? "" : " ") + c;
    }
    return t.empty() ? "?" : t;
}

}  // namespace probe
