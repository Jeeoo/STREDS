#include "hls.h"
#include "brand.h"

#include <curl/curl.h>

#include <cctype>
#include <cstdlib>
#include <cstring>

#include "http.h"
#include "memwatch.h"

namespace hls {

namespace {

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < text.size()) {
        size_t e = text.find('\n', i);
        if (e == std::string::npos) e = text.size();
        std::string l = text.substr(i, e - i);
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ' || l.back() == '\t')) l.pop_back();
        size_t b = 0;
        while (b < l.size() && (l[b] == ' ' || l[b] == '\t')) ++b;
        if (b < l.size()) out.push_back(l.substr(b));
        i = e + 1;
    }
    return out;
}

bool starts(const std::string& s, const char* p) { return s.compare(0, strlen(p), p) == 0; }

// Attribute NAME in an attribute list: NAME=value or NAME="value".
std::string attr(const std::string& list, const char* name) {
    size_t n = strlen(name);
    for (size_t i = 0; i < list.size();) {
        bool boundary = i == 0 || list[i - 1] == ',' || list[i - 1] == ':';
        if (boundary && list.compare(i, n, name) == 0 && i + n < list.size() && list[i + n] == '=') {
            size_t v = i + n + 1;
            if (v < list.size() && list[v] == '"') {
                size_t e = list.find('"', v + 1);
                return list.substr(v + 1, e == std::string::npos ? std::string::npos : e - v - 1);
            }
            size_t e = list.find(',', v);
            return list.substr(v, e == std::string::npos ? std::string::npos : e - v);
        }
        // skip a quoted value as a whole (commas inside CODECS="a,b")
        if (list[i] == '"') {
            size_t e = list.find('"', i + 1);
            i = e == std::string::npos ? list.size() : e + 1;
        } else {
            ++i;
        }
    }
    return "";
}

size_t onWrite(char* data, size_t size, size_t nmemb, void* user) {
    auto* s = static_cast<std::string*>(user);
    size_t n = size * nmemb;
    if (s->size() + n > 4u * 1024 * 1024 || !memwatch::grow(*s, n)) return 0;
    s->append(data, n);
    return n;
}

bool h264ish(const std::string& codecs) {
    if (codecs.empty()) return true;  // not said: try it
    std::string c = codecs;
    for (char& ch : c) ch = (char)tolower((unsigned char)ch);
    // every video codec named must be H.264 (avc1/avc3); sound codecs don't matter here
    for (const char* bad : {"hvc1", "hev1", "av01", "vp09", "vp9", "dvh1", "dvhe"})
        if (c.find(bad) != std::string::npos) return false;
    return true;
}

}  // namespace

bool looksLikeUrl(const std::string& url) {
    std::string path = url.substr(0, url.find_first_of("?#"));
    for (char& c : path) c = (char)tolower((unsigned char)c);
    return path.size() >= 5 && (path.compare(path.size() - 5, 5, ".m3u8") == 0 || path.find(".m3u8/") != std::string::npos);
}

bool isPlaylist(const std::string& text) {
    size_t i = 0;
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;  // byte order mark
    while (i < text.size() && isspace((unsigned char)text[i])) ++i;
    return text.compare(i, 7, "#EXTM3U") == 0;
}

bool isMaster(const std::string& text) { return text.find("#EXT-X-STREAM-INF") != std::string::npos; }

std::string resolveUrl(const std::string& base, const std::string& ref) {
    if (ref.find("://") != std::string::npos) return ref;
    size_t scheme = base.find("://");
    if (scheme == std::string::npos) return ref;
    if (ref.compare(0, 2, "//") == 0) return base.substr(0, scheme + 1) + ref;
    size_t hostEnd = base.find('/', scheme + 3);
    std::string origin = hostEnd == std::string::npos ? base : base.substr(0, hostEnd);
    if (!ref.empty() && ref[0] == '/') return origin + ref;
    std::string dir = base.substr(0, base.find_first_of("?#"));
    size_t slash = dir.rfind('/');
    dir = slash == std::string::npos || slash < scheme + 3 ? origin + "/" : dir.substr(0, slash + 1);
    return dir + ref;
}

