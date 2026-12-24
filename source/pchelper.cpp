#include "pchelper.h"
#include "brand.h"
#include "threads.h"

#include "applog.h"

#include <3ds.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstring>

#include "http.h"
#include "json.h"

namespace pchelper {

static const uint16_t kDiscoveryPort = 11478;

static LightLock s_lock;
static Thread s_thread = nullptr;
static volatile bool s_quit = false;
static std::string s_base, s_name, s_activeId, s_activeText;
static bool s_available = false;
static bool s_sbs = false, s_sbsBusy = false, s_proxy = false, s_ytRelay = false;
static bool s_offline = false;  // the helper does offline downloads (/offline/...)
static bool s_video = true;     // it has FFmpeg (the helper downloads it on first run, the user may say no)
static bool s_offline3d = false;  // ... also converted to 3D (/offline/start?sbs=1)
static int s_diskFree = -1;         // the PC's free MB on the helper's drive (-1 unknown)
static std::string s_diskDrive;
static volatile bool s_wantSetup = false, s_wake = false;
static std::string s_sbsText;
static std::string s_wantPath;  // a request for the helper thread (model choice, test)
static pchelper::Depth s_depth;

// Broadcasts "S3DS-HELPER?" and waits briefly for "S3DS-HELPER <port> <name>".
static bool discover(std::string& base, std::string& name) {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0) return false;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

    const char msg[] = "S3DS-HELPER?";
    sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(kDiscoveryPort);
    // Everyone on the network, plus this network's own broadcast address
    // (x.y.z.255) and its router (a phone sharing its internet is the router).
    uint32_t me = (uint32_t)gethostid();  // network order
    uint32_t targets[3] = {INADDR_BROADCAST, (me & htonl(0xFFFFFF00)) | htonl(0xFF), (me & htonl(0xFFFFFF00)) | htonl(1)};
    for (uint32_t t : targets) {
        to.sin_addr.s_addr = t == INADDR_BROADCAST ? htonl(INADDR_BROADCAST) : t;
        sendto(fd, msg, sizeof msg - 1, 0, (sockaddr*)&to, sizeof to);
    }

    bool found = false;
    u64 until = osGetTime() + 1500;
    while (!found && !s_quit && osGetTime() < until) {
        pollfd pf = {fd, POLLIN, 0};
        poll(&pf, 1, 100);
        char buf[256];
        sockaddr_in from;
        socklen_t len = sizeof from;
        int n = recvfrom(fd, buf, sizeof buf - 1, 0, (sockaddr*)&from, &len);
        if (n <= 0) continue;
        buf[n] = 0;
        int port = 0;
        char host[200] = {0};
        if (sscanf(buf, "S3DS-HELPER %d %199[^\n]", &port, host) >= 1 && port > 0 && port < 65536) {
            char ip[32];
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
            base = std::string("http://") + ip + ":" + std::to_string(port);
            name = host[0] ? host : ip;
            found = true;
        }
    }
    closesocket(fd);
    return found;
}

