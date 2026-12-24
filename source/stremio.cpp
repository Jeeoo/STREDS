#include "stremio.h"
#include "youtube.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <map>

#include <3ds.h>

#include "http.h"
#include "applog.h"
#include "storage.h"
#include "torrent.h"

namespace stremio {

static const char* kApi = "https://api.strem.io/api/";
static const char* kCinemeta = "https://v3-cinemeta.strem.io/manifest.json";

// maxAge > 0: answer from the SD-card cache when younger than maxAge seconds.
static bool fetchJson(const std::string& url, Json& out, std::string& err, long long maxAge = 0) {
    std::string body;
    if (maxAge > 0 && storage::cacheGet(url, maxAge, body) && Json::parse(body, out)) return true;
    u64 t0 = osGetTime();
    http::Response r = http::get(url);
    applog::log("addon: %d KB in %d ms%s (%s)", (int)(r.body.size() / 1024), (int)(osGetTime() - t0),
                http::proxyBase().empty() ? "" : " via PC", http::forLog(url).c_str());
    if (!r.ok) {
        // Offline / failing addon: an old cached copy beats nothing.
        if (maxAge > 0 && storage::cacheGet(url, 30LL * 24 * 3600, body) && Json::parse(body, out)) return true;
        err = r.error;
        return false;
    }
    if (!Json::parse(r.body, out)) { err = "bad JSON"; return false; }
    if (maxAge > 0) storage::cachePutLater(url, r.body);
    return true;
}

static bool apiCall(const std::string& method, const std::string& body, Json& result, std::string& err) {
    http::Response r = http::postJson(kApi + method, body);
    Json doc;
    if (!r.body.empty() && Json::parse(r.body, doc) && doc["error"].isObject()) {
        err = doc["error"]["message"].str("account error");
        return false;
    }
    if (!r.ok) { err = r.error; return false; }
    if (!Json::parse(r.body, doc) || !doc["result"].isObject()) { err = "unexpected API reply"; return false; }
    result = doc["result"];
    return true;
}

static std::string baseOf(const std::string& transportUrl) {
    static const std::string suffix = "/manifest.json";
    if (transportUrl.size() >= suffix.size() &&
        transportUrl.compare(transportUrl.size() - suffix.size(), suffix.size(), suffix) == 0)
        return transportUrl.substr(0, transportUrl.size() - suffix.size());
    return transportUrl;
}

static bool hasString(const Json& arr, const std::string& v) {
    for (size_t i = 0; i < arr.size(); ++i)
        if (arr[i].str() == v) return true;
    return false;
}

static bool prefixMatch(const Json& prefixes, const std::string& id) {
    if (!prefixes.isArray()) return true;  // no restriction
    for (size_t i = 0; i < prefixes.size(); ++i) {
        const std::string p = prefixes[i].str();
        if (id.compare(0, p.size(), p) == 0) return true;
    }
    return false;
}

static bool s_showAdult = false;
void setShowAdult(bool on) { s_showAdult = on; }
bool adultHidden() { return !s_showAdult; }

static std::string lowerAscii(std::string s) {
    for (char& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}

bool adultGenre(const std::string& g) {
    static const char* const kWords[] = {"adult", "adults", "erotic", "erotica", "porn", "porno", "pornography", "xxx",
                                         "hentai", "nsfw", "18+", "sex", "explicit", "jav"};
    std::string l = lowerAscii(g);
    while (!l.empty() && l.back() == ' ') l.pop_back();
    while (!l.empty() && l[0] == ' ') l.erase(0, 1);
    for (const char* w : kWords)
        if (l == w) return true;
    return false;
}

bool adultAddon(const Addon& a) {
    if (a.manifest["behaviorHints"]["adult"].boolean(false)) return true;
    // (not every adult addon sets the hint: its name or id gives it away; whole-word-ish pieces only, so "Adult Swim"
    // or "Sussex" stay)
    static const char* const kPieces[] = {"porn", "xxx", "nsfw", "hentai", "18+", "onlyfans"};
    const std::string s = lowerAscii(a.name + " " + a.manifest["id"].str());
    for (const char* p : kPieces)
        if (s.find(p) != std::string::npos) return true;
    return false;
}

static bool providesAny(const Json& manifest, const std::string& resource, const std::string& type, const std::string& id);

// Stremio's own "Local Files" addon, in every account, is on the computer Stremio runs on ("http://127.0.0.1:11470/..."):
// asked from here that's the 3DS itself, which never answers. (Pages loaded through the PC helper: the PC is asked.)
static bool onThePcOnly(const Addon& a) {
    const size_t at = a.baseUrl.find("://");
    if (at == std::string::npos) return false;
    if (a.baseUrl.compare(at + 3, 9, "127.0.0.1") != 0 && a.baseUrl.compare(at + 3, 9, "localhost") != 0) return false;
    return http::proxyBase().empty();
}

bool Addon::provides(const std::string& resource, const std::string& type, const std::string& id) const {
    if (!s_showAdult && adultAddon(*this)) return false;
    return providesAny(manifest, resource, type, id) && !onThePcOnly(*this);
}

bool hiddenAdultTitle(const std::vector<Addon>& addons, const MetaItem& m) {
    if (s_showAdult) return false;
    for (const std::string& g : m.genres)
        if (adultGenre(g)) return true;
    bool adultKnows = false, otherKnows = false;
    for (const Addon& a : addons) {
        if (!providesAny(a.manifest, "meta", m.type, m.id) && !providesAny(a.manifest, "stream", m.type, m.id)) continue;
        (adultAddon(a) ? adultKnows : otherKnows) = true;
    }
    return adultKnows && !otherKnows;
}

static bool providesAny(const Json& manifest, const std::string& resource, const std::string& type, const std::string& id) {
    const Json& resources = manifest["resources"];
    for (size_t i = 0; i < resources.size(); ++i) {
        const Json& r = resources[i];
        if (r.isString()) {
            if (r.s != resource) continue;
            return hasString(manifest["types"], type) && prefixMatch(manifest["idPrefixes"], id);
        }
        if (r["name"].str() != resource) continue;
        const Json& types = r["types"].isArray() ? r["types"] : manifest["types"];
        const Json& prefixes = r["idPrefixes"].isArray() ? r["idPrefixes"] : manifest["idPrefixes"];
        return hasString(types, type) && prefixMatch(prefixes, id);
    }
    return false;
}

static Addon makeAddon(const std::string& transportUrl, const Json& manifest) {
    Addon a;
    a.transportUrl = transportUrl;
    a.baseUrl = baseOf(transportUrl);
    a.manifest = manifest;
    a.name = manifest["name"].str(a.baseUrl);
    return a;
}

bool login(const std::string& email, const std::string& password, std::string& authKey, std::string& err) {
    std::string body = "{\"type\":\"Login\",\"email\":" + Json::quote(email) +
                       ",\"password\":" + Json::quote(password) + ",\"facebook\":false}";
    Json result;
    if (!apiCall("login", body, result, err)) return false;
    authKey = result["authKey"].str();
    if (authKey.empty()) { err = "no authKey in reply"; return false; }
    return true;
}

static std::string addonEntry(const Addon& a) {
    return "{\"transportUrl\":" + Json::quote(a.transportUrl) + ",\"transportName\":\"http\",\"manifest\":" +
           a.manifest.dump() + (a.flags.isObject() ? ",\"flags\":" + a.flags.dump() : std::string()) + "}";
}

bool fetchAccountAddons(const std::string& authKey, std::vector<Addon>& out, std::string& err) {
    std::string body = "{\"type\":\"AddonCollectionGet\",\"authKey\":" + Json::quote(authKey) + ",\"update\":true}";
    Json result;
    if (!apiCall("addonCollectionGet", body, result, err)) return false;
    const Json& addons = result["addons"];
    out.clear();
    for (size_t i = 0; i < addons.size(); ++i) {
        const Json& a = addons[i];
        std::string url = a["transportUrl"].str();
        if (url.compare(0, 4, "http") != 0 || !a["manifest"].isObject()) continue;
        out.push_back(makeAddon(url, a["manifest"]));
        out.back().flags = a["flags"];
    }
    if (out.empty()) { err = "account has no HTTP addons"; return false; }
    return true;
}

std::string addonsToJson(const std::vector<Addon>& addons) {
    std::string out = "[";
    for (size_t i = 0; i < addons.size(); ++i) out += std::string(i ? ",\n" : "\n") + addonEntry(addons[i]);
    return out + "\n]\n";
}

static bool sameUrls(const std::vector<Addon>& a, const std::vector<Addon>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].transportUrl != b[i].transportUrl) return false;
    return true;
}