bool pickVariant(const std::string& text, const std::string& baseUrl, int maxHeight, Variant& out) {
    std::vector<std::string> ls = lines(text);
    std::vector<Variant> all;
    std::vector<std::pair<std::string, std::string>> audio;  // group id -> url (default first)
    for (size_t i = 0; i < ls.size(); ++i) {
        const std::string& l = ls[i];
        if (starts(l, "#EXT-X-MEDIA:") && attr(l, "TYPE") == "AUDIO") {
            std::string uri = attr(l, "URI");
            if (uri.empty()) continue;
            std::pair<std::string, std::string> a{attr(l, "GROUP-ID"), resolveUrl(baseUrl, uri)};
            if (attr(l, "DEFAULT") == "YES") audio.insert(audio.begin(), a);
            else audio.push_back(a);
        } else if (starts(l, "#EXT-X-STREAM-INF:")) {
            Variant v;
            v.bandwidth = atol(attr(l, "BANDWIDTH").c_str());
            v.codecs = attr(l, "CODECS");
            std::string res = attr(l, "RESOLUTION");
            size_t x = res.find('x');
            if (x != std::string::npos) v.width = atoi(res.c_str()), v.height = atoi(res.c_str() + x + 1);
            std::string group = attr(l, "AUDIO");
            for (size_t k = i + 1; k < ls.size(); ++k)
                if (ls[k][0] != '#') {
                    v.url = resolveUrl(baseUrl, ls[k]);
                    i = k;
                    break;
                }
            if (!group.empty())
                for (auto& a : audio)
                    if (a.first == group) {
                        v.audioUrl = a.second;
                        break;
                    }
            if (!v.url.empty()) all.push_back(v);
        }
    }
    // (EXT-X-MEDIA lines can come after the versions: match the groups again)
    for (size_t i = 0, vi = 0; i < ls.size() && vi < all.size(); ++i)
        if (starts(ls[i], "#EXT-X-STREAM-INF:")) {
            Variant& v = all[vi++];
            std::string group = attr(ls[i], "AUDIO");
            if (v.audioUrl.empty() && !group.empty())
                for (auto& a : audio)
                    if (a.first == group) {
                        v.audioUrl = a.second;
                        break;
                    }
        }
    // Versions naming H.264 first (a playlist can offer the same size in AV1 / HEVC too, and one that names no
    // codec may be one of those): the highest that fits; then the ones naming none; AV1 / HEVC / VP9 never while
    // an H.264 one is there. Nothing fits: the smallest H.264 one (the player then says it's too large).
    auto named = [](const Variant& v) {
        std::string c = v.codecs;
        for (char& ch : c) ch = (char)tolower((unsigned char)ch);
        return c.find("avc1") != std::string::npos || c.find("avc3") != std::string::npos;
    };
    const Variant* best = nullptr;
    for (int pass = 0; pass < 2 && !best; ++pass)
        for (const Variant& v : all) {
            if (!h264ish(v.codecs) || v.height > maxHeight || (pass == 0 && !named(v))) continue;
            if (!best || v.height > best->height || (v.height == best->height && v.bandwidth > best->bandwidth)) best = &v;
        }
    for (int pass = 0; pass < 2 && !best; ++pass)  // nothing fits: the smallest (H.264 if there is one)
        for (const Variant& v : all) {
            if (pass == 0 && !h264ish(v.codecs)) continue;
            if (!best || (v.height && v.height < best->height) || (v.height == best->height && v.bandwidth < best->bandwidth)) best = &v;
        }
    if (!best) return false;
    out = *best;
    return true;
}

bool parseMedia(const std::string& text, const std::string& baseUrl, Playlist& out) {
    out = Playlist();
    long long seq = 0;
    double next = 0, dur = 0;
    for (const std::string& l : lines(text)) {
        if (starts(l, "#EXT-X-MEDIA-SEQUENCE:")) seq = atoll(l.c_str() + 22);
        else if (starts(l, "#EXT-X-TARGETDURATION:")) out.target = atof(l.c_str() + 22);
        else if (starts(l, "#EXT-X-ENDLIST")) out.ended = true;
        else if (starts(l, "#EXT-X-KEY:")) {
            std::string m = attr(l, "METHOD");
            if (!m.empty() && m != "NONE") out.encrypted = true;
        } else if (starts(l, "#EXT-X-MAP:")) {
            std::string u = attr(l, "URI");
            if (!u.empty() && out.initUrl.empty()) out.initUrl = resolveUrl(baseUrl, u);
        } else if (starts(l, "#EXTINF:")) {
            dur = atof(l.c_str() + 8);
        } else if (l[0] != '#') {
            Segment s;
            s.url = resolveUrl(baseUrl, l);
            s.start = next;
            s.duration = dur > 0 ? dur : out.target;
            s.seq = seq++;
            next += s.duration;
            out.segments.push_back(s);
            dur = 0;
        }
    }
    out.total = next;
    return !out.segments.empty();
}

bool fetchText(const std::string& url, std::string& text, std::string& finalUrl, std::string& err) {
    text.clear();
    CURL* c = curl_easy_init();
    if (!c) { err = "curl init failed"; return false; }
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, APP_NAME "/0.2");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_CAINFO, "romfs:/cacert.pem");
    if (http::shareHandle()) curl_easy_setopt(c, CURLOPT_SHARE, http::shareHandle());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &text);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    char* eff = nullptr;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    finalUrl = eff ? eff : url;
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) { err = curl_easy_strerror(rc); return false; }
    if (status < 200 || status >= 300) { err = "playlist server replied HTTP " + std::to_string(status); return false; }
    if (!isPlaylist(text)) { err = "not an HLS playlist"; return false; }
    return true;
}

bool open(const std::string& url, int maxHeight, Variant& variant, Playlist& media, std::string& mediaUrl, std::string& err) {
    std::string text, base;
    if (!fetchText(url, text, base, err)) return false;
    variant = Variant();
    if (isMaster(text)) {
        if (!pickVariant(text, base, maxHeight, variant)) { err = "the HLS playlist lists no versions"; return false; }
        if (!fetchText(variant.url, text, base, err)) return false;
    }
    mediaUrl = base;
    if (!parseMedia(text, base, media)) { err = "the HLS playlist has no pieces"; return false; }
    if (media.encrypted) { err = "encrypted HLS streams aren't supported"; return false; }
    return true;
}

}  // namespace hls
