#include "http.h"
#include "brand.h"
#include "memwatch.h"
#include "applog.h"

#include <3ds.h>
#include <curl/curl.h>
#include <malloc.h>

namespace http {

static u32* s_socBuffer = nullptr;
// Connections, DNS and TLS sessions are shared by every request on every
// thread, so repeat requests to an addon skip the slow TLS handshake.
static CURLSH* s_share = nullptr;
static LightLock s_shareLocks[CURL_LOCK_DATA_LAST];

static void shareLock(CURL*, curl_lock_data data, curl_lock_access, void*) { LightLock_Lock(&s_shareLocks[data]); }
static void shareUnlock(CURL*, curl_lock_data data, void*) { LightLock_Unlock(&s_shareLocks[data]); }
static const size_t kSocBufferSize = 0x200000;  // room for ~20 torrent peer sockets
static const size_t kMaxBody = 6 * 1024 * 1024;
// "Load through the PC helper": the helper's address while that is on, else empty
static LightLock s_proxyLock;
static std::string s_proxy;

bool init() {
    s_socBuffer = (u32*)memalign(0x1000, kSocBufferSize);
    if (!s_socBuffer) return false;
    if (R_FAILED(socInit(s_socBuffer, kSocBufferSize))) {
        free(s_socBuffer);
        s_socBuffer = nullptr;
        return false;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return false;
    for (auto& l : s_shareLocks) LightLock_Init(&l);
    LightLock_Init(&s_proxyLock);
    s_share = curl_share_init();
    if (s_share) {
        curl_share_setopt(s_share, CURLSHOPT_LOCKFUNC, shareLock);
        curl_share_setopt(s_share, CURLSHOPT_UNLOCKFUNC, shareUnlock);
        // Not CURL_LOCK_DATA_CONNECT: a shared connection cache crashed in
        // Curl_conncache_remove_conn with posters and a list loading at once.
        curl_share_setopt(s_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(s_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    }
    return true;
}

void* shareHandle() { return s_share; }

void shutdown() {
    if (s_share) curl_share_cleanup(s_share);
    s_share = nullptr;
    curl_global_cleanup();
    if (s_socBuffer) {
        socExit();
        free(s_socBuffer);
        s_socBuffer = nullptr;
    }
}

static size_t onWrite(char* data, size_t size, size_t nmemb, void* user) {
    auto* body = static_cast<std::string*>(user);
    size_t len = size * nmemb;
    if (body->size() + len > kMaxBody) return 0;  // abort oversized responses
    if (!memwatch::grow(*body, len)) return 0;    // (out of memory: this request fails, not the app)
    body->append(data, len);
    return len;
}

static Response performOnce(const std::string& url, const std::string* postBody, const std::vector<std::string>* extra,
                            bool form) {
    Response r;
    CURL* c = curl_easy_init();
    if (!c) {
        r.error = "curl_easy_init failed";
        return r;
    }
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    if (postBody)
        headers = curl_slist_append(headers, form ? "Content-Type: application/x-www-form-urlencoded" : "Content-Type: application/json");
    if (extra)
        for (const std::string& h : *extra) headers = curl_slist_append(headers, h.c_str());

    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_USERAGENT, APP_NAME "/0.1");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_CAINFO, "romfs:/cacert.pem");
    if (s_share) curl_easy_setopt(c, CURLOPT_SHARE, s_share);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
    if (postBody) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, postBody->c_str());
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)postBody->size());
    }

    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
    // An answer is read into pieces of about its own size: one that leaves no room for that isn't used.
    unsigned used = 0, left = 0;
    if (r.body.size() > 128 * 1024 || rc == CURLE_WRITE_ERROR) memwatch::figures(used, left);
    if ((rc == CURLE_WRITE_ERROR && r.body.size() + 64 * 1024 < kMaxBody) || (used && left < r.body.size() / 1024 * 2 + 512)) {
        applog::log("http: no room for an answer of %u KB (%u KB left)", (unsigned)(r.body.size() / 1024), left);
        r.error = "not enough memory for the answer";
        r.body = std::string();
    } else if (rc != CURLE_OK) r.error = curl_easy_strerror(rc);
    else if (r.status < 200 || r.status >= 300) r.error = "HTTP " + std::to_string(r.status);
    else r.ok = true;

    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    return r;
}

// A connection that couldn't be made (the Old 3DS, with many requests at once, ran out of room for another TLS
// handshake: "SSL connect error") is tried once more, half a second later.
static Response perform(const std::string& url, const std::string* postBody, const std::vector<std::string>* extra = nullptr,
                        bool form = false) {
    Response r = performOnce(url, postBody, extra, form);
    if (r.status == 0 && (r.error == curl_easy_strerror(CURLE_SSL_CONNECT_ERROR) ||
                          r.error == curl_easy_strerror(CURLE_COULDNT_CONNECT))) {
        svcSleepThread(500000000LL);
        r = performOnce(url, postBody, extra, form);
    }
    return r;
}

void setProxy(const std::string& base) {
    LightLock_Lock(&s_proxyLock);
    if (s_proxy != base) s_proxy = base;
    LightLock_Unlock(&s_proxyLock);
}

std::string proxyBase() {
    LightLock_Lock(&s_proxyLock);
    std::string b = s_proxy;
    LightLock_Unlock(&s_proxyLock);
    return b;
}

Response get(const std::string& url) {
    std::string base = proxyBase();
    bool web = url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
    if (base.empty() || !web || url.compare(0, base.size(), base) == 0) return perform(url, nullptr);
    Response r = perform(base + "/get?u=" + escape(url), nullptr);
    if (r.status == 0) return perform(url, nullptr);  // helper gone (PC asleep...): straight there
    return r;
}

Response postJson(const std::string& url, const std::string& json) { return perform(url, &json); }

Response request(const std::string& url, const std::string* postJsonBody, const std::vector<std::string>& headers) {
    return perform(url, postJsonBody, &headers);
}

Response postForm(const std::string& url, const std::string& form, const std::vector<std::string>& headers) {
    return perform(url, &form, &headers, true);
}

std::string forLog(const std::string& url) {
    size_t at = url.find("://");
    at = at == std::string::npos ? 0 : at + 3;
    size_t end = url.find_first_of("/?#", at);
    std::string host = url.substr(at, end == std::string::npos ? std::string::npos : end - at);
    size_t sign = host.rfind('@');  // ("name:password@host")
    if (sign != std::string::npos) host.erase(0, sign + 1);
    size_t best = std::string::npos;
    for (const char* k : {"/stream/", "/catalog/", "/meta/", "/subtitles/", "/addon_catalog/", "/manifest.json"}) {
        size_t p = url.rfind(k);
        if (p != std::string::npos && p >= at && (best == std::string::npos || p > best)) best = p;
    }
    if (best == std::string::npos) return host;
    std::string what = url.substr(best, 70);
    return host + " " + what.substr(0, what.find('?'));
}

std::string escape(const std::string& segment) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char ch : segment) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out += (char)ch;
        } else {
            out += '%';
            out += hex[ch >> 4];
            out += hex[ch & 15];
        }
    }
    return out;
}

}  // namespace http