static bool setCollection(const std::string& authKey, const std::vector<Addon>& addons, std::string& err) {
    std::string list = "[";
    for (size_t i = 0; i < addons.size(); ++i) list += std::string(i ? "," : "") + addonEntry(addons[i]);
    list += "]";
    std::string body = "{\"type\":\"AddonCollectionSet\",\"authKey\":" + Json::quote(authKey) + ",\"addons\":" + list + "}";
    Json result;
    return apiCall("addonCollectionSet", body, result, err);
}

bool setAccountAddons(const std::string& authKey, const std::vector<Addon>& addons, const std::vector<Addon>& before,
                      std::string& err) {
    if (addons.empty()) { err = "an account needs at least one addon"; return false; }
    if (!setCollection(authKey, addons, err)) return false;
    std::vector<Addon> now;
    std::string e2;
    if (fetchAccountAddons(authKey, now, e2) && sameUrls(now, addons)) return true;
    applog::log("addons: the account's list didn't match after the change (%s): putting it back", e2.c_str());
    std::string e3;
    if (!before.empty()) setCollection(authKey, before, e3);
    err = "the account didn't take the change (put back as it was)";
    return false;
}

const char* const kOfficialAddons = "https://api.strem.io/addonsofficialcollection.json";
const char* const kCommunityAddons = "https://api.strem.io/addonscollection.json";

bool fetchAddonList(const std::string& url, std::vector<Addon>& out, std::string& err) {
    Json j;
    if (!fetchJson(url, j, err, 24 * 3600)) return false;
    if (!j.isArray()) { err = "unexpected addon list"; return false; }
    out.clear();
    for (size_t i = 0; i < j.size(); ++i) {
        std::string u = j[i]["transportUrl"].str();
        if (u.compare(0, 4, "http") != 0 || !j[i]["manifest"].isObject()) continue;
        out.push_back(makeAddon(u, j[i]["manifest"]));
    }
    return true;
}

bool needsSetup(const Json& manifest) { return manifest["behaviorHints"]["configurationRequired"].boolean(false); }

static const char* kWebAddons = "https://stremio-addons.net";
// The site keeps adult (18+) addons out of its lists unless its "Show adult" toggle is on (remembered in a cookie).
static const char* kWebAdultCookie = "Cookie: show-nsfw=1";

static std::string urlEncode(const std::string& v) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : v) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else if (c == ' ') out += '+';
        else out += '%', out += hex[c >> 4], out += hex[c & 15];
    }
    return out;
}

// The JSON object starting at text[at] ('{'), braces counted outside strings; "" if it doesn't close.
static std::string objectAt(const std::string& text, size_t at) {
    int depth = 0;
    bool str = false;
    for (size_t i = at; i < text.size(); ++i) {
        char c = text[i];
        if (str) {
            if (c == '\\') ++i;
            else if (c == '"') str = false;
        } else if (c == '"') {
            str = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            if (--depth == 0) return text.substr(at, i - at + 1);
        }
    }
    return "";
}

// The site's pages as React data ("RSC: 1": ~70 KB a page instead of ~130 KB of HTML, and its addon cards carry
// each addon's manifest as JSON: {"href":"/addons/<slug>", ... {"manifest":{...}}}).
static bool webPage(const std::string& url, std::string& body, std::string& err, bool adult = false) {
    u64 t0 = osGetTime();
    std::vector<std::string> headers = {"RSC: 1"};
    if (adult) headers.push_back(kWebAdultCookie);
    http::Response r = http::request(url, nullptr, headers);
    applog::log("addons: %d KB in %d ms (%s)", (int)(r.body.size() / 1024), (int)(osGetTime() - t0), url.c_str());
    if (!r.ok) { err = r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error; return false; }
    body = std::move(r.body);
    return true;
}

bool searchWebAddons(const std::string& query, int page, bool adult, std::vector<WebAddon>& out, std::string& err,
                     const std::string& category) {
    std::string url = std::string(kWebAddons) + "/addons?page=" + std::to_string(page);
    if (!category.empty()) url += "&categories=" + urlEncode(category);
    if (!query.empty()) url += "&query=" + urlEncode(query);
    std::string body;
    if (!webPage(url, body, err, adult)) return false;
    out.clear();
    static const std::string href = "\"href\":\"/addons/", key = "{\"manifest\":";
    size_t at = 0;
    while ((at = body.find(href, at)) != std::string::npos) {
        at += href.size();
        size_t end = body.find('"', at);
        if (end == std::string::npos) break;
        std::string slug = body.substr(at, end - at);
        size_t m = body.find(key, end), next = body.find(href, end);
        if (m == std::string::npos || (next != std::string::npos && m > next)) continue;  // a link without a card
        std::string obj = objectAt(body, m + key.size());
        Json manifest;
        if (obj.empty() || !Json::parse(obj, manifest) || !manifest.isObject()) continue;
        bool dup = false;
        for (const WebAddon& w : out)
            if (w.slug == slug) dup = true;
        if (dup) continue;
        out.push_back({slug, manifest});
        at = m + obj.size();
    }
    if (out.empty() && page == 1) { err = query.empty() ? "the site listed no addons" : "no addons found"; return false; }
    return true;
}

