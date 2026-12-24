#include "ytapi.h"
#include "brand.h"

#include <3ds.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "http.h"
#include "json.h"
#include "applog.h"
#include "storage.h"
#include "ytkeys.h"

namespace ytapi {

namespace {

// Google's TV sign-in for YouTube (the client YouTube's TV apps use): ytkeys.
std::string kClientId() { return ytkeys::clientId(); }
std::string kClientSecret() { return ytkeys::clientSecret(); }
const char* kDeviceCodeUrl = "https://www.youtube.com/o/oauth2/device/code";
const char* kTokenUrl = "https://www.youtube.com/o/oauth2/token";
const char* kRevokeUrl = "https://www.youtube.com/o/oauth2/revoke";
const char* kScope = "https://www.googleapis.com/auth/youtube";
const char* kAccountFile = APP_DIR "/youtube_account.json";

// Signed out: the mobile website's client (small answers, every page works). Signed in: the VR app's client, which
// takes the TV sign-in's token (FourthTube's choice for the home feed and subscriptions).
const char* kMweb = "{\"client\":{\"clientName\":\"MWEB\",\"clientVersion\":\"2.20241202.07.00\",\"hl\":\"en\",\"gl\":\"US\"}}";
const char* kVr = "{\"client\":{\"clientName\":\"ANDROID_VR\",\"clientVersion\":\"1.65.10\",\"deviceMake\":\"Oculus\","
                  "\"deviceModel\":\"Quest 3\",\"osName\":\"Android\",\"osVersion\":\"14\",\"androidSdkVersion\":\"34\","
                  "\"hl\":\"en\",\"gl\":\"US\"}}";

LightLock s_lock;
bool s_lockInit = false;
bool s_loaded = false;
std::string s_refresh, s_access, s_name, s_deviceCode;
u64 s_accessUntil = 0;  // osGetTime() when the access token runs out

void lock() {
    if (!s_lockInit) LightLock_Init(&s_lock), s_lockInit = true;  // (first use from the main thread)
    LightLock_Lock(&s_lock);
}
void unlock() { LightLock_Unlock(&s_lock); }

void saveLocked() {
    if (s_refresh.empty()) {
        storage::removeFile(kAccountFile);
        return;
    }
    storage::writeFile(kAccountFile, "{\"refresh\":" + Json::quote(s_refresh) + ",\"name\":" + Json::quote(s_name) + "}\n");
}

void loadLocked() {
    if (s_loaded) return;
    s_loaded = true;
    Json j;
    if (Json::parse(storage::readFile(kAccountFile), j)) {
        s_refresh = j["refresh"].str();
        s_name = j["name"].str();
    }
}

std::string form(const std::string& s) { return http::escape(s); }

// A fresh access token ("" = signed out or it couldn't be had).
std::string accessToken() {
    lock();
    loadLocked();
    if (s_refresh.empty()) {
        unlock();
        return "";
    }
    if (!s_access.empty() && osGetTime() + 60000 < s_accessUntil) {
        std::string a = s_access;
        unlock();
        return a;
    }
    std::string refresh = s_refresh;
    unlock();
    http::Response r = http::postForm(kTokenUrl, "client_id=" + form(kClientId()) + "&client_secret=" + form(kClientSecret()) +
                                                     "&refresh_token=" + form(refresh) + "&grant_type=refresh_token");
    Json j;
    if (!Json::parse(r.body, j) || j["access_token"].str().empty()) {
        applog::log("youtube account: refreshing the sign-in failed (%s %s)", r.error.c_str(), j["error"].str().c_str());
        if (j["error"].str() == "invalid_grant") signOut();  // revoked on the account's side
        return "";
    }
    lock();
    s_access = j["access_token"].str();
    s_accessUntil = osGetTime() + (u64)(j["expires_in"].num(3600)) * 1000;
    if (!j["refresh_token"].str().empty()) s_refresh = j["refresh_token"].str(), saveLocked();
    std::string a = s_access;
    unlock();
    return a;
}

// An InnerTube request. authed: as the signed-in account (fails when signed out). vrGuest: signed out, as the VR
// app (its home feed has videos for anyone; the mobile site's asks to turn the watch history on).
bool callText(const std::string& api, const std::string& fields, bool authed, std::string& out, std::string& err, bool vrGuest = false) {
    std::vector<std::string> headers;
    std::string url;
    std::string body = "{\"context\":" + std::string(authed || vrGuest ? kVr : kMweb) + (fields.empty() ? "" : "," + fields) + "}";
    if (authed) {
        std::string token = accessToken();
        if (token.empty()) {
            err = signedIn() ? "couldn't refresh the YouTube sign-in" : "sign in to YouTube first";
            return false;
        }
        headers.push_back("Authorization: Bearer " + token);
        url = "https://www.youtube.com/youtubei/v1/" + api + "?prettyPrint=false";
    } else if (vrGuest) {
        url = "https://www.youtube.com/youtubei/v1/" + api + "?prettyPrint=false";
    } else {
        url = "https://m.youtube.com/youtubei/v1/" + api + "?prettyPrint=false";
    }
    u64 t0 = osGetTime();
    http::Response r = http::request(url, &body, headers);
    applog::log("youtube: %s%s %u KB in %llu ms%s", api.c_str(), authed ? " (signed in)" : "", (unsigned)(r.body.size() >> 10),
                osGetTime() - t0, r.ok ? "" : (" " + r.error).c_str());
    if (!r.ok) {
        Json e;
        err = "YouTube: " + (Json::parse(r.body, e) && !e["error"]["message"].str().empty() ? e["error"]["message"].str() : r.error);
        return false;
    }
    out = std::move(r.body);
    return true;
}
bool call(const std::string& api, const std::string& fields, bool authed, Json& out, std::string& err, bool vrGuest = false) {
    std::string body;
    if (!callText(api, fields, authed, body, err, vrGuest)) return false;
    if (!Json::parse(body, out)) {
        err = "YouTube sent something unreadable";
        return false;
    }
    return true;
}

std::string text(const Json& t) {
    if (t.isString()) return t.s;
    if (t["simpleText"].isString()) return t["simpleText"].s;
    if (t["content"].isString()) return t["content"].s;
    std::string out;
    const Json& runs = t["runs"];
    for (size_t i = 0; i < runs.size(); ++i) out += runs[i]["text"].str();
    return out;
}

std::string https(const std::string& u) { return u.compare(0, 2, "//") == 0 ? "https:" + u : u; }

std::string lastThumb(const Json& thumbs) {
    const Json& t = thumbs["thumbnails"].size() ? thumbs["thumbnails"] : thumbs["sources"];
    return t.size() ? https(t[t.size() - 1]["url"].str()) : "";
}

std::string videoThumb(const std::string& id) { return "https://i.ytimg.com/vi/" + id + "/mqdefault.jpg"; }

void add(Page& p, Item it) {
    if (it.id.empty()) return;
    for (const Item& x : p.items)
        if (x.id == it.id && x.kind == it.kind) return;
    p.items.push_back(std::move(it));
}

void addVideo(Page& p, const Json& v) {
    Item it;
    it.id = v["videoId"].str();
    it.title = text(v["headline"]);
    if (it.title.empty()) it.title = text(v["title"]);
    const Json& by = v["shortBylineText"].isObject() ? v["shortBylineText"] : v["longBylineText"].isObject() ? v["longBylineText"] : v["ownerText"];
    it.channel = text(by);
    it.channelId = by["runs"][(size_t)0]["navigationEndpoint"]["browseEndpoint"]["browseId"].str();
    it.length = text(v["lengthText"]);
    const Json& ov = v["thumbnailOverlays"];
    for (size_t i = 0; it.length.empty() && i < ov.size(); ++i) it.length = text(ov[i]["thumbnailOverlayTimeStatusRenderer"]["text"]);
    it.views = text(v["shortViewCountText"]);
    if (it.views.empty()) it.views = text(v["viewCountText"]);
    it.age = text(v["publishedTimeText"]);
    const Json& reel = v["navigationEndpoint"]["reelWatchEndpoint"];
    if (reel.isObject()) it.kind = Kind::Short, it.seq = reel["sequenceParams"].str();
    it.thumb = videoThumb(it.id);
    add(p, it);
}

void addShort(Page& p, const Json& v) {
    const Json& ep = v["onTap"]["innertubeCommand"]["reelWatchEndpoint"];
    Item it;
    it.kind = Kind::Short;
    it.id = ep["videoId"].str();
    it.seq = ep["sequenceParams"].str();
    it.title = v["overlayMetadata"]["primaryText"]["content"].str();
    if (it.title.empty()) {  // "Angry Birds in Real Life, 7.2 million views - play Short"
        std::string a = v["accessibilityText"].str();
        size_t views = a.rfind(" views");
        size_t comma = views == std::string::npos ? std::string::npos : a.rfind(", ", views);
        it.title = comma == std::string::npos ? a : a.substr(0, comma);
    }
    it.views = v["overlayMetadata"]["secondaryText"]["content"].str();
    it.thumb = videoThumb(it.id);
    add(p, it);
}

void addChannel(Page& p, const Json& v) {
    Item it;
    it.kind = Kind::Channel;
    it.id = v["channelId"].str();
    it.title = text(v["displayName"]);
    if (it.title.empty()) it.title = text(v["title"]);
    // (the mobile site puts the @handle in subscriberCountText and the subscribers in videoCountText)
    std::string a = text(v["subscriberCountText"]), b = text(v["videoCountText"]);
    it.views = a.find("subscriber") != std::string::npos ? a : b.find("subscriber") != std::string::npos ? b : a;
    it.length = it.views == b ? a : b;
    it.thumb = lastThumb(v["thumbnail"]);
    add(p, it);
}

void addPlaylist(Page& p, const Json& v) {
    Item it;
    it.kind = Kind::Playlist;
    it.id = v["playlistId"].str();
    it.title = text(v["title"]);
    it.views = text(v["videoCountText"]);
    if (it.views.empty() && v["videoCount"].isString()) it.views = v["videoCount"].s + " videos";
    it.channel = text(v["shortBylineText"]);
    it.thumb = lastThumb(v["thumbnail"]);
    if (it.thumb.empty() && v["thumbnails"].size()) it.thumb = lastThumb(v["thumbnails"][(size_t)0]);
    add(p, it);
}

// The newer layout ("lockup" cards: videos and playlists).
void addLockup(Page& p, const Json& v) {
    std::string type = v["contentType"].str();
    Item it;
    it.id = v["contentId"].str();
    it.title = v["metadata"]["lockupMetadataViewModel"]["title"]["content"].str();
    if (type == "LOCKUP_CONTENT_TYPE_VIDEO") {
        it.thumb = videoThumb(it.id);
    } else if (type == "LOCKUP_CONTENT_TYPE_PLAYLIST" || type == "LOCKUP_CONTENT_TYPE_PODCAST") {
        it.kind = Kind::Playlist;
    } else {
        return;
    }
    add(p, it);
}

// Every video, Short, channel and playlist in an answer, in order, and where it continues. Walking the whole answer
// (instead of fixed paths) keeps working when YouTube moves its shelves around.
void walk(const Json& o, Page& p, int depth = 0) {
    if (depth > 64) return;
    if (o.isArray()) {
        for (const Json& v : o.arr) walk(v, p, depth + 1);
        return;
    }
    if (!o.isObject()) return;
    for (const auto& kv : o.obj) {
        const std::string& k = kv.first;
        const Json& v = kv.second;
        if (k == "videoWithContextRenderer" || k == "compactVideoRenderer" || k == "videoRenderer" || k == "gridVideoRenderer" ||
            k == "playlistVideoRenderer" || k == "playlistPanelVideoRenderer") {
            addVideo(p, v);
        } else if (k == "shortsLockupViewModel") {
            addShort(p, v);
        } else if (k == "reelWatchEndpoint") {  // the Shorts feed: entries[].command.reelWatchEndpoint
            Item it;
            it.kind = Kind::Short;
            it.id = v["videoId"].str();
            it.seq = v["sequenceParams"].str();
            it.thumb = videoThumb(it.id);
            add(p, it);
        } else if (k == "compactChannelRenderer" || k == "channelRenderer" || k == "gridChannelRenderer") {
            addChannel(p, v);
        } else if (k == "compactPlaylistRenderer" || k == "playlistRenderer" || k == "compactRadioRenderer" ||
                   k == "gridPlaylistRenderer") {
            addPlaylist(p, v);
        } else if (k == "lockupViewModel") {
            addLockup(p, v);
        } else if (k == "continuationItemRenderer") {
            std::string t = v["continuationEndpoint"]["continuationCommand"]["token"].str();
            if (t.empty()) t = v["button"]["buttonRenderer"]["command"]["continuationCommand"]["token"].str();
            if (!t.empty()) p.next = t;
        } else if (k == "nextContinuationData") {
            if (!v["continuation"].str().empty()) p.next = v["continuation"].str();
        } else if (k == "chipBarViewModel" || k == "feedFilterChipBarRenderer" || k == "frameworkUpdates" ||
                   k == "responseContext" || k == "topbar" || k == "engagementPanels" || k == "menu" || k == "header" ||
                   k == "trackingParams" || k == "overlay") {
            // (filters, menus and page furniture: no items, and their tokens aren't the list's)
        } else if (v.isObject() || v.isArray()) {
            walk(v, p, depth + 1);
        }
    }
}

// The first value under key anywhere in o (depth first), or null.
const Json& findKey(const Json& o, const char* key, int depth = 0) {
    static const Json none;
    if (depth > 64) return none;
    if (o.isObject()) {
        for (const auto& kv : o.obj)
            if (kv.first == key) return kv.second;
        for (const auto& kv : o.obj) {
            const Json& f = findKey(kv.second, key, depth + 1);
            if (!f.isNull()) return f;
        }
    } else if (o.isArray()) {
        for (const Json& v : o.arr) {
            const Json& f = findKey(v, key, depth + 1);
            if (!f.isNull()) return f;
        }
    }
    return none;
}

bool page(const std::string& api, const std::string& fields, bool authed, Page& out, bool vrGuest = false) {
    out = Page();
    Json j;
    if (!call(api, fields, authed, j, out.error, vrGuest)) return false;
    walk(j, out);
    return true;
}

bool browse(const std::string& browseId, const std::string& params, bool authed, Page& out, const std::string& cont,
            bool vrGuest = false) {
    if (!cont.empty()) return page("browse", "\"continuation\":" + Json::quote(cont), authed, out, vrGuest);
    return page("browse", "\"browseId\":" + Json::quote(browseId) + (params.empty() ? "" : ",\"params\":" + Json::quote(params)),
                authed, out, vrGuest);
}

}  // namespace

bool home(Page& out, const std::string& cont) {
    bool in = signedIn();
    return browse("FEwhat_to_watch", "", in, out, cont, !in);
}

bool subscriptions(Page& out, const std::string& cont) { return browse("FEsubscriptions", "", true, out, cont); }

bool subscribedChannels(Page& out) {
    if (!browse("FEchannels", "", true, out, "")) return false;
    std::vector<Item> ch;
    for (Item& it : out.items)
        if (it.kind == Kind::Channel) ch.push_back(std::move(it));
    out.items = std::move(ch);
    return true;
}

bool search(const std::string& query, int filter, Page& out, const std::string& cont) {
    if (!cont.empty()) return page("search", "\"continuation\":" + Json::quote(cont), false, out);
    static const char* params[] = {"", "EgIQAQ%3D%3D", "EgIQAg%3D%3D", "EgIQAw%3D%3D", "EgIQCQ%3D%3D"};
    std::string p = filter > 0 && filter < 5 ? params[filter] : "";
    bool ok = page("search", "\"query\":" + Json::quote(query) + (p.empty() ? "" : ",\"params\":" + Json::quote(p)), false, out);
    if (ok && filter > 0) {  // (a filtered search still slips in a shelf of something else now and then)
        Kind want = filter == 1 ? Kind::Video : filter == 2 ? Kind::Channel : filter == 3 ? Kind::Playlist : Kind::Short;
        std::vector<Item> keep;
        for (Item& it : out.items)
            if (it.kind == want || (filter == 4 && it.kind == Kind::Video)) keep.push_back(std::move(it));
        out.items = std::move(keep);
    }
    return ok;
}

bool channel(const std::string& channelId, int tab, Page& out, const std::string& cont) {
    static const char* params[] = {"EgZ2aWRlb3PyBgQKAjoA", "EgZzaG9ydHPyBgUKA5oBAA%3D%3D", "EgdzdHJlYW1z8gYECgJ6AA%3D%3D"};
    return browse(channelId, params[tab < 0 || tab > 2 ? 0 : tab], false, out, cont);
}

bool playlist(const std::string& playlistId, Page& out, const std::string& cont) {
    // signed in: as the account (its private playlists, Watch later, Liked videos), else / failing that the plain page
    if (signedIn() && browse("VL" + playlistId, "", true, out, cont)) return true;
    return browse("VL" + playlistId, "", false, out, cont);
}

bool shorts(Page& out, const std::string& cont) {
    std::string seq = cont;
    const bool authed = signedIn();  // signed in: the account's own Shorts (as its feed would recommend them)
    Page seed;  // a start: YouTube's own Shorts start, Shorts from the home feed, or a Shorts search; then the feed after it
    if (seq.empty()) {
        // As the Shorts tab starts on YouTube itself: no Short to start from (seedless), YouTube picks the first one
        // - signed in, for the account (its home feed has no Shorts for this app's client).
        Json j;
        std::string err;
        const std::string f = "\"inputType\":\"REEL_WATCH_INPUT_TYPE_SEEDLESS\",\"params\":\"CA8%3D\",\"disablePlayerResponse\":true";
        bool ok = call("reel/reel_item_watch", f, authed, j, err);
        if (!ok && authed) ok = call("reel/reel_item_watch", f, false, j, err);
        if (ok) {
            std::string first = j["replacementEndpoint"]["reelWatchEndpoint"]["videoId"].str();
            seq = j["sequenceContinuation"].str();
            if (!first.empty()) {
                Item it;
                it.kind = Kind::Short;
                it.id = first;
                it.thumb = videoThumb(first);
                seed.items.push_back(it);
            }
        }
        applog::log("youtube shorts: YouTube's own start%s: %s", authed ? " (signed in)" : "",
                    seq.empty() ? ("none, " + err).c_str() : "ok");
        if (seq.empty()) seed = Page();
    }
    if (seq.empty() && authed) {
        Page h;
        if (home(h)) {
            for (Item& it : h.items)
                if (it.kind == Kind::Short && !it.id.empty()) {
                    if (seq.empty() && !it.seq.empty()) seq = it.seq;
                    seed.items.push_back(std::move(it));
                }
        }
        applog::log("youtube shorts: %zu Shorts on the home feed%s", seed.items.size(), seq.empty() ? ", none to start from" : "");
        if (seq.empty()) seed = Page();
    }
    bool fromSearch = false;
    if (seq.empty()) {
        fromSearch = true;
        if (!search("shorts", 4, seed)) {
            out = seed;
            return false;
        }
        for (const Item& it : seed.items)
            if (!it.seq.empty()) {
                seq = it.seq;
                break;
            }
        if (seq.empty()) {
            out = Page();
            out.error = "YouTube gave no Shorts";
            return false;
        }
    }
    out = Page();
    // (signed in, a search's Shorts are anyone's: only the start, the account's feed comes after them)
    for (Item& it : seed.items)
        if (it.kind == Kind::Short && (!fromSearch || !authed || out.items.empty())) add(out, std::move(it));
    Json j;
    std::string err;
    bool ok = call("reel/reel_watch_sequence", "\"sequenceParams\":" + Json::quote(seq), authed, j, err);
    if (!ok && authed) {  // (the signed-in feed failed: anyone's at least)
        applog::log("youtube shorts: the signed-in feed failed (%s), the plain one instead", err.c_str());
        err.clear();
        ok = call("reel/reel_watch_sequence", "\"sequenceParams\":" + Json::quote(seq), false, j, err);
    }
    if (!ok) {
        out.error = err;
        return !out.items.empty();  // (the start's Shorts at least)
    }
    walk(j["entries"], out);
    out.next = j["continuationEndpoint"]["continuationCommand"]["token"].str();
    return true;
}

bool shortInfo(const std::string& id, std::string& title, std::string& channel) {
    http::Response r = http::get("https://www.youtube.com/oembed?format=json&url=https://www.youtube.com/shorts/" + id);
    Json j;
    if (!r.ok || !Json::parse(r.body, j)) return false;
    title = j["title"].str();
    channel = j["author_name"].str();
    return !title.empty();
}

bool details(const std::string& videoId, Details& out) {
    out = Details();
    out.id = videoId;
    Json j;
    bool authed = signedIn();
    if (!call("next", "\"videoId\":" + Json::quote(videoId), authed, j, out.error)) {
        if (!authed) return false;
        out.error.clear();
        authed = false;  // (the signed-in answer failed: the plain page at least)
        if (!call("next", "\"videoId\":" + Json::quote(videoId), false, j, out.error)) return false;
    }
    // Mobile site: videoMetadataViewModel + compactChannelBarViewModel. The VR app: videoMetadataRenderer +
    // videoOwnerRenderer. Looked up by name wherever they are.
    const Json& vm = findKey(j, "videoMetadataViewModel");
    const Json& vr = findKey(j, "videoMetadataRenderer");
    out.title = text(vm["title"]);
    if (out.title.empty()) out.title = text(vr["title"]);
    const Json& sub = vm["videoSubtitle"]["videoSubtitleViewModel"];
    out.views = text(sub["viewCount"]);
    if (out.views.empty()) out.views = text(vr["viewCountText"]);
    out.age = text(sub["date"]);
    if (out.age.empty()) out.age = text(vr["dateText"]);
    out.likes = text(sub["likeCountIfIndifferent"]["likeCount"]);
    const Json& bar = findKey(j, "channelBarHeaderViewModel");
    const Json& owner = findKey(j, "videoOwnerRenderer");
    out.channel = bar["title"].str(text(owner["title"]));
    out.subs = bar["subtitle"].isString() ? bar["subtitle"].s + " subscribers" : text(owner["subscriberCountText"]);
    out.channelThumb = lastThumb(owner["thumbnail"]);
    const Json& sb = findKey(j, "subscribeButtonViewModel");
    out.channelId = sb["channelId"].str(owner["navigationEndpoint"]["browseEndpoint"]["browseId"].str());
    if (out.channelId.empty()) out.channelId = findKey(j, "subscribeButtonRenderer")["channelId"].str();
    std::string like = findKey(j, "likeStatus").str();
    out.likeStatus = like == "LIKE" ? 1 : like == "DISLIKE" ? -1 : 0;
    if (authed) {
        const Json& subscribed = findKey(j, "subscribed");
        out.subscribed = subscribed.type == Json::Bool ? (subscribed.b ? 1 : 0) : -1;
    }
    const Json& desc = findKey(j, "attributedDescriptionBodyText");
    out.description = desc["content"].str(text(findKey(j, "descriptionBodyText")));
    if (out.description.empty()) out.description = text(vr["description"]);
    Page rel;
    walk(j["contents"], rel);
    for (Item& it : rel.items)
        if (it.id != videoId) out.related.push_back(std::move(it));
    return true;
}

bool upNext(const std::string& videoId, Item& out) {
    std::string body, err;
    const std::string fields = "\"videoId\":" + Json::quote(videoId);
    for (bool authed : {true, false}) {
        if (authed && !signedIn()) continue;
        if (!callText("next", fields, authed, body, err)) continue;
        static const char* const names[] = {"\"videoWithContextRenderer\"", "\"compactVideoRenderer\"", "\"videoRenderer\"",
                                            "\"gridVideoRenderer\"", "\"lockupViewModel\""};
        size_t at = 0;
        for (int tries = 0; tries < 12; ++tries) {
            size_t best = std::string::npos, after = 0;
            int which = 0;
            for (int k = 0; k < 5; ++k) {
                size_t p = body.find(names[k], at);
                if (p < best) best = p, after = p + strlen(names[k]), which = k;
            }
            if (best == std::string::npos) break;
            at = after;
            size_t v = body.find_first_not_of(" \t\r\n", after);
            if (v == std::string::npos || body[v] != ':') continue;
            Json j;
            if (!Json::parseAt(body, v + 1, j)) continue;
            Page p;
            if (which == 4) addLockup(p, j);
            else addVideo(p, j);
            for (Item& it : p.items)
                if (it.kind == Kind::Video && it.id != videoId) {
                    out = std::move(it);
                    applog::log("youtube: up next %s", out.id.c_str());
                    return true;
                }
        }
        applog::log("youtube: no next video in the answer");
    }
    return false;
}

// ---- comments ----

namespace {

void collectEntities(const Json& o, std::vector<std::pair<std::string, const Json*>>& out, int depth = 0) {
    if (depth > 64) return;
    if (o.isArray()) {
        for (const Json& v : o.arr) collectEntities(v, out, depth + 1);
    } else if (o.isObject()) {
        for (const auto& kv : o.obj) {
            // (the comment, and its like buttons / like state: each by its own key)
            if (kv.first == "commentEntityPayload" || kv.first == "engagementToolbarSurfaceEntityPayload" ||
                kv.first == "engagementToolbarStateEntityPayload")
                out.emplace_back(kv.second["key"].str(), &kv.second);
            else collectEntities(kv.second, out, depth + 1);
        }
    }
}

int countOf(const std::string& t) {  // "764" / "1.2K" -> a number
    double n = atof(t.c_str());
    if (t.find('K') != std::string::npos) n *= 1000;
    if (t.find('M') != std::string::npos) n *= 1000000;
    return (int)n;
}

struct CommentWalk {
    Comments& out;
    std::vector<std::pair<std::string, const Json*>> ents;