static void run(void*) {
    u64 nextCheck = 0, nextPoll = 0;
    while (!s_quit) {
        threads::parkWhileAway();  // (the HOME Menu has the console)
        u64 now = osGetTime();
        LightLock_Lock(&s_lock);
        bool have = s_available;
        std::string base = s_base, active = s_activeId;
        LightLock_Unlock(&s_lock);

        if (now >= nextCheck || s_wantSetup || s_wake) {
            s_wake = false;
            bool ok = false;
            std::string name;
            if (have) {
                http::Response r = http::get(base + "/hello");
                Json j;
                ok = r.ok && Json::parse(r.body, j) && (j["app"].str() == "STREDS Helper"
                                                        );
                if (ok) {
                    const Json& s3 = j["sbs3d"];
                    std::string txt;
                    if (j["sbs"].boolean(false)) txt = "ready" + (s3["device"].str().empty() ? "" : " (" + s3["device"].str() + ")");
                    else if (!s3["supported"].boolean(true)) txt = "not available on this PC";
                    else if (s3["state"].str() == "downloading")
                        txt = "PC is downloading it: " + std::to_string((int)(s3["progress"].num() * 100)) + "%";
                    else if (!s3["error"].str().empty()) txt = "download failed: " + s3["error"].str();
                    else txt = "not set up on the PC yet";
                    if (!s3["testing"].str().empty()) txt = "testing: " + s3["testing"].str();
                    Depth dp;
                    dp.autoPick = s3["auto"].boolean(true);
                    dp.model = (int)s3["model"].num(392);
                    dp.best = (int)s3["best"].num(-1);
                    dp.inUse = (int)s3["using"].num(392);
                    dp.results = s3["results"].str();
                    dp.testing = s3["testing"].str();
                    LightLock_Lock(&s_lock);
                    s_depth = dp;
                    s_sbs = j["sbs"].boolean(false);
                    s_proxy = j["proxy"].boolean(false);
                    s_ytRelay = j["ytRelay"].boolean(false);
                    s_offline = j["offline"].boolean(false);
                    s_video = j["ffmpeg"].boolean(true);  // (older helpers: always had it)
                    s_offline3d = j["offline3d"].boolean(false);
                    s_diskFree = j["diskTotalMB"].num(0) > 0 ? (int)j["diskFreeMB"].num(0) : -1;
                    s_diskDrive = j["diskDrive"].str();
                    s_sbsText = txt;
                    s_sbsBusy = s3["state"].str() == "downloading" || !s3["testing"].str().empty();
                    LightLock_Unlock(&s_lock);
                }
            }
            bool wantSetup = false;
            LightLock_Lock(&s_lock);
            wantSetup = s_wantSetup;
            s_wantSetup = false;
            LightLock_Unlock(&s_lock);
            if (ok && wantSetup) http::get(base + "/setup3d");
            LightLock_Lock(&s_lock);
            std::string path = s_wantPath;
            s_wantPath.clear();
            LightLock_Unlock(&s_lock);
            if (ok && !path.empty()) {
                http::get(base + path);
                nextCheck = 0;  // show the change at once
            }
            if (!ok) ok = discover(base, name);
            LightLock_Lock(&s_lock);
            s_available = ok;
            if (ok) {
                s_base = base;
                if (!name.empty()) s_name = name;
            }
            LightLock_Unlock(&s_lock);
            // Look often until found, then just check it's still there (often while 3D downloads).
            LightLock_Lock(&s_lock);
            bool busy = s_sbsBusy || s_wantSetup;
            LightLock_Unlock(&s_lock);
            nextCheck = osGetTime() + (busy && ok ? 2000 : ok ? 30000 : have ? 2000 : 10000);
        }

        if (!active.empty() && now >= nextPoll) {
            Status st;
            std::string err;
            bool ok = status(active, st, err);
            LightLock_Lock(&s_lock);
            if (s_activeId == active) s_activeText = ok ? st.text : "";
            LightLock_Unlock(&s_lock);
            nextPoll = osGetTime() + 2000;
        }
        svcSleepThread(100000000LL);
    }
}

bool canOffline() {
    LightLock_Lock(&s_lock);
    bool r = s_offline && s_available;
    LightLock_Unlock(&s_lock);
    return r;
}

bool canOffline3d() {
    LightLock_Lock(&s_lock);
    bool r = s_offline3d && s_available;
    LightLock_Unlock(&s_lock);
    return r;
}

bool canRelayVideo() {
    LightLock_Lock(&s_lock);
    bool r = s_ytRelay && s_available;
    LightLock_Unlock(&s_lock);
    return r;
}

bool canProxy() {
    LightLock_Lock(&s_lock);
    bool r = s_proxy && s_available;
    LightLock_Unlock(&s_lock);
    return r;
}

bool sbsReady() {
    LightLock_Lock(&s_lock);
    bool r = s_sbs && s_available;
    LightLock_Unlock(&s_lock);
    return r;
}