std::vector<std::string> webAddonCategories() {
    static std::vector<std::string> cached;  // (only ever read and written by the one addon job at a time)
    if (!cached.empty()) return cached;
    std::string body, err;
    if (webPage(std::string(kWebAddons) + "/addons?page=1", body, err)) {
        static const std::string key = "\"categories\":[";
        size_t at = body.find(key);
        if (at != std::string::npos) {
            size_t end = body.find(']', at);
            Json list;
            if (end != std::string::npos && Json::parse(body.substr(at + key.size() - 1, end - at - key.size() + 2), list) && list.isArray())
                for (size_t i = 0; i < list.size(); ++i)
                    if (list[i].isString() && !list[i].str().empty()) cached.push_back(list[i].str());
        }
    }
    if (cached.empty()) {
        for (const char* c : {"anime", "asian drama", "bollywood", "debrid support", "http streams", "live tv", "metadata", "misc",
                              "movies", "music", "radios", "subtitles", "torrents", "tracking", "tv shows", "usenet"})
            cached.push_back(c);
        std::vector<std::string> out = cached;
        cached.clear();  // (try the site again next time)
        return out;
    }
    return cached;
}

bool webAddonLink(const std::string& slug, std::string& manifestUrl, std::string& err) {
    std::string body;
    if (!webPage(std::string(kWebAddons) + "/addons/" + slug, body, err)) return false;
    static const std::string key = "\"manifestUrl\":\"";
    size_t at = body.find(key);  // the first is the addon's own (others after it are copies hosted elsewhere)
    if (at == std::string::npos) { err = "the site gives no install link for it"; return false; }
    at += key.size();
    size_t end = body.find('"', at);
    if (end == std::string::npos) { err = "the site gives no install link for it"; return false; }
    manifestUrl = body.substr(at, end - at);
    return true;
}

bool addonsFromJson(const std::string& text, std::vector<Addon>& out) {
    Json j;
    if (!Json::parse(text, j) || !j.isArray()) return false;
    out.clear();
    for (size_t i = 0; i < j.size(); ++i)
        if (j[i]["manifest"].isObject()) {
            out.push_back(makeAddon(j[i]["transportUrl"].str(), j[i]["manifest"]));
            out.back().flags = j[i]["flags"];
        }
    return !out.empty();
}

bool fetchDefaultAddons(std::vector<Addon>& out, std::string& err) {
    Json manifest;
    if (!fetchJson(kCinemeta, manifest, err, 24 * 3600)) return false;
    out.clear();
    out.push_back(makeAddon(kCinemeta, manifest));
    return true;
}

bool fetchAddonByLink(const std::string& link, Addon& out, std::string& err) {
    std::string url = link;
    while (!url.empty() && isspace((unsigned char)url.back())) url.pop_back();
    size_t lead = 0;
    while (lead < url.size() && isspace((unsigned char)url[lead])) ++lead;
    url = url.substr(lead);
    if (url.empty()) { err = "no link given"; return false; }
    if (url.compare(0, 10, "stremio://") == 0) url = "https://" + url.substr(10);
    if (url.find("://") == std::string::npos) url = "https://" + url;
    if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0) {
        err = "the link must start with https://, http:// or stremio://";
        return false;
    }
    static const std::string suffix = "/manifest.json";
    if (url.size() < suffix.size() || url.compare(url.size() - suffix.size(), suffix.size(), suffix) != 0) {
        while (!url.empty() && url.back() == '/') url.pop_back();
        url += suffix;
    }
    Json manifest;
    if (!fetchJson(url, manifest, err)) {
        if (err == "bad JSON") err = "that page isn't a Stremio addon (no manifest.json there)";
        return false;
    }
    if (!manifest.isObject() || !manifest["id"].isString() || !manifest["resources"].isArray()) {
        err = "that page isn't a Stremio addon (no addon manifest there)";
        return false;
    }
    out = makeAddon(url, manifest);
    return true;
}

std::vector<Catalog> listCatalogs(const std::vector<Addon>& addons) {
    std::vector<Catalog> out;
    for (size_t a = 0; a < addons.size(); ++a) {
        if (!s_showAdult && adultAddon(addons[a])) continue;  // (Show NSFW content off)
        const Json& cats = addons[a].manifest["catalogs"];
        for (size_t i = 0; i < cats.size(); ++i) {
            const Json& c = cats[i];
            Catalog cat;
            // Extras: "genre" (filter), "skip" (paging), "search" (search only).
            // Old-style manifests list them in extraSupported / extraRequired.
            bool unsupportedRequired = false;
            const Json& extra = c["extra"];
            for (size_t e = 0; e < extra.size(); ++e) {
                std::string name = extra[e]["name"].str();
                bool req = extra[e]["isRequired"].boolean();
                if (name == "genre") {
                    const Json& opts = extra[e]["options"];
                    for (size_t o = 0; o < opts.size(); ++o)
                        if (opts[o].isString()) cat.genres.push_back(opts[o].s);
                    cat.genreRequired = req;
                } else if (name == "skip") {
                    cat.hasSkip = true;
                } else if (req) {
                    unsupportedRequired = true;  // search-only and other input-only catalogs
                }
            }
            const Json& reqOld = c["extraRequired"];
            for (size_t e = 0; e < reqOld.size(); ++e) {
                if (reqOld[e].str() == "genre") cat.genreRequired = true;
                else unsupportedRequired = true;
            }
            const Json& supOld = c["extraSupported"];
            for (size_t e = 0; e < supOld.size(); ++e)
                if (supOld[e].str() == "skip") cat.hasSkip = true;
            if (cat.genres.empty() && c["genres"].isArray())
                for (size_t o = 0; o < c["genres"].size(); ++o) cat.genres.push_back(c["genres"][o].str());
            if (unsupportedRequired || (cat.genreRequired && cat.genres.empty())) continue;
            cat.addon = a;
            cat.type = c["type"].str();
            cat.id = c["id"].str();
            cat.name = c["name"].str(cat.id);
            if (!cat.type.empty() && !cat.id.empty()) out.push_back(cat);
        }
    }
    return out;
}

// Stremio's image server has a backdrop and a logo for most IMDb titles ("tt...").
static std::string metahub(const char* kind, const std::string& id);
std::string metahubImage(const char* kind, const std::string& id) { return metahub(kind, id); }

static std::string metahub(const char* kind, const std::string& id) {
    if (id.compare(0, 2, "tt") != 0) return "";
    size_t end = id.find(':');
    return std::string("https://images.metahub.space/") + kind + "/medium/" + id.substr(0, end) + "/img";
}