    // the older layout (the mobile site's)
    bool fromRenderer(const Json& r, Comment& c) {
        c.text = text(r["contentText"]);
        c.author = text(r["authorText"]);
        if (c.text.empty() && c.author.empty()) return false;
        c.age = text(r["publishedTimeText"]);
        c.likes = text(r["voteCount"]);
        c.replyCount = (int)r["replyCount"].num();
        const Json& bs = r["actionButtons"]["commentActionButtonsRenderer"];
        auto act = [](const Json& ep) { return findKey(ep, "performCommentActionEndpoint")["action"].str(); };
        const Json& lb = bs["likeButton"]["toggleButtonRenderer"];
        const Json& db = bs["dislikeButton"]["toggleButtonRenderer"];
        c.likeAct = act(lb["defaultServiceEndpoint"]), c.unlikeAct = act(lb["toggledServiceEndpoint"]);
        c.dislikeAct = act(db["defaultServiceEndpoint"]), c.undislikeAct = act(db["toggledServiceEndpoint"]);
        c.replyParams = findKey(bs["replyButton"], "createReplyParams").str();
        const std::string vs = r["voteStatus"].str();
        c.myVote = vs == "LIKE" || r["isLiked"].b ? 1 : vs == "DISLIKE" ? -1 : 0;
        return true;
    }
    const Json* entity(const std::string& key) {
        if (key.empty()) return nullptr;
        for (const auto& e : ents)
            if (e.first == key) return e.second;
        return nullptr;
    }
    // the newer one: a view model naming an entity sent alongside
    bool fromViewModel(const Json& vm, Comment& c) {
        std::string key = vm["commentKey"].str();
        for (const auto& e : ents) {
            if (e.first != key) continue;
            const Json& p = *e.second;
            c.text = p["properties"]["content"]["content"].str();
            c.age = p["properties"]["publishedTime"].str();
            c.author = p["author"]["displayName"].str();
            c.likes = p["toolbar"]["likeCountNotliked"].str();
            c.replyCount = countOf(p["toolbar"]["replyCount"].str());
            if (const Json* s = entity(vm["toolbarSurfaceKey"].str())) {
                auto act = [&](const char* k) { return findKey((*s)[k], "performCommentActionEndpoint")["action"].str(); };
                c.likeAct = act("likeCommand"), c.unlikeAct = act("unlikeCommand");
                c.dislikeAct = act("dislikeCommand"), c.undislikeAct = act("undislikeCommand");
                c.replyParams = findKey((*s)["replyCommand"], "createReplyParams").str();
                if (c.replyParams.empty()) c.replyParams = findKey(*s, "createReplyParams").str();
            }
            if (c.replyParams.empty()) c.replyParams = findKey(vm, "createReplyParams").str();
            if (const Json* st = entity(vm["toolbarStateKey"].str())) {
                const std::string ls = (*st)["likeState"].str();
                c.myVote = ls.find("_LIKED") != std::string::npos && ls.find("DISLIKED") == std::string::npos ? 1
                         : ls.find("DISLIKED") != std::string::npos                                          ? -1
                                                                                                             : 0;
                if (c.myVote == 1 && !p["toolbar"]["likeCountLiked"].str().empty()) c.likes = p["toolbar"]["likeCountLiked"].str();
            }
            return true;
        }
        return false;
    }
    bool one(const Json& v, Comment& c) {
        if (v["comment"]["commentRenderer"].isObject()) return fromRenderer(v["comment"]["commentRenderer"], c);
        if (v["commentRenderer"].isObject()) return fromRenderer(v["commentRenderer"], c);
        const Json& vm = v["commentViewModel"];
        if (vm["commentViewModel"].isObject()) return fromViewModel(vm["commentViewModel"], c);
        if (vm["commentKey"].isString()) return fromViewModel(vm, c);
        return false;
    }
    void walk(const Json& o, int depth = 0) {
        if (depth > 64) return;
        if (o.isArray()) {
            for (const Json& v : o.arr) walk(v, depth + 1);
            return;
        }
        if (!o.isObject()) return;
        for (const auto& kv : o.obj) {
            const std::string& k = kv.first;
            const Json& v = kv.second;
            Comment c;
            if (k == "commentThreadRenderer") {
                if (one(v, c)) {
                    c.replies = findKey(v["replies"], "continuationCommand")["token"].str();
                    out.items.push_back(c);
                }
            } else if (k == "commentRenderer") {  // a reply
                if (fromRenderer(v, c)) out.items.push_back(c);
            } else if (k == "commentViewModel" && (v["commentKey"].isString() || v["commentViewModel"].isObject())) {
                if (fromViewModel(v["commentKey"].isString() ? v : v["commentViewModel"], c)) out.items.push_back(c);
            } else if (k == "continuationItemRenderer") {
                std::string t = findKey(v, "continuationCommand")["token"].str();
                if (!t.empty()) out.next = t;
            } else if (k == "createCommentParams" && v.isString()) {
                out.createParams = v.s;
            } else if (k == "frameworkUpdates" || k == "responseContext") {
            } else if (v.isObject() || v.isArray()) {
                walk(v, depth + 1);
            }
        }
    }
};

// The comments' first token on a video's page: in its comments section / panel.
std::string commentsToken(const Json& o, int depth = 0) {
    if (depth > 64) return "";
    if (o.isArray()) {
        for (const Json& v : o.arr) {
            std::string t = commentsToken(v, depth + 1);
            if (!t.empty()) return t;
        }
    } else if (o.isObject()) {
        if (o["sectionIdentifier"].str().find("comment") != std::string::npos ||
            o["panelIdentifier"].str().find("comment") != std::string::npos) {
            std::string t = findKey(o, "continuationCommand")["token"].str();
            if (!t.empty()) return t;
        }
        for (const auto& kv : o.obj) {
            std::string t = commentsToken(kv.second, depth + 1);
            if (!t.empty()) return t;
        }
    }
    return "";
}

}  // namespace

// Signed-in calls as one of several YouTube apps (comments: which one gives reply buttons and the box is tested).
static const int kCommentClients = 5;
static const char* const kCommentClientName[kCommentClients] = {"ANDROID_VR", "TVHTML5", "ANDROID", "IOS", "MWEB"};
static int s_commentClient = 0;  // the app used (0: ANDROID_VR; the probe below is off)
static bool callAs(int client, const std::string& api, const std::string& fields, Json& out, std::string& err) {
    static const char* const ctx[kCommentClients] = {
        nullptr,  // (kVr)
        "{\"client\":{\"clientName\":\"TVHTML5\",\"clientVersion\":\"7.20250120.19.00\",\"hl\":\"en\",\"gl\":\"US\"}}",
        "{\"client\":{\"clientName\":\"ANDROID\",\"clientVersion\":\"20.10.38\",\"osName\":\"Android\",\"osVersion\":\"14\","
        "\"androidSdkVersion\":34,\"hl\":\"en\",\"gl\":\"US\"}}",
        "{\"client\":{\"clientName\":\"IOS\",\"clientVersion\":\"20.10.4\",\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\","
        "\"osName\":\"iPhone\",\"osVersion\":\"18.3.2.22D82\",\"hl\":\"en\",\"gl\":\"US\"}}",
        "{\"client\":{\"clientName\":\"MWEB\",\"clientVersion\":\"2.20241202.07.00\",\"hl\":\"en\",\"gl\":\"US\"}}",
    };
    if (client <= 0 || client >= kCommentClients) return call(api, fields, true, out, err);
    std::string token = accessToken();
    if (token.empty()) {
        err = "couldn't refresh the YouTube sign-in";
        return false;
    }
    std::vector<std::string> headers{"Authorization: Bearer " + token};
    std::string body = "{\"context\":" + std::string(ctx[client]) + (fields.empty() ? "" : "," + fields) + "}";
    u64 t0 = osGetTime();
    http::Response r = http::request("https://www.youtube.com/youtubei/v1/" + api + "?prettyPrint=false", &body, headers);
    applog::log("youtube: %s (%s, signed in) %u KB in %llu ms%s", api.c_str(), kCommentClientName[client],
                (unsigned)(r.body.size() >> 10), osGetTime() - t0, r.ok ? "" : (" " + r.error).c_str());
    if (!r.ok) {
        Json e;
        err = "YouTube: " + (Json::parse(r.body, e) && !e["error"]["message"].str().empty() ? e["error"]["message"].str() : r.error);
        return false;
    }
    if (!Json::parse(r.body, out)) {
        err = "YouTube sent something unreadable";
        return false;
    }
    return true;
}

bool comments(const std::string& videoId, Comments& out, const std::string& cont) {
    out = Comments();
    std::string token = cont;
    if (token.empty()) {
        Json j;
        if (!call("next", "\"videoId\":" + Json::quote(videoId), false, j, out.error)) return false;
        token = commentsToken(j);
        if (token.empty()) {
            out.error = "Comments are turned off for this video.";
            return false;
        }
    }
    Json j;
    bool authed = signedIn();  // signed in: as the account (the box to post one comes with it)
    std::string field = "\"continuation\":" + Json::quote(token);
    // Signed in: which YouTube app sends reply buttons and the comment box with this (TV-style) sign-in isn't known:
    // as the VR app (the sign-in's own) 20 comments came with like buttons only, as the website HTTP 400. The first
    // time, each app is asked and logged; the best one is kept for this run.
    bool got = false;
    if (authed) {
        if (s_commentClient < 0 && false) {
            int best = -1, bestScore = -1;
            Json bestJ;
            for (int c = 0; c < kCommentClients; ++c) {
                Json t;
                std::string e;
                if (!callAs(c, "next", field, t, e)) {
                    applog::log("youtube: comments as %s: %s", kCommentClientName[c], e.c_str());
                    continue;
                }
                Comments probe;
                CommentWalk pw{probe, {}};
                collectEntities(t["frameworkUpdates"], pw.ents);
                pw.walk(t);
                if (probe.createParams.empty()) probe.createParams = findKey(t, "createCommentParams").str();
                int rep = 0, tok = 0;
                for (const Comment& c2 : probe.items) rep += !c2.replyParams.empty(), tok += !c2.replies.empty();
                applog::log("youtube: comments as %s: %u, %d with reply, %d with replies to open, comment box %s",
                            kCommentClientName[c], (unsigned)probe.items.size(), rep, tok, probe.createParams.empty() ? "no" : "yes");
                const int score = (probe.items.empty() ? 0 : 1) + (tok > 0 ? 2 : 0) + (rep > 0 ? 4 : 0) + (probe.createParams.empty() ? 0 : 8);
                if (score > bestScore) best = c, bestScore = score, bestJ = t;
            }
            if (best >= 0) {
                s_commentClient = best;
                applog::log("youtube: comments: using %s from now on", kCommentClientName[best]);
                j = bestJ;
                got = true;
            }
        } else {
            got = callAs(s_commentClient, "next", field, j, out.error);
        }
    }
    const char* how = authed && got ? kCommentClientName[s_commentClient] : "signed out";
    if (!got) {
        out.error.clear();
        if (!call("next", field, false, j, out.error)) return false;
    }
    CommentWalk w{out, {}};
    collectEntities(j["frameworkUpdates"], w.ents);
    w.walk(j);
    if (out.createParams.empty()) out.createParams = findKey(j, "createCommentParams").str();
    // Signed in, YouTube leaves out the links to a comment's replies (VR and TV apps: 0 of 20); the signed-out
    // answer has them: copied over by author and text. A replies page that comes back empty signed in: asked signed
    // out.
    if (authed && got) {
        int tok = 0;
        for (const Comment& c : out.items) tok += !c.replies.empty();
        if (tok == 0 && !out.items.empty()) {
            Json g;
            std::string e;
            if (call("next", field, false, g, e)) {
                Comments guest;
                CommentWalk gw{guest, {}};
                collectEntities(g["frameworkUpdates"], gw.ents);
                gw.walk(g);
                int copied = 0;
                for (Comment& c : out.items)
                    for (const Comment& gc : guest.items)
                        if (!gc.replies.empty() && gc.author == c.author && gc.text == c.text) {
                            c.replies = gc.replies;
                            if (c.replyCount <= 0) c.replyCount = gc.replyCount;
                            ++copied;
                            break;
                        }
                applog::log("youtube: replies' links from the signed-out answer: %d of %u", copied, (unsigned)out.items.size());
            }
        }
    }
    if (authed && got && out.items.empty() && !cont.empty()) {  // (a replies page)
        Json g;
        std::string e;
        if (call("next", field, false, g, e)) {
            CommentWalk gw{out, {}};
            collectEntities(g["frameworkUpdates"], gw.ents);
            gw.walk(g);
            applog::log("youtube: none signed in, %u signed out", (unsigned)out.items.size());
        }
    }
    {  // (how YouTube offers liking a comment, signed in: measured on the console, the PC can't see it signed out)
        int likable = 0;
        int repliable = 0;
        for (const Comment& c : out.items) likable += !c.likeAct.empty(), repliable += !c.replyParams.empty();
        applog::log("youtube: %u comments, %d with a like button, %d with reply, comment box %s (%s)", (unsigned)out.items.size(),
                    likable, repliable, out.createParams.empty() ? "no" : "yes", how);
    }
    // (an authed answer without it: none posted here)
    return true;
}

// ---- live chat ---- Only the desktop site's app has it (the mobile site's answer for a live has no chat; the
// desktop's "next" gives the chat's token, live_chat/get_live_chat the latest messages, the next token and when to
// ask).
static bool callWeb(const std::string& api, const std::string& fields, bool authed, Json& out, std::string& err) {
    static const char* kWeb = "{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20241202.07.00\",\"hl\":\"en\",\"gl\":\"US\"}}";
    std::vector<std::string> headers;
    if (authed) {
        std::string token = accessToken();
        if (token.empty()) {
            err = "sign in to YouTube first";
            return false;
        }
        headers.push_back("Authorization: Bearer " + token);
    }
    std::string body = "{\"context\":" + std::string(kWeb) + (fields.empty() ? "" : "," + fields) + "}";
    u64 t0 = osGetTime();
    http::Response r = http::request("https://www.youtube.com/youtubei/v1/" + api + "?prettyPrint=false", &body, headers);
    applog::log("youtube: %s (web%s) %u KB in %llu ms%s", api.c_str(), authed ? ", signed in" : "", (unsigned)(r.body.size() >> 10),
                osGetTime() - t0, r.ok ? "" : (" " + r.error).c_str());
    if (!r.ok) {
        Json e;
        err = "YouTube: " + (Json::parse(r.body, e) && !e["error"]["message"].str().empty() ? e["error"]["message"].str() : r.error);
        return false;
    }
    if (!Json::parse(r.body, out)) {
        err = "YouTube sent something unreadable";
        return false;
    }
    return true;
}

static std::string chatText(const Json& runs) {
    std::string s;
    for (size_t i = 0; i < runs.size(); ++i) {
        const Json& r = runs[i];
        if (r["text"].isString()) s += r["text"].s;
        else if (r["emoji"].isObject()) {  // (the 3DS's font has no emoji: its short name)
            const Json& e = r["emoji"];
            std::string n = e["shortcuts"].size() ? e["shortcuts"][(size_t)0].str() : e["emojiId"].str();
            s += n;
        }
    }
    return s;
}

bool liveChat(const std::string& videoId, const std::string& cont, LiveChat& out) {
    out = LiveChat();
    std::string token = cont;
    if (token.empty()) {
        Json j;
        if (!callWeb("next", "\"videoId\":" + Json::quote(videoId), false, j, out.error)) return false;
        const Json& lc = findKey(j, "liveChatRenderer");
        const Json& c0 = lc["continuations"][(size_t)0];
        token = c0["reloadContinuationData"]["continuation"].str();
        if (token.empty()) {
            out.error = "This video has no live chat.";
            return false;
        }
    }
    Json j;
    const std::string field = "\"continuation\":" + Json::quote(token);
    const bool authed = signedIn();  // signed in: as the account (what sending needs comes with it)
    if (!(authed && callWeb("live_chat/get_live_chat", field, true, j, out.error))) {
        out.error.clear();
        if (!callWeb("live_chat/get_live_chat", field, false, j, out.error)) return false;
    }
    const Json& lcc = j["continuationContents"]["liveChatContinuation"];
    const Json& actions = lcc["actions"];
    for (size_t i = 0; i < actions.size(); ++i) {
        const Json& item = actions[i]["addChatItemAction"]["item"];
        const Json& t = item["liveChatTextMessageRenderer"];
        const Json& p = item["liveChatPaidMessageRenderer"];
        const Json& m = t.isObject() ? t : p;
        if (!m.isObject()) continue;
        ChatMessage msg;
        msg.author = text(m["authorName"]);
        msg.text = chatText(m["message"]["runs"]);
        if (p.isObject()) msg.amount = text(p["purchaseAmountText"]);
        if (msg.text.empty() && msg.amount.empty()) continue;
        out.items.push_back(std::move(msg));
    }
    const Json& nc = lcc["continuations"][(size_t)0];
    for (const char* k : {"invalidationContinuationData", "timedContinuationData", "reloadContinuationData"}) {
        if (!nc[k].isObject()) continue;
        out.next = nc[k]["continuation"].str();
        int ms = atoi(nc[k]["timeoutMs"].str("0").c_str());
        if (!ms) ms = (int)nc[k]["timeoutMs"].num(0);
        if (ms > 0) out.waitMs = std::max(3000, std::min(30000, ms));
        break;
    }
    out.sendParams = findKey(j, "sendLiveChatMessageEndpoint")["params"].str();
    return true;
}

bool sendChat(const std::string& sendParams, const std::string& textIn, std::string& err) {
    Json j;
    return callWeb("live_chat/send_message",
                   "\"params\":" + Json::quote(sendParams) + ",\"richMessage\":{\"textSegments\":[{\"text\":" + Json::quote(textIn) + "}]}",
                   true, j, err);
}

bool postComment(const std::string& createParams, const std::string& textIn, std::string& err) {
    Json j;
    const std::string f = "\"createCommentParams\":" + Json::quote(createParams) + ",\"commentText\":" + Json::quote(textIn);
    if (!callAs(s_commentClient, "comment/create_comment", f, j, err)) {  // (as the app the box came from)
        applog::log("youtube: comment: %s", err.c_str());
        return false;
    }
    std::string status = j["actionResult"]["status"].str(j["actions"].size() ? "STATUS_SUCCEEDED" : "");
    if (status.empty() || status == "STATUS_SUCCEEDED") return true;
    err = "YouTube didn't take the comment (" + status + ")";
    return false;
}

bool postReply(const std::string& replyParams, const std::string& textIn, std::string& err) {
    if (replyParams.empty()) {
        err = "YouTube doesn't allow replying with this TV-style sign-in";
        return false;
    }
    Json j;
    const std::string f = "\"createReplyParams\":" + Json::quote(replyParams) + ",\"commentText\":" + Json::quote(textIn);
    if (!callAs(s_commentClient, "comment/create_comment_reply", f, j, err)) {
        applog::log("youtube: reply: %s", err.c_str());
        return false;
    }
    std::string status = j["actionResult"]["status"].str(j["actions"].size() ? "STATUS_SUCCEEDED" : "");
    if (status.empty() || status == "STATUS_SUCCEEDED") return true;
    err = "YouTube didn't take the reply (" + status + ")";
    return false;
}

bool commentAction(const std::string& action, std::string& err) {
    if (action.empty()) {
        err = "YouTube offers no button for that here";
        return false;
    }
    Json j;
    if (!call("comment/perform_comment_action", "\"actions\":[" + Json::quote(action) + "]", true, j, err)) return false;
    const std::string status = j["actionResults"][(size_t)0]["status"].str();
    if (status.empty() || status == "STATUS_SUCCEEDED") return true;
    err = "YouTube didn't take it (" + status + ")";
    return false;
}

// ---- playlists ----

bool myPlaylists(Page& out) {
    out = Page();
    Item wl, ll;
    wl.kind = ll.kind = Kind::Playlist;
    wl.id = "WL", wl.title = "Watch later";
    ll.id = "LL", ll.title = "Liked videos";
    Page p;
    bool ok = browse("FEplaylist_aggregation", "", true, p, "");
    if (!ok || p.items.empty()) {
        std::string err = p.error;
        ok = browse("FElibrary", "", true, p, "") || ok;
        if (!ok) {
            out.error = p.error.empty() ? err : p.error;
            return false;
        }
    }
    out.items.push_back(wl);
    out.items.push_back(ll);
    for (Item& it : p.items)
        if (it.kind == Kind::Playlist && it.id != "WL" && it.id != "LL") {
            bool dup = false;
            for (const Item& o : out.items) dup = dup || o.id == it.id;
            if (!dup) out.items.push_back(std::move(it));
        }
    return true;
}

bool saveTargets(const std::string& videoId, std::vector<SaveTarget>& out, std::string& err) {
    out.clear();
    Json j;
    if (!call("playlist/get_add_to_playlist", "\"videoIds\":[" + Json::quote(videoId) + "],\"excludeWatchLater\":false", true, j, err))
        return false;
    std::vector<const Json*> found;
    struct F {
        static void go(const Json& o, std::vector<const Json*>& f, int d) {
            if (d > 64) return;
            if (o.isArray()) for (const Json& v : o.arr) go(v, f, d + 1);
            else if (o.isObject())
                for (const auto& kv : o.obj) {
                    if (kv.first == "playlistAddToOptionRenderer") f.push_back(&kv.second);
                    else go(kv.second, f, d + 1);
                }
        }
    };
    F::go(j, found, 0);
    for (const Json* p : found) {
        SaveTarget t;
        t.id = (*p)["playlistId"].str();
        t.title = text((*p)["title"]);
        t.contains = (*p)["containsSelectedVideos"].str() == "ALL";
        if (!t.id.empty()) out.push_back(t);
    }
    if (out.empty()) err = "YouTube listed no playlists";
    return !out.empty();
}

bool playlistEdit(const std::string& playlistId, const std::string& videoId, bool add, std::string& err) {
    Json j;
    std::string action = add ? "{\"addedVideoId\":" + Json::quote(videoId) + ",\"action\":\"ACTION_ADD_VIDEO\"}"
                             : "{\"removedVideoId\":" + Json::quote(videoId) + ",\"action\":\"ACTION_REMOVE_VIDEO_BY_VIDEO_ID\"}";
    if (!call("browse/edit_playlist", "\"playlistId\":" + Json::quote(playlistId) + ",\"actions\":[" + action + "]", true, j, err))
        return false;
    std::string st = j["status"].str("STATUS_SUCCEEDED");
    if (st == "STATUS_SUCCEEDED") return true;
    err = "YouTube didn't change the playlist (" + st + ")";
    return false;
}

bool playlistCreate(const std::string& title, const std::string& videoId, int privacy, std::string& err) {
    static const char* kinds[] = {"PRIVATE", "UNLISTED", "PUBLIC"};
    Json j;
    if (!call("playlist/create",
              "\"title\":" + Json::quote(title) + ",\"privacyStatus\":\"" + kinds[privacy < 0 || privacy > 2 ? 0 : privacy] +
                  "\"" + (videoId.empty() ? "" : ",\"videoIds\":[" + Json::quote(videoId) + "]"),
              true, j, err))
        return false;
    if (!j["playlistId"].str().empty()) return true;
    err = "YouTube didn't make the playlist";
    return false;
}

// ---- signed out: channels kept on the SD card ----

namespace {
const char* kGuestFile = APP_DIR "/youtube_guest.json";

std::vector<Item> loadGuest() {
    std::vector<Item> out;
    Json j;
    if (!Json::parse(storage::readFile(kGuestFile), j)) return out;
    const Json& ch = j["channels"];
    for (size_t i = 0; i < ch.size(); ++i) {
        Item it;
        it.kind = Kind::Channel;
        it.id = ch[i]["id"].str();
        it.title = ch[i]["title"].str();
        it.thumb = ch[i]["thumb"].str();
        if (!it.id.empty()) out.push_back(it);
    }
    return out;
}

void saveGuest(const std::vector<Item>& ch) {
    std::string s = "{\"channels\":[";
    for (size_t i = 0; i < ch.size(); ++i)
        s += std::string(i ? "," : "") + "{\"id\":" + Json::quote(ch[i].id) + ",\"title\":" + Json::quote(ch[i].title) +
             ",\"thumb\":" + Json::quote(ch[i].thumb) + "}";
    storage::writeFile(kGuestFile, s + "]}\n");
}

// "3 days ago" -> seconds back (rough; "" or unknown: far back)
double ageSeconds(const std::string& age) {
    double n = atof(age.c_str());
    if (n <= 0) n = 1;
    static const struct { const char* unit; double s; } units[] = {
        {"second", 1}, {"minute", 60}, {"hour", 3600}, {"day", 86400}, {"week", 604800}, {"month", 2592000}, {"year", 31536000}};
    for (const auto& u : units)
        if (age.find(u.unit) != std::string::npos) return n * u.s;
    return 1e12;
}
}  // namespace

std::vector<Item> guestChannels() {
    lock();
    std::vector<Item> v = loadGuest();
    unlock();
    return v;
}

bool guestSubscribed(const std::string& channelId) {
    for (const Item& it : guestChannels())
        if (it.id == channelId) return true;
    return false;
}

void guestSubscribe(const Item& channel, bool on) {
    lock();
    std::vector<Item> v = loadGuest();
    for (auto it = v.begin(); it != v.end();)
        it = it->id == channel.id ? v.erase(it) : it + 1;
    if (on) {
        Item c = channel;
        c.kind = Kind::Channel;
        v.insert(v.begin(), c);
    }
    saveGuest(v);
    unlock();
}

namespace {
const char* kHistoryFile = APP_DIR "/youtube_history.json";

std::vector<Item> loadHistory() {
    std::vector<Item> out;
    Json j;
    if (!Json::parse(storage::readFile(kHistoryFile), j)) return out;
    const Json& v = j["videos"];
    for (size_t i = 0; i < v.size(); ++i) {
        Item it;
        it.kind = v[i]["short"].boolean() ? Kind::Short : Kind::Video;
        it.id = v[i]["id"].str();
        it.title = v[i]["title"].str();
        it.channel = v[i]["channel"].str();
        it.channelId = v[i]["channelId"].str();
        it.thumb = v[i]["thumb"].str();
        it.length = v[i]["length"].str();
        if (!it.id.empty()) out.push_back(it);
    }
    return out;
}
}  // namespace

void historyAdd(const Item& video) {
    if (video.id.empty()) return;
    lock();
    std::vector<Item> v = loadHistory();
    for (auto it = v.begin(); it != v.end();)
        it = it->id == video.id ? v.erase(it) : it + 1;
    v.insert(v.begin(), video);
    if (v.size() > 200) v.resize(200);
    std::string s = "{\"videos\":[";
    for (size_t i = 0; i < v.size(); ++i)
        s += std::string(i ? "," : "") + "{\"id\":" + Json::quote(v[i].id) + ",\"title\":" + Json::quote(v[i].title) +
             ",\"channel\":" + Json::quote(v[i].channel) + ",\"channelId\":" + Json::quote(v[i].channelId) +
             ",\"thumb\":" + Json::quote(v[i].thumb) + ",\"length\":" + Json::quote(v[i].length) +
             (v[i].kind == Kind::Short ? ",\"short\":true" : "") + "}";
    storage::writeFile(kHistoryFile, s + "]}\n");
    unlock();
}

void historyClear() {
    lock();
    storage::writeFile(kHistoryFile, "{\"videos\":[]}\n");
    unlock();
}

bool history(Page& out, const std::string& cont, bool& fromYoutube) {
    out = Page();
    fromYoutube = false;
    if (signedIn()) {
        Page p;
        if (browse("FEhistory", "", true, p, cont) && (!p.items.empty() || !cont.empty())) {
            out = std::move(p);
            fromYoutube = true;
            return true;
        }
        applog::log("youtube: the account's history: %s", p.error.empty() ? "none came" : p.error.c_str());
        if (!cont.empty()) return false;
    }
    lock();
    out.items = loadHistory();
    unlock();
    return true;
}

bool guestFeed(Page& out) {
    out = Page();
    std::vector<Item> chans = guestChannels();
    std::vector<std::pair<double, Item>> all;
    size_t asked = 0;
    for (const Item& ch : chans) {
        if (++asked > 20) break;  // (each is a request: the first 20)
        Page p;
        if (!channel(ch.id, 0, p, "")) continue;
        int n = 0;
        for (Item& it : p.items) {
            if (it.kind != Kind::Video || ++n > 6) continue;
            if (it.channel.empty()) it.channel = ch.title, it.channelId = ch.id;
            all.emplace_back(ageSeconds(it.age), std::move(it));
        }
    }
    std::stable_sort(all.begin(), all.end(), [](const std::pair<double, Item>& a, const std::pair<double, Item>& b) {
        return a.first < b.first;
    });
    for (auto& a : all) out.items.push_back(std::move(a.second));
    return true;
}

// ---- account ----

bool signedIn() {
    lock();
    loadLocked();
    bool in = !s_refresh.empty();
    unlock();
    return in;
}

std::string accountName() {
    lock();
    loadLocked();
    std::string n = s_name;
    unlock();
    return n;
}

bool signInStart(std::string& userCode, std::string& verifyUrl, int& interval, std::string& err) {
    if (!ytkeys::ready()) {
        err = "YouTube's keys aren't downloaded yet";
        return false;
    }
    char dev[32];
    snprintf(dev, sizeof dev, "3ds-%lld", (long long)time(nullptr));
    http::Response r = http::postForm(kDeviceCodeUrl, "client_id=" + form(kClientId()) + "&scope=" + form(kScope) +
                                                          "&device_id=" + dev + "&device_model=NINTENDO3DS");
    Json j;
    if (!Json::parse(r.body, j) || j["device_code"].str().empty()) {
        err = "YouTube didn't give a sign-in code (" + (j["error"].str().empty() ? r.error : j["error"].str()) + ")";
        return false;
    }
    userCode = j["user_code"].str();
    verifyUrl = j["verification_url"].str("google.com/device");
    interval = (int)j["interval"].num(5);
    lock();
    s_deviceCode = j["device_code"].str();
    unlock();
    return true;
}

int signInPoll(std::string& err) {
    lock();
    std::string code = s_deviceCode;
    unlock();
    if (code.empty()) {
        err = "start signing in first";
        return -1;
    }
    http::Response r = http::postForm(kTokenUrl, "client_id=" + form(kClientId()) + "&client_secret=" + form(kClientSecret()) +
                                                     "&code=" + form(code) + "&grant_type=" + form("http://oauth.net/grant_type/device/1.0"));
    Json j;
    Json::parse(r.body, j);
    std::string e = j["error"].str();
    if (r.status == 428 || e == "authorization_pending" || e == "slow_down") return 0;
    if (j["refresh_token"].str().empty()) {
        err = e == "expired_token" ? "the code ran out: start again" : e == "access_denied" ? "the sign-in was turned down"
                                                                     : "YouTube: " + (e.empty() ? r.error : e);
        lock();
        s_deviceCode.clear();
        unlock();
        return -1;
    }
    lock();
    s_deviceCode.clear();
    s_refresh = j["refresh_token"].str();
    s_access = j["access_token"].str();
    s_accessUntil = osGetTime() + (u64)(j["expires_in"].num(3600)) * 1000;
    s_name.clear();
    saveLocked();
    unlock();
    // The account's name, for Settings / the YouTube tab
    Json acc;
    std::string aerr;
    if (call("account/accounts_list", "", true, acc, aerr)) {
        std::string name = text(findKey(acc, "accountName"));
        if (name.empty()) name = text(findKey(acc, "channelHandle"));
        if (!name.empty()) {
            lock();
            s_name = name;
            saveLocked();
            unlock();
        }
    }
    applog::log("youtube account: signed in%s", accountName().empty() ? "" : (" as " + accountName()).c_str());
    return 1;
}

void signOut() {
    lock();
    std::string token = s_access.empty() ? s_refresh : s_access;
    s_refresh.clear(), s_access.clear(), s_name.clear(), s_deviceCode.clear();
    s_accessUntil = 0;
    s_loaded = true;
    saveLocked();
    unlock();
    if (!token.empty()) http::postForm(kRevokeUrl, "token=" + form(token));
}

std::string playerToken() { return accessToken(); }

bool like(const std::string& videoId, int how, std::string& err) {
    const char* api = how > 0 ? "like/like" : how < 0 ? "like/dislike" : "like/removelike";
    Json j;
    return call(api, "\"target\":{\"videoId\":" + Json::quote(videoId) + "}", true, j, err);
}

bool subscribe(const std::string& channelId, bool on, std::string& err) {
    Json j;
    return call(on ? "subscription/subscribe" : "subscription/unsubscribe", "\"channelIds\":[" + Json::quote(channelId) + "]",
                true, j, err);
}

}  // namespace ytapi