int diskFreeMB(std::string* drive) {
    LightLock_Lock(&s_lock);
    int r = s_available ? s_diskFree : -1;
    if (drive) *drive = s_diskDrive;
    LightLock_Unlock(&s_lock);
    return r;
}

std::string sbsText() {
    LightLock_Lock(&s_lock);
    std::string r = s_available ? s_sbsText : "no PC helper found";
    LightLock_Unlock(&s_lock);
    return r;
}

Depth depth() {
    LightLock_Lock(&s_lock);
    Depth d = s_depth;
    LightLock_Unlock(&s_lock);
    return d;
}

void setDepthModel(int model) {
    LightLock_Lock(&s_lock);
    s_wantPath = "/depth3d?model=" + (model < 0 ? std::string("auto") : std::to_string(model));
    s_depth.autoPick = model < 0;
    if (model >= 0) s_depth.model = model;
    s_wake = true;  // wakes the thread
    LightLock_Unlock(&s_lock);
}

void testDepth() {
    LightLock_Lock(&s_lock);
    s_wantPath = "/depth3d?test=1";
    s_depth.testing = "starting";
    s_sbsBusy = true;
    s_wake = true;
    LightLock_Unlock(&s_lock);
}

void setup3d() {
    LightLock_Lock(&s_lock);
    s_wantSetup = true;
    s_sbsBusy = true;
    LightLock_Unlock(&s_lock);
}

void start() {
    LightLock_Init(&s_lock);
    s_quit = false;
    s_thread = threadCreate(run, nullptr, 64 * 1024, 0x3A, 0, false);
}

void stop() {
    s_quit = true;
    if (s_thread) {
        threadJoin(s_thread, U64_MAX);
        threadFree(s_thread);
        s_thread = nullptr;
    }
}

bool foundNoFFmpeg() {
    LightLock_Lock(&s_lock);
    bool r = s_available && !s_video;
    LightLock_Unlock(&s_lock);
    return r;
}

bool available() {
    LightLock_Lock(&s_lock);
    bool a = s_available && s_video;  // (videos go to it only when it can convert them)
    LightLock_Unlock(&s_lock);
    return a;
}

std::string name() {
    LightLock_Lock(&s_lock);
    std::string n = s_available ? s_name : "";
    LightLock_Unlock(&s_lock);
    return n;
}

std::string baseUrl() {
    LightLock_Lock(&s_lock);
    std::string b = s_base;
    LightLock_Unlock(&s_lock);
    return b;
}