static void parseMetas(const Json& metas, const std::string& defType, std::vector<MetaItem>& out) {
    for (size_t i = 0; i < metas.size(); ++i) {
        const Json& m = metas[i];
        MetaItem it;
        it.id = m["id"].str();
        it.type = m["type"].str(defType);
        it.name = m["name"].str(it.id);
        it.year = m["releaseInfo"].isString() ? m["releaseInfo"].s
                  : m["year"].isNull()        ? ""
                                              : m["year"].str(std::to_string((int)m["year"].num()));
        it.description = m["description"].str();
        it.poster = m["poster"].str();
        it.background = m["background"].str();
        if (it.background.empty()) it.background = metahub("background", it.id);
        it.logo = m["logo"].str();
        if (it.logo.empty()) it.logo = metahub("logo", it.id);
        const Json& g = m["genres"].size() ? m["genres"] : m["genre"];
        for (size_t k = 0; k < g.size(); ++k)
            if (g[k].isString()) it.genres.push_back(g[k].s);
        const Json& links = m["links"];  // (newer Cinemeta: genres as links)
        for (size_t k = 0; k < links.size(); ++k)
            if (links[k]["category"].str() == "Genres" && !links[k]["name"].str().empty())
                it.genres.push_back(links[k]["name"].str());
        if (it.id.empty()) continue;
        if (!s_showAdult) {  // (Show NSFW content off: titles marked adult are left out)
            bool adult = m["adult"].boolean(false);
            for (const std::string& gn : it.genres) adult = adult || adultGenre(gn);
            if (adult) continue;
        }
        out.push_back(it);
    }
}

bool fetchCatalog(const std::vector<Addon>& addons, const Catalog& c, const std::string& genre, int skip,
                  std::vector<MetaItem>& out, std::string& err) {
    std::string extras;
    if (!genre.empty()) extras = "genre=" + http::escape(genre);
    if (skip > 0) extras += (extras.empty() ? "" : "&") + std::string("skip=") + std::to_string(skip);
    std::string url = addons[c.addon].baseUrl + "/catalog/" + http::escape(c.type) + "/" + http::escape(c.id) +
                      (extras.empty() ? "" : "/" + extras) + ".json";
    Json doc;
    if (!fetchJson(url, doc, err, 6 * 3600)) return false;  // catalog pages: 6 h
    parseMetas(doc["metas"], c.type, out);
    return true;
}

typedef SearchCatalogInfo SearchCatalog;

static std::vector<SearchCatalog> searchCatalogs(const std::vector<Addon>& addons) {
    std::vector<SearchCatalog> out;
    for (size_t a = 0; a < addons.size(); ++a) {
        if (!s_showAdult && adultAddon(addons[a])) continue;  // (Show NSFW content off)
        const Json& cats = addons[a].manifest["catalogs"];
        for (size_t i = 0; i < cats.size(); ++i) {
            const Json& c = cats[i];
            bool search = false, otherRequired = false;
            SearchCatalog sc;
            for (size_t e = 0; e < c["extra"].size(); ++e) {
                std::string name = c["extra"][e]["name"].str();
                bool req = c["extra"][e]["isRequired"].boolean();
                if (name == "search") search = true;
                if (req && name == "genre") sc.genreRequired = true;
                else if (req && name != "skip") otherRequired = true;  // (search-only catalogs: can't browse)
                if (name == "genre") {
                    sc.genreExtra = true;
                    const Json& opts = c["extra"][e]["options"];
                    for (size_t o = 0; o < opts.size(); ++o)
                        if (opts[o].isString()) sc.genres.push_back(opts[o].s);
                }
            }
            for (size_t e = 0; e < c["extraSupported"].size(); ++e) {
                if (c["extraSupported"][e].str() == "search") search = true;
                if (c["extraSupported"][e].str() == "genre") sc.genreExtra = true;
            }
            for (size_t e = 0; e < c["extraRequired"].size(); ++e) {
                if (c["extraRequired"][e].str() == "genre") sc.genreRequired = true;
                else otherRequired = true;
            }
            if (sc.genres.empty() && c["genres"].isArray())
                for (size_t o = 0; o < c["genres"].size(); ++o) sc.genres.push_back(c["genres"][o].str());
            sc.canSearch = search;
            sc.canBrowse = !otherRequired && (!sc.genreRequired || !sc.genres.empty());
            if (!sc.canSearch && !sc.canBrowse) continue;
            sc.addon = a;
            sc.type = c["type"].str();
            sc.id = c["id"].str();
            sc.name = c["name"].str(sc.id);
            out.push_back(sc);
        }
    }
    return out;
}

std::vector<SearchCatalogInfo> searchCatalogList(const std::vector<Addon>& addons) { return searchCatalogs(addons); }

bool hasSearch(const std::vector<Addon>& addons) {
    for (const SearchCatalog& c : searchCatalogs(addons))
        if (c.canSearch || c.canBrowse) return true;
    return false;
}

size_t searchCatalogCount(const std::vector<Addon>& addons) { return searchCatalogs(addons).size(); }

bool searchCatalog(const std::vector<Addon>& addons, size_t index, const std::string& query, std::vector<MetaItem>& out,
                   std::string& err, const std::string& genre) {
    out.clear();
    std::vector<SearchCatalog> cats = searchCatalogs(addons);
    if (index >= cats.size()) { err = "no such catalog"; return false; }
    const SearchCatalog& c = cats[index];
    std::string g = !genre.empty() && c.genreExtra ? "genre=" + http::escape(genre) : std::string();
    std::string url;
    if (query.empty()) {  // browse: the catalog's first page (with the genre, if it takes one)
        if (!c.canBrowse || (c.genreRequired && g.empty())) { err = "needs a name"; return false; }
        url = addons[c.addon].baseUrl + "/catalog/" + http::escape(c.type) + "/" + http::escape(c.id) +
              (g.empty() ? "" : "/" + g) + ".json";
    } else {
        if (!c.canSearch) { err = "can't search"; return false; }
        url = addons[c.addon].baseUrl + "/catalog/" + http::escape(c.type) + "/" + http::escape(c.id) +
              "/search=" + http::escape(query) + (g.empty() ? "" : "&" + g) + ".json";
    }
    Json doc;
    if (!fetchJson(url, doc, err, 3600)) return false;
    parseMetas(doc["metas"], c.type, out);
    return true;
}

bool search(const std::vector<Addon>& addons, const std::string& query, std::vector<MetaItem>& out, std::string& err) {
    out.clear();
    std::vector<SearchCatalog> cats = searchCatalogs(addons);
    if (cats.empty()) { err = "none of your addons support search"; return false; }
    int ok = 0;
    for (const SearchCatalog& c : cats) {
        if (!c.canSearch) continue;
        std::string url = addons[c.addon].baseUrl + "/catalog/" + http::escape(c.type) + "/" + http::escape(c.id) +
                          "/search=" + http::escape(query) + ".json";
        Json doc;
        std::string e;
        if (!fetchJson(url, doc, e, 3600)) { err = e; continue; }
        ++ok;
        std::vector<MetaItem> found;
        parseMetas(doc["metas"], c.type, found);
        for (MetaItem& m : found) {
            bool dup = false;
            for (const MetaItem& o : out)
                if (o.id == m.id && o.type == m.type) dup = true;
            if (!dup) out.push_back(m);
        }
    }
    if (!ok) return false;
    err.clear();
    return true;
}

bool fetchLibrary(const std::string& authKey, std::vector<MetaItem>& out, std::string& err) {
    std::string body = "{\"authKey\":" + Json::quote(authKey) +
                       ",\"collection\":\"libraryItem\",\"ids\":[],\"all\":true}";
    http::Response r = http::postJson(std::string(kApi) + "datastoreGet", body);
    Json doc;
    if (!r.ok) { err = r.error; return false; }
    if (!Json::parse(r.body, doc)) { err = "bad JSON"; return false; }
    if (doc["error"].isObject()) { err = doc["error"]["message"].str("library error"); return false; }
    const Json& items = doc["result"];
    std::vector<std::pair<std::string, MetaItem>> list;
    for (size_t i = 0; i < items.size(); ++i) {
        const Json& it = items[i];
        if (it["removed"].boolean() || it["temp"].boolean()) continue;
        MetaItem m;
        m.id = it["_id"].str();
        m.type = it["type"].str();
        m.name = it["name"].str(m.id);
        m.poster = it["poster"].str();
        m.year = it["year"].isString() ? it["year"].s : "";
        const Json& st = it["state"];
        m.resumeVideoId = st["video_id"].str();
        m.resumeSeconds = st["timeOffset"].num() / 1000.0;
        m.durationSeconds = st["duration"].num() / 1000.0;
        m.lastWatched = st["lastWatched"].str();
        m.timesWatched = (int)st["timesWatched"].num();
        m.watched = m.timesWatched > 0 || st["flaggedWatched"].num() > 0;
        if (!m.id.empty() && !m.type.empty()) list.push_back({it["_mtime"].str(), m});
    }
    std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    out.clear();
    for (auto& p : list) out.push_back(p.second);
    return true;
}

// ---- library writes (collection "libraryItem", as stremio-core's LibraryItem) ----

static std::string isoNow() {
    time_t t = time(nullptr);
    struct tm g;
    gmtime_r(&t, &g);
    char buf[40];
    strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S.000Z", &g);
    return buf;
}

static Json jStr(const std::string& v) { Json j; j.type = Json::String; j.s = v; return j; }
static Json jNum(double v) { Json j; j.type = Json::Number; j.n = v; return j; }
static Json jBool(bool v) { Json j; j.type = Json::Bool; j.b = v; return j; }
static Json jObj() { Json j; j.type = Json::Object; return j; }

static void jSet(Json& o, const std::string& key, const Json& v) {
    o.type = Json::Object;
    for (auto& kv : o.obj)
        if (kv.first == key) { kv.second = v; return; }
    o.obj.push_back({key, v});
}

// The title's library item as stored (or a fresh one).
static bool libraryGetItem(const std::string& authKey, const MetaItem& m, Json& item, std::string& err) {
    std::string body = "{\"authKey\":" + Json::quote(authKey) + ",\"collection\":\"libraryItem\",\"ids\":[" +
                       Json::quote(m.id) + "],\"all\":false}";
    http::Response r = http::postJson(std::string(kApi) + "datastoreGet", body);
    Json doc;
    if (!r.ok) { err = r.error; return false; }
    if (!Json::parse(r.body, doc)) { err = "bad JSON"; return false; }
    if (doc["error"].isObject()) { err = doc["error"]["message"].str("library error"); return false; }
    const Json& res = doc["result"];
    for (size_t i = 0; i < res.size(); ++i)
        if (res[i]["_id"].str() == m.id) { item = res[i]; return true; }
    // New: the fields stremio-core writes.
    std::string now = isoNow();
    item = jObj();
    jSet(item, "_id", jStr(m.id));
    jSet(item, "name", jStr(m.name));
    jSet(item, "type", jStr(m.type));
    jSet(item, "poster", jStr(m.poster));
    jSet(item, "posterShape", jStr("poster"));
    jSet(item, "removed", jBool(true));
    jSet(item, "temp", jBool(false));
    jSet(item, "_ctime", jStr(now));
    jSet(item, "_mtime", jStr(now));
    Json st = jObj();
    jSet(st, "lastWatched", jStr(now));
    jSet(st, "timeWatched", jNum(0));
    jSet(st, "timeOffset", jNum(0));
    jSet(st, "overallTimeWatched", jNum(0));
    jSet(st, "timesWatched", jNum(0));
    jSet(st, "flaggedWatched", jNum(0));
    jSet(st, "duration", jNum(0));
    jSet(st, "video_id", Json());
    jSet(st, "watched", Json());
    jSet(st, "noNotif", jBool(false));
    jSet(item, "state", st);
    Json bh = jObj();
    jSet(bh, "defaultVideoId", Json());
    jSet(bh, "featuredVideoId", Json());
    jSet(bh, "hasScheduledVideos", jBool(false));
    jSet(item, "behaviorHints", bh);
    jSet(item, "_new", jBool(true));
    return true;
}

static bool libraryPutItem(const std::string& authKey, Json item, std::string& err) {
    for (size_t i = 0; i < item.obj.size(); ++i)
        if (item.obj[i].first == "_new") { item.obj.erase(item.obj.begin() + i); break; }
    jSet(item, "_mtime", jStr(isoNow()));
    std::string body = "{\"authKey\":" + Json::quote(authKey) + ",\"collection\":\"libraryItem\",\"changes\":[" +
                       item.dump() + "]}";
    http::Response r = http::postJson(std::string(kApi) + "datastorePut", body);
    Json doc;
    if (!r.ok) { err = r.error; return false; }
    if (!Json::parse(r.body, doc)) { err = "bad JSON"; return false; }
    if (doc["error"].isObject()) { err = doc["error"]["message"].str("library error"); return false; }
    return true;
}

bool librarySet(const std::string& authKey, const MetaItem& m, bool add, std::string& err) {
    Json item;
    if (!libraryGetItem(authKey, m, item, err)) return false;
    jSet(item, "removed", jBool(!add));
    if (add) jSet(item, "temp", jBool(false));
    return libraryPutItem(authKey, item, err);
}

bool librarySaveProgress(const std::string& authKey, const MetaItem& m, const std::string& videoId, double position,
                         double duration, std::string& err) {
    Json item;
    if (!libraryGetItem(authKey, m, item, err)) return false;
    if (item["_new"].boolean()) {  // not in the library: a hidden item, like the Stremio apps make
        jSet(item, "removed", jBool(true));
        jSet(item, "temp", jBool(true));
    }
    Json st = item["state"];
    if (!st.isObject()) st = jObj();
    jSet(st, "timeOffset", jNum(std::floor(position * 1000)));
    jSet(st, "duration", jNum(std::floor(duration * 1000)));
    jSet(st, "video_id", jStr(videoId));
    jSet(st, "lastWatched", jStr(isoNow()));
    if (duration > 0 && position > duration * 0.9) {
        jSet(st, "timesWatched", jNum(st["timesWatched"].num() + 1));
        jSet(st, "timeOffset", jNum(0));
    }
    jSet(item, "state", st);
    return libraryPutItem(authKey, item, err);
}