static std::string queryEscape(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

bool prepare(const std::string& src, std::string& id, std::string& err) {
    std::string base = baseUrl();
    if (base.empty()) { err = "no PC helper found"; return false; }
    http::Response r = http::get(base + "/prepare?src=" + queryEscape(src));
    Json j;
    if (!r.ok || !Json::parse(r.body, j) || j["id"].str().empty()) {
        err = r.ok ? "unexpected reply from the PC helper" : "PC helper: " + r.error;
        return false;
    }
    id = j["id"].str();
    return true;
}

bool status(const std::string& id, Status& out, std::string& err) {
    http::Response r = http::get(baseUrl() + "/status?id=" + queryEscape(id));
    Json j;
    if (!r.ok || !Json::parse(r.body, j)) {
        err = r.ok ? "unexpected reply from the PC helper" : "PC helper: " + r.error;
        return false;
    }
    out.state = j["state"].str();
    out.text = j["text"].str();
    out.error = j["error"].str();
    out.duration = j["duration"].num();
    out.width = (int)j["width"].num();
    out.height = (int)j["height"].num();
    for (int k = 0; k < 2; ++k) {
        const Json& p = j[k ? "pic3d" : "pic2d"];
        int* r = k ? out.pic3d : out.pic2d;
        for (int i = 0; i < 4; ++i) r[i] = p.size() == 4 ? (int)p[i].num() : 0;
    }
    out.audio.clear();
    const Json& a = j["audio"];
    for (size_t i = 0; i < a.size(); ++i) {
        AudioTrack t;
        t.lang = a[i]["lang"].str();
        if (t.lang == "und") t.lang.clear();
        t.title = a[i]["title"].str();
        t.codec = a[i]["codec"].str();
        t.channels = (int)a[i]["channels"].num();
        out.audio.push_back(t);
    }
    return true;
}

static volatile int s_oldFormat = 0;
void setOldFormat(int f) { s_oldFormat = f; }
static volatile int s_kbps = 0;
void setVideoKbps(int k) { s_kbps = k; }

static std::string s_fmtOverride, s_liteForce;
std::string liteQuery() { return std::string("&lite=1&vc=") + (s_oldFormat == 1 ? "mpeg2" : "mobiclip"); }
void setLiteForce(const std::string& q) { s_liteForce = q; }
std::string formatQuery(bool sbs) {
    std::string q;
    if (sbs) q += "&sbs=1";
    // Old 3DS: a format its CPU decodes in time (H.264 is too heavy for it): MobiClip, Nintendo's own 3DS codec, in a
    // moflex stream as Big Top sends; or MPEG-2. A party host with an Old 3DS guest on its helper: that one too.
    if (applog::oldConsole()) q += liteQuery();
    else if (!s_liteForce.empty()) q += s_liteForce;
    if (s_kbps > 0) q += "&kbps=" + std::to_string(s_kbps);
    return q;
}
void setFormatOverride(const std::string& q) { s_fmtOverride = q; }
bool formatOverridden() { return !s_fmtOverride.empty(); }

std::string streamUrl(const std::string& id, double t, int audio, bool sbs) {
    char ts[32];
    snprintf(ts, sizeof ts, "%.3f", t);
    std::string url = baseUrl() + "/stream?id=" + queryEscape(id) + "&t=" + ts;
    if (audio >= 0) url += "&a=" + std::to_string(audio);
    url += s_fmtOverride.empty() ? formatQuery(sbs) : s_fmtOverride;
    return url;
}

static std::string formatParams() {  // as streamUrl: what this console plays
    std::string p;
    if (applog::oldConsole()) p += std::string("&lite=1&vc=") + (s_oldFormat == 1 ? "mpeg2" : "mobiclip");
    if (s_kbps > 0) p += "&kbps=" + std::to_string(s_kbps);
    return p;
}

bool offlineStart(const std::string& id, int audio, std::string& key, std::string& err, bool sbs) {
    std::string url = baseUrl() + "/offline/start?id=" + queryEscape(id) + formatParams();
    if (audio >= 0) url += "&a=" + std::to_string(audio);
    if (sbs) url += "&sbs=1";
    http::Response r = http::get(url);
    Json j;
    if (!r.ok || !Json::parse(r.body, j) || j["key"].str().empty()) {
        err = r.ok ? "unexpected reply from the PC helper" : "PC helper: " + r.error;
        return false;
    }
    key = j["key"].str();
    return true;
}

bool offlineStatus(const std::string& key, OfflineStatus& out, std::string& err) {
    http::Response r = http::get(baseUrl() + "/offline/status?key=" + queryEscape(key));
    if (r.status == 404) {
        out.state = "gone";
        return true;
    }
    Json j;
    if (!r.ok || !Json::parse(r.body, j)) {
        err = r.ok ? "unexpected reply from the PC helper" : "PC helper: " + r.error;
        return false;
    }
    out.state = j["state"].str();
    out.error = j["error"].str();
    out.done = j["done"].num();
    out.duration = j["duration"].num();
    out.size = (long long)j["size"].num();
    return true;
}

std::string offlineFileUrl(const std::string& key) { return baseUrl() + "/offline/file?key=" + queryEscape(key); }

void offlineDelete(const std::string& key) { http::get(baseUrl() + "/offline/delete?key=" + queryEscape(key)); }

void setActive(const std::string& id) {
    LightLock_Lock(&s_lock);
    s_activeId = id;
    s_activeText.clear();
    LightLock_Unlock(&s_lock);
}

std::string activeText() {
    LightLock_Lock(&s_lock);
    std::string t = s_activeText;
    LightLock_Unlock(&s_lock);
    return t;
}

}  // namespace pchelper