bool libraryRewind(const std::string& authKey, const MetaItem& m, std::string& err) {
    Json item;
    if (!libraryGetItem(authKey, m, item, err)) return false;
    if (item["_new"].boolean()) return true;  // the account never had it
    Json st = item["state"];
    if (!st.isObject()) st = jObj();
    jSet(st, "timeOffset", jNum(0));
    jSet(item, "state", st);
    return libraryPutItem(authKey, item, err);
}

bool fetchEpisodes(const std::vector<Addon>& addons, const MetaItem& item, std::vector<Episode>& out, std::string& err) {
    MetaDetails d;
    if (!fetchDetails(addons, item, d, err)) return false;
    out = std::move(d.episodes);
    return true;
}

bool fetchDetails(const std::vector<Addon>& addons, const MetaItem& item, MetaDetails& det, std::string& err) {
    err = "no addon provides metadata for this item";
    bool series = item.type == "series" || item.type == "anime";
    for (const Addon& a : addons) {
        if (!a.provides("meta", item.type, item.id)) continue;
        Json doc;
        std::string url = a.baseUrl + "/meta/" + http::escape(item.type) + "/" + http::escape(item.id) + ".json";
        if (!fetchJson(url, doc, err, 12 * 3600)) continue;  // episode lists: 12 h
        const Json& meta = doc["meta"];
        if (!s_showAdult) {  // (a title reached some other way: a link, the history)
            bool adult = meta["adult"].boolean(false);
            const Json& gs = meta["genres"].size() ? meta["genres"] : meta["genre"];
            for (size_t i = 0; i < gs.size(); ++i) adult = adult || adultGenre(gs[i].str());
            const Json& ls = meta["links"];
            for (size_t i = 0; i < ls.size(); ++i)
                if (ls[i]["category"].str() == "Genres") adult = adult || adultGenre(ls[i]["name"].str());
            if (adult) {
                err = "it's marked adult (Show NSFW content is off, Settings > Addons)";
                return false;
            }
        }
        det.description = meta["description"].str();
        det.background = meta["background"].str();
        if (det.background.empty()) det.background = metahub("background", item.id);
        if (det.background.empty()) det.background = metahub("background", meta["imdb_id"].str());
        if (det.background.empty() && item.id.compare(0, 6, "kitsu:") == 0) {  // anime: by its IMDb id (17 of 18 tried had one)
            Json ids;
            std::string e, num = item.id.substr(6, item.id.find(':', 6) - 6);
            if (fetchJson("https://arm.haglund.dev/api/v2/ids?source=kitsu&id=" + num, ids, e, 7 * 24 * 3600))
                det.background = metahub("background", ids["imdb"].str());
        }
        det.poster = meta["poster"].str();
        det.logo = meta["logo"].str();
        if (det.logo.empty()) det.logo = metahub("logo", item.id);
        det.releaseInfo = meta["releaseInfo"].str(meta["year"].str());
        det.runtime = meta["runtime"].str();
        det.rating = meta["imdbRating"].str();
        det.genres.clear();
        det.cast.clear();
        const Json& g = meta["genres"].size() ? meta["genres"] : meta["genre"];
        for (size_t i = 0; i < g.size() && det.genres.size() < 3; ++i)
            if (!g[i].str().empty()) det.genres.push_back(g[i].str());
        const Json& c = meta["cast"];
        for (size_t i = 0; i < c.size() && det.cast.size() < 3; ++i)
            if (!c[i].str().empty()) det.cast.push_back(c[i].str());
        const Json& links = meta["links"];
        for (size_t i = 0; i < links.size(); ++i) {
            const Json& l = links[i];
            std::string cat = l["category"].str();
            if (cat == "Cast" && det.cast.size() < 3 && c.size() == 0) det.cast.push_back(l["name"].str());
            if (cat == "Genres" && det.genres.size() < 3 && g.size() == 0) det.genres.push_back(l["name"].str());
        }
        // Every trailer offered (some are blocked in some countries); anime: Cinemeta's too, by the IMDb id.
        std::vector<std::string> yt;
        auto addTrailers = [&yt](const Json& m) {
            const Json& ts = m["trailerStreams"];
            for (size_t i = 0; i < ts.size(); ++i) yt.push_back(ts[i]["ytId"].str());
            const Json& tr = m["trailers"];
            for (size_t i = 0; i < tr.size(); ++i) yt.push_back(tr[i]["source"].str());
        };
        addTrailers(meta);
        std::string imdb = meta["imdb_id"].str();
        if (item.id.compare(0, 2, "tt") != 0 && imdb.compare(0, 2, "tt") == 0) {
            Json cm;
            std::string e;
            if (fetchJson("https://v3-cinemeta.strem.io/meta/" + std::string(series ? "series" : "movie") + "/" + imdb + ".json", cm,
                          e, 7 * 24 * 3600))
                addTrailers(cm["meta"]);
        }
        det.trailer.clear();
        int kept = 0;
        for (const std::string& id : yt) {
            if (id.empty() || id.find(',') != std::string::npos || det.trailer.find(id) != std::string::npos) continue;
            if (kept++ == 5) break;
            det.trailer += (det.trailer.empty() ? "" : ",") + id;
        }
        const Json& videos = meta["videos"];
        std::vector<Episode>& out = det.episodes;
        out.clear();
        for (size_t i = 0; i < videos.size(); ++i) {
            const Json& v = videos[i];
            Episode e;
            e.id = v["id"].str();
            e.title = v["title"].str(v["name"].str());
            e.season = (int)v["season"].num();
            e.episode = (int)v["episode"].num(v["number"].num());
            e.thumbnail = v["thumbnail"].str();
            e.overview = v["overview"].str(v["description"].str());
            e.released = v["released"].str().substr(0, 10);
            if (!e.id.empty()) out.push_back(e);
        }
        if (!series && out.empty()) return true;
        // Regular seasons first in order; specials (season 0) at the end.
        std::stable_sort(out.begin(), out.end(), [](const Episode& x, const Episode& y) {
            int sx = x.season == 0 ? 1 << 20 : x.season, sy = y.season == 0 ? 1 << 20 : y.season;
            return sx != sy ? sx < sy : x.episode < y.episode;
        });
        if (!out.empty()) return true;
        err = "no episodes listed";
    }
    return false;
}

// Seeders in a torrent label: "👤 123" (Torrentio), "Seeders: 123", "S:123".
static int seedersIn(const std::string& text) {
    auto numberAt = [&](size_t i) {
        while (i < text.size() && (text[i] == ' ' || text[i] == ':')) ++i;
        if (i >= text.size() || !isdigit((unsigned char)text[i])) return -1;
        return atoi(text.c_str() + i);
    };
    static const std::string kBust = "\xF0\x9F\x91\xA4";  // U+1F464 BUST IN SILHOUETTE
    size_t p = text.find(kBust);
    if (p != std::string::npos) return numberAt(p + kBust.size());
    for (const char* key : {"Seeders", "seeders", "Seeds", "seeds"}) {
        p = text.find(key);
        if (p != std::string::npos) {
            int n = numberAt(p + strlen(key));
            if (n >= 0) return n;
        }
    }
    return -1;
}

// With a PC helper: sources the 3DS can't play itself but the PC can convert
// (any codec/container, up to 1080p; not 4K, not external links).
static bool helperCanConvert(const StreamLabels& l, StreamVerdict v, StreamFormat& fmt) {
    switch (v) {
        case StreamVerdict::NoResolution:
        case StreamVerdict::WrongResolution:
        case StreamVerdict::NotMp4:
        case StreamVerdict::NotH264:
        case StreamVerdict::WrongAudio:
        case StreamVerdict::UnknownAudio: break;
        default: return false;
    }
    fmt = StreamFormat();
    const std::string all = l.name + " " + l.title + " " + l.description + " " + l.filename;
    // AV1 up to 4K (most AV1 releases are 4K; the PC decodes it on its graphics card, and AV1 is small enough to
    // stream), anything else up to 1080p.
    std::string low = all;
    for (char& c : low) c = (char)tolower((unsigned char)c);
    bool av1 = false;
    for (size_t i = low.find("av1"); i != std::string::npos && !av1; i = low.find("av1", i + 1))
        av1 = (i == 0 || !isalnum((unsigned char)low[i - 1])) && (i + 3 >= low.size() || !isalnum((unsigned char)low[i + 3]));
    for (int r : findResolutions(all)) {
        if (r > (av1 ? 2160 : 1080)) return false;
        fmt.resolution = std::max(fmt.resolution, r);
    }
    return true;
}

// A YouTube video as a source played through the PC helper (yt-dlp gets it); height 0 = the helper's choice.
static Stream youtubeStream(const std::string& addonName, const std::string& ytId, const std::string& label, int height = 0) {
    Stream st;
    st.addonName = addonName;
    st.label = label.empty() ? "YouTube" : label;
    for (char& ch : st.label)
        if (ch == '\n') ch = ' ';
    st.url = "ytdl:" + ytId + "@" + std::to_string(height ? height : 480);  // (an "@height" tells the helper: no bars cut)
    st.needsHelper = true;
    st.resolution = height;
    st.format = height ? std::to_string(height) + "p via PC" : "YouTube via PC";
    return st;
}

// Every version YouTube has of a video: the H.264 ones up to 480p played by the 3DS itself (asked for the way
// FourthTube does it), and every height through the PC helper (it converts, and makes 3D; grayed out in the list
// while it isn't there). If YouTube can't be asked from here, the helper's own way (yt-dlp) only.
static void addYoutube(StreamResult& res, const std::string& addonName, const std::string& ytId, const std::string& label) {
    youtube::Video v;
    bool ok = youtube::fetch(ytId, v);
    std::string name = label.empty() ? (v.title.empty() ? "YouTube" : v.title) : label;
    for (char& ch : name)
        if (ch == '\n') ch = ' ';
    if (!ok) {
        res.accepted.push_back(youtubeStream(addonName, ytId, name));
        res.errors.push_back(v.error);
        return;
    }
    if (v.video.empty() && !v.hlsUrl.empty()) {  // live
        Stream st;
        st.addonName = addonName;
        st.label = name;
        st.url = youtube::sourceUrl(ytId, 0);
        st.format = "LIVE YouTube";
        res.accepted.push_back(st);
        return;
    }
    std::vector<int> direct, all;
    for (const youtube::Format& f : v.video) {
        if (std::find(all.begin(), all.end(), f.height) == all.end()) all.push_back(f.height);
        if (youtube::playsHere(f, applog::oldConsole()) && (f.muxed || !v.audioUrl.empty()) &&
            std::find(direct.begin(), direct.end(), f.height) == direct.end())
            direct.push_back(f.height);
    }
    for (int h : direct) {
        Stream st;
        st.addonName = addonName;
        st.label = name;
        st.url = youtube::sourceUrl(ytId, h);
        st.resolution = h;
        st.format = std::to_string(h) + "p YouTube";
        res.accepted.push_back(st);
    }
    for (int h : all) res.accepted.push_back(youtubeStream(addonName, ytId, name, h));
}

static bool plainYoutubeId(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id)
        if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
    return true;
}

// ---- addons that don't answer ----
struct AskedAddon {
    std::string url;
    bool failed;
};
// How many addons a source list still lacks. One that failed for the last three titles, while others answered, isn't
// waited for: with one such addon in the account every list counted as part of one, asked for again after 3 minutes
// and never kept on the card. All failing: that's the network, and all are missing.
static std::map<std::string, int> s_misses;  // (s_missLock) by address: failures in a row
static struct MissLock {
    LightLock l;
    MissLock() { LightLock_Init(&l); }
} s_missLock;
static int missingAnswers(const std::vector<AskedAddon>& asked) {
    size_t failed = 0;
    for (const AskedAddon& a : asked) failed += a.failed;
    if (failed == asked.size()) return (int)failed;
    int missing = 0;
    LightLock_Lock(&s_missLock.l);
    for (const AskedAddon& a : asked) {
        int& n = s_misses[a.url];
        if (!a.failed) n = 0;
        else if (++n <= 3) ++missing;
    }
    LightLock_Unlock(&s_missLock.l);
    return missing;
}
// ---- (end)

StreamResult fetchStreams(const std::vector<Addon>& addons, const std::string& type, const std::string& videoId,
                          bool requireKnownAudio, const std::function<bool()>& stop) {
    StreamResult res;
    // A YouTube channel's video ("yt_id:<channel>:<video>", the YouTube addon's ids): that addon has no sources;
    // Stremio's apps play the video itself. Here the PC helper does.
    if (videoId.compare(0, 6, "yt_id:") == 0) {
        size_t c = videoId.rfind(':');
        std::string yt = c > 5 ? videoId.substr(c + 1) : "";
        if (c > 5 && plainYoutubeId(yt) && videoId.find(':', 6) == c) {
            addYoutube(res, "YouTube", yt, "");
        }
    }
    std::vector<AskedAddon> asked;
    bool stopped = false;
    for (const Addon& a : addons) {
        if (!a.provides("stream", type, videoId)) continue;
        if (stop && stop()) {  // (no longer wanted: the rest of the addons aren't asked)
            res.errors.push_back("stopped");
            stopped = true;
            break;
        }
        Json doc;
        std::string err;
        ++res.asked;
        std::string url = a.baseUrl + "/stream/" + http::escape(type) + "/" + http::escape(videoId) + ".json";
        const bool answered = fetchJson(url, doc, err);
        asked.push_back({a.baseUrl, !answered && err != "HTTP 404"});  // (404: how some say they don't know a title)
        if (!answered) {
            res.errors.push_back(a.name + ": " + err);
            continue;
        }
        const Json& streams = doc["streams"];
        for (size_t i = 0; i < streams.size(); ++i) {
            const Json& s = streams[i];
            // A YouTube video (Stremio's "ytId" sources): through the PC helper.
            const std::string& ytId = s["ytId"].str();
            if (!ytId.empty() && s["url"].str().empty() && s["infoHash"].str().empty()) {
                if (plainYoutubeId(ytId)) {
                    std::string t = !s["title"].str().empty() ? s["title"].str() : s["description"].str();
                    std::string n = s["name"].str();
                    addYoutube(res, a.name, ytId, n.empty() ? t : t.empty() ? n : n + " | " + t);
                } else {
                    ++res.rejected[(int)StreamVerdict::NotDirectHttp];
                    ++res.totalRejected;
                }
                continue;
            }
            StreamLabels labels;
            labels.name = s["name"].str();
            labels.title = s["title"].str();
            labels.description = s["description"].str();
            labels.filename = s["behaviorHints"]["filename"].str();
            labels.url = s["url"].str();
            // Torrent: the 3DS streams it from peers itself.
            const std::string& infoHash = s["infoHash"].str();
            if (labels.url.empty() && infoHash.size() == 40) {
                std::vector<std::string> trackers;
                const Json& src = s["sources"];
                for (size_t k = 0; k < src.size(); ++k) {
                    const std::string& t = src[k].str();
                    if (t.compare(0, 8, "tracker:") == 0 && trackers.size() < 8) trackers.push_back(t.substr(8));
                }
                int fileIdx = s["fileIdx"].num(-1) >= 0 ? (int)s["fileIdx"].num() : -1;
                labels.url = torrent::makeMagnet(infoHash, fileIdx, trackers, labels.filename);
            }
            StreamFormat fmt;
            StreamVerdict verdict = judgeStream(labels, requireKnownAudio, &fmt);
            bool needsHelper = false;
            // (listed whether or not the helper is there: grayed out while it isn't)
            if (verdict != StreamVerdict::Accept && helperCanConvert(labels, verdict, fmt)) {
                verdict = StreamVerdict::Accept;
                needsHelper = true;
            }
            if (verdict != StreamVerdict::Accept) {
                ++res.rejected[(int)verdict];
                ++res.totalRejected;
                continue;
            }
            Stream st;
            st.addonName = a.name;
            std::string desc = !labels.title.empty() ? labels.title : labels.description;
            st.label = labels.name.empty() ? desc : labels.name + " | " + desc;
            for (char& ch : st.label)
                if (ch == '\n') ch = ' ';
            st.url = labels.url;
            st.torrent = torrent::isMagnet(st.url);
            if (st.torrent) st.seeders = seedersIn(labels.title + "\n" + labels.description + "\n" + labels.name);
            if (st.torrent && st.seeders == 0) {  // nobody to download from
                ++res.rejected[(int)StreamVerdict::NoSeeders];
                ++res.totalRejected;
                continue;
            }
            st.resolution = fmt.resolution;
            st.needsHelper = needsHelper;
            // No resolution named (direct links, HLS): the app checks the file itself and shows it after the name.
            // No resolution or no codec named (an AV1 / HEVC file can hide behind "1080p"): its header is read
            // before it's picked, and one the 3DS can't decode goes through the PC helper (grayed out without it).
            st.check = !needsHelper && !st.torrent && fmt.container != "MOFLEX" && (fmt.resolution == 0 || !fmt.h264);
            if (needsHelper) st.format = (fmt.resolution ? std::to_string(fmt.resolution) + "p " : std::string()) + "via PC";
            else if (st.check)  // (the label's resolution shows until the check answers)
                st.format = (fmt.resolution ? std::to_string(fmt.resolution) + "p " : std::string()) +
                            (fmt.container.empty() ? std::string("Direct") : fmt.container);
            else st.format = fmt.container == "MOFLEX" ? std::string("MOFLEX")
                                                 : std::to_string(fmt.resolution) + "p" + (fmt.container.empty() ? "" : " " + fmt.container);
            if (fmt.resolution && fmt.container == "MOFLEX") st.format += " " + std::to_string(fmt.resolution) + "p";
            if (!fmt.audio.empty() && !needsHelper) st.format += " " + fmt.audio;
            if (st.torrent) st.format += st.seeders >= 0 ? " P2P " + std::to_string(st.seeders) + " seeds" : " P2P";
            res.accepted.push_back(st);
        }
    }
    // Direct links the 3DS plays itself first (they start fastest), highest
    // resolution first; then torrents, best seeded first (they download
    // fastest); then links only the PC helper can convert.
    auto rank = [](const Stream& s) { return s.torrent ? 1 : s.needsHelper ? 2 : 0; };
    std::stable_sort(res.accepted.begin(), res.accepted.end(), [&](const Stream& x, const Stream& y) {
        if (rank(x) != rank(y)) return rank(x) < rank(y);
        if (x.torrent) return x.seeders > y.seeders;
        return x.resolution > y.resolution;
    });
    // The same torrent (info hash and file) or link from several addons shows once: the best seeded (first).
    auto key = [](const Stream& s) {
        if (!s.torrent) return s.url;
        std::string k;
        size_t h = s.url.find("btih:");
        if (h != std::string::npos)
            for (size_t i = h + 5; i < s.url.size() && s.url[i] != '&'; ++i) k += (char)tolower((unsigned char)s.url[i]);
        size_t f = s.url.find("&so=");
        if (f != std::string::npos) k += "/" + s.url.substr(f + 4, s.url.find('&', f + 4) - (f + 4));
        return k;
    };
    std::vector<std::string> seen;
    std::vector<Stream> unique;
    for (Stream& st : res.accepted) {
        std::string k = key(st);
        if (std::find(seen.begin(), seen.end(), k) != seen.end()) continue;
        seen.push_back(k);
        unique.push_back(std::move(st));
    }
    res.accepted = std::move(unique);
    res.missing = missingAnswers(asked) + (stopped ? 1 : 0);
    return res;
}

std::vector<SubtitleInfo> fetchSubtitles(const std::vector<Addon>& addons, const std::string& type, const std::string& videoId) {
    std::vector<SubtitleInfo> out;
    for (const Addon& a : addons) {
        if (!a.provides("subtitles", type, videoId)) continue;
        Json doc;
        std::string err;
        std::string url = a.baseUrl + "/subtitles/" + http::escape(type) + "/" + http::escape(videoId) + ".json";
        if (!fetchJson(url, doc, err)) continue;
        const Json& subs = doc["subtitles"];
        for (size_t i = 0; i < subs.size(); ++i) {
            SubtitleInfo s;
            s.url = subs[i]["url"].str();
            s.lang = subs[i]["lang"].str("und");
            s.addonName = a.name;
            if (s.url.compare(0, 4, "http") == 0) out.push_back(s);
        }
    }
    return out;
}

}  // namespace stremio
