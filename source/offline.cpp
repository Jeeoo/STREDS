#include "offline.h"
#include "brand.h"
#include "threads.h"

#include <3ds.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "json.h"
#include "netstream.h"
#include "pchelper.h"
#include "applog.h"
#include "storage.h"
#include "youtube.h"

namespace offline {

static const char* kDir = APP_DIR "/offline";
static const char* kIndex = APP_DIR "/offline/index.json";

static LightLock s_lock;
static std::vector<Entry> s_entries;
static volatile int s_version = 1;
static Thread s_thread = nullptr;
static volatile bool s_quit = false, s_paused = false;
static std::string s_currentKey;           // the download being worked on
static std::string s_cancelKey;            // removed while it was being worked on
static NetStream* s_net = nullptr;         // its open stream (abort() to interrupt a read)
static std::vector<std::string> s_pcDeletes;  // helper copies to delete (keys), done by the thread
static volatile bool s_interrupt = false;  // the current download should stop (paused, removed, quitting)

static long long fileSize(const std::string& path) {
    struct stat st;
    return !path.empty() && stat(path.c_str(), &st) == 0 ? (long long)st.st_size : -1;
}

static long long freeBytes() {
    FS_ArchiveResource r;
    if (R_FAILED(FSUSER_GetArchiveResource(&r, SYSTEM_MEDIATYPE_SD))) return -1;
    return (long long)r.freeClusters * r.clusterSize;
}

// ---- the list on the SD card ----

static std::string toJson(const std::vector<Entry>& v) {
    std::string out = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        const Entry& e = v[i];
        auto q = [](const std::string& s) { return Json::quote(s); };
        out += std::string(i ? ",\n" : "\n") + "{\"key\":" + q(e.key) + ",\"metaId\":" + q(e.metaId) + ",\"type\":" + q(e.type) +
               ",\"name\":" + q(e.name) + ",\"poster\":" + q(e.poster) + ",\"videoId\":" + q(e.videoId) +
               ",\"label\":" + q(e.label) + ",\"source\":" + q(e.source) + ",\"addonName\":" + q(e.addonName) +
               ",\"sourceLabel\":" + q(e.sourceLabel) + ",\"viaHelper\":" + (e.viaHelper ? "true" : "false") +
               ",\"sbs\":" + (e.sbs ? "true" : "false") +
               ",\"softwareOnly\":" + (e.softwareOnly ? "true" : "false") + ",\"file\":" + q(e.file) +
               ",\"audioFile\":" + q(e.audioFile) + ",\"state\":" + q(e.state) + ",\"error\":" + q(e.error) +
               ",\"helperKey\":" + q(e.helperKey) + ",\"duration\":" + std::to_string(e.duration) +
               ",\"converted\":" + std::to_string(e.converted) + ",\"size\":" + std::to_string(e.size) +
               ",\"got\":" + std::to_string(e.got) + ",\"added\":" + std::to_string(e.added) + "}";
    }
    return out + "\n]\n";
}

static void load() {
    Json j;
    if (!Json::parse(storage::readFile(kIndex), j) || !j.isArray()) return;
    for (size_t i = 0; i < j.size(); ++i) {
        const Json& o = j[i];
        Entry e;
        e.key = o["key"].str();
        if (e.key.empty()) continue;
        e.metaId = o["metaId"].str(), e.type = o["type"].str(), e.name = o["name"].str(), e.poster = o["poster"].str();
        e.videoId = o["videoId"].str(), e.label = o["label"].str();
        e.source = o["source"].str(), e.addonName = o["addonName"].str(), e.sourceLabel = o["sourceLabel"].str();
        e.viaHelper = o["viaHelper"].boolean(false), e.softwareOnly = o["softwareOnly"].boolean(false);
        e.sbs = o["sbs"].boolean(false);
        e.file = o["file"].str(), e.audioFile = o["audioFile"].str();
        e.state = o["state"].str("queued"), e.error = o["error"].str(), e.helperKey = o["helperKey"].str();
        e.duration = o["duration"].num(), e.converted = o["converted"].num();
        e.size = (long long)o["size"].num(), e.got = (long long)o["got"].num(), e.added = (long long)o["added"].num();
        if (e.state == "done" && fileSize(e.file) <= 0) e.state = "failed", e.error = "the file isn't on the SD card any more";
        s_entries.push_back(e);
    }
}

static void saveLocked() {
    mkdir(kDir, 0777);
    storage::writeFile(kIndex, toJson(s_entries));
}

static Entry* findLocked(const std::string& key) {
    for (Entry& e : s_entries)
        if (e.key == key) return &e;
    return nullptr;
}

// Changes an entry (if it's still there); save: write the list to the SD card too.
template <class F>
static bool update(const std::string& key, F f, bool save = true) {
    LightLock_Lock(&s_lock);
    Entry* e = findLocked(key);
    if (e) {
        f(*e);
        s_version = s_version + 1;
        if (save) saveLocked();
    }
    LightLock_Unlock(&s_lock);
    return e != nullptr;
}

// ---- downloading ----

enum Result { Done, Stopped, Failed };

static bool stopNow() { return s_interrupt || s_quit; }

// Downloads url into path (continuing a partial file when the server allows). base: bytes of this entry already
// downloaded in earlier files (progress counts both of YouTube's files).
static Result fetchTo(const std::string& key, const std::string& url, const std::string& path, long long base,
                      bool hls, std::string& err) {
    NetStream ns;
    if (hls) ns.setMaxHeight(480);  // as it would play: software decoding, 480p at most
    if (!ns.open(url, err, &s_interrupt)) return stopNow() ? Stopped : Failed;
    if (hls && ns.isHls() && ns.hlsDuration() <= 0) {
        err = "a live stream can't be downloaded";
        return Failed;
    }
    LightLock_Lock(&s_lock);
    s_net = &ns;
    LightLock_Unlock(&s_lock);
    if (ns.isHls()) update(key, [](Entry& e) { e.softwareOnly = true; });  // (HLS plays in software decoding)
    struct Clear {
        ~Clear() {
            LightLock_Lock(&s_lock);
            s_net = nullptr;
            LightLock_Unlock(&s_lock);
        }
    } clear;
    if (stopNow()) return Stopped;

    const long long size = ns.size();
    long long have = fileSize(path);
    if (have < 0 || size <= 0 || have > size) have = 0;  // (no size: can't continue a partial one)
    if (size > 0 && have == size) return Done;
    if (size > 0) {
        long long room = freeBytes();
        if (room >= 0 && size - have > room - 16 * 1024 * 1024) {
            err = "not enough space on the SD card (needs " + std::to_string((size - have) >> 20) + " MB, " +
                  std::to_string(std::max(0LL, room >> 20)) + " MB free)";
            return Failed;
        }
    }
    if (have > 0 && ns.seek(have) != have) have = 0;
    FILE* f = fopen(path.c_str(), have > 0 ? "ab" : "wb");
    if (!f) {
        err = "couldn't write to the SD card";
        return Failed;
    }
    setvbuf(f, nullptr, _IOFBF, 128 * 1024);
    update(key, [&](Entry& e) {
        e.size = size > 0 ? base + size : 0;
        e.got = base + have;
    });
    static uint8_t buf[64 * 1024];
    long long got = have;
    u64 lastShown = osGetTime(), lastSaved = osGetTime();
    Result res = Done;
    for (;;) {
        int n = ns.read(buf, sizeof buf);
        if (stopNow()) {
            res = Stopped;
            break;
        }
        if (n < 0) {
            err = ns.error().empty() ? "the download broke off" : ns.error();
            res = Failed;
            break;
        }
        if (n == 0) break;
        if (fwrite(buf, 1, n, f) != (size_t)n) {
            err = "couldn't write to the SD card (full?)";
            res = Failed;
            break;
        }
        got += n;
        u64 now = osGetTime();
        if (now - lastShown > 500) {
            bool save = now - lastSaved > 5000;
            if (save) lastSaved = now;
            lastShown = now;
            update(key, [&](Entry& e) { e.got = base + got; }, save);
        }
    }
    fclose(f);
    if (res == Done && size > 0 && got < size) {
        err = "the download ended early (" + std::to_string(got >> 20) + " of " + std::to_string(size >> 20) + " MB)";
        res = Failed;
    }
    if (res == Done) update(key, [&](Entry& e) { e.got = base + got, e.size = base + got; });
    return res;
}

static void fail(const std::string& key, const std::string& err) {
    applog::log("offline: %s failed: %s", key.c_str(), err.c_str());
    update(key, [&](Entry& e) { e.state = "failed", e.error = err; });
}

// Waits a little (in steps, so pausing, removing and quitting are noticed). false: stop.
static bool nap(int ms) {
    for (int t = 0; t < ms; t += 100) {
        if (stopNow()) return false;
        svcSleepThread(100000000LL);
    }
    return !stopNow();
}

static Result runHelper(Entry e) {
    if (!pchelper::available() || !pchelper::canOffline() || (e.sbs && (!pchelper::canOffline3d() || !pchelper::sbsReady()))) {
        update(e.key, [&e](Entry& x) {
            x.error = !pchelper::available()  ? "Waiting for the PC helper"
                    : !pchelper::canOffline() ? "Update the PC helper (this one can't download for offline)"
                    : !pchelper::canOffline3d() ? "Update the PC helper (this one can't download in 3D)"
                                                : "Waiting for 2D to 3D on the PC (Settings > 2D to 3D videos)";
            (void)e;
        }, false);
        nap(5000);
        return Stopped;
    }
    std::string err;
    pchelper::OfflineStatus st;
    if (!e.helperKey.empty() && (!pchelper::offlineStatus(e.helperKey, st, err) || st.state == "gone")) e.helperKey.clear();
    if (e.helperKey.empty()) {
        update(e.key, [](Entry& x) { x.state = "preparing", x.error.clear(), x.converted = 0; });
        std::string id;
        if (!pchelper::prepare(e.source, id, err)) {
            fail(e.key, err);
            return Failed;
        }
        u64 began = osGetTime();
        for (;;) {
            pchelper::Status s;
            if (!pchelper::status(id, s, err)) {
                fail(e.key, err);
                return Failed;
            }
            update(e.key, [&](Entry& x) { x.error = s.text; }, false);
            if (s.state == "ready") {
                update(e.key, [&](Entry& x) { x.duration = s.duration; });
                break;
            }
            if (s.state == "error") {
                fail(e.key, "PC helper: " + s.error);
                return Failed;
            }
            if (osGetTime() - began > 6 * 60 * 1000) {
                fail(e.key, "the PC helper took too long to get the video ready");
                return Failed;
            }
            if (!nap(1000)) return Stopped;
        }
        std::string key;
        if (!pchelper::offlineStart(id, -1, key, err, e.sbs)) {
            fail(e.key, err);
            return Failed;
        }
        e.helperKey = key;
        update(e.key, [&](Entry& x) { x.helperKey = key, x.state = "converting", x.error.clear(); });
        applog::log("offline: %s converting on the PC (%s)", e.key.c_str(), key.c_str());
    }
    update(e.key, [](Entry& x) { x.state = "converting", x.error.clear(); });
    for (;;) {
        if (!pchelper::offlineStatus(e.helperKey, st, err)) {
            update(e.key, [&](Entry& x) { x.error = "Waiting for the PC helper"; }, false);
            if (!nap(5000)) return Stopped;
            continue;
        }
        if (st.state == "gone") {  // the helper restarted: again from the start
            update(e.key, [](Entry& x) { x.helperKey.clear(); });
            return Stopped;
        }
        if (st.state == "error") {
            fail(e.key, "PC helper: " + st.error);
            return Failed;
        }
        update(e.key, [&](Entry& x) {
            x.converted = st.done;
            if (st.duration > 0) x.duration = st.duration;
        }, false);
        if (st.state == "ready") break;
        if (!nap(2000)) return Stopped;
    }
    update(e.key, [](Entry& x) { x.state = "downloading", x.error.clear(); });
    Result r = fetchTo(e.key, pchelper::offlineFileUrl(e.helperKey), e.file, 0, false, err);
    if (r == Failed) fail(e.key, err);
    if (r == Done) {
        pchelper::offlineDelete(e.helperKey);
        update(e.key, [](Entry& x) { x.helperKey.clear(); });
    }
    return r;
}

static Result runDirect(Entry e) {
    std::string err;
    update(e.key, [](Entry& x) { x.state = "downloading", x.error.clear(); });
    if (youtube::isSource(e.source)) {  // picture and sound files (fresh links each time: they expire)
        std::string video, audio;
        if (!youtube::resolve(e.source, video, audio, err)) {
            fail(e.key, err);
            return Failed;
        }
        Result r = fetchTo(e.key, video, e.file, 0, false, err);
        if (r == Done && !audio.empty()) {
            long long first = std::max(0LL, fileSize(e.file));
            r = fetchTo(e.key, audio, e.audioFile, first, false, err);
        }
        if (r == Failed) fail(e.key, err);
        return r;
    }
    Result r = fetchTo(e.key, e.source, e.file, 0, true, err);
    if (r == Failed) fail(e.key, err);
    return r;
}

static void threadMain(void*) {
    while (!s_quit) {
        threads::parkWhileAway();  // (the HOME Menu has the console)
        // helper copies of removed downloads
        std::vector<std::string> deletes;
        LightLock_Lock(&s_lock);
        deletes.swap(s_pcDeletes);
        LightLock_Unlock(&s_lock);
        for (const std::string& k : deletes)
            if (pchelper::available()) pchelper::offlineDelete(k);

        if (s_paused) {
            svcSleepThread(300000000LL);
            continue;
        }
        Entry next;
        bool have = false;
        LightLock_Lock(&s_lock);
        for (const Entry& e : s_entries)  // the oldest waiting first
            if (e.state != "done" && e.state != "failed" && (!have || e.added < next.added)) next = e, have = true;
        if (have) s_currentKey = next.key;
        s_interrupt = false;
        LightLock_Unlock(&s_lock);
        if (!have) {
            svcSleepThread(500000000LL);
            continue;
        }
        Result r = next.viaHelper ? runHelper(next) : runDirect(next);
        if (r == Done) {
            applog::log("offline: %s downloaded (%s)", next.key.c_str(), next.name.c_str());
            update(next.key, [](Entry& x) { x.state = "done", x.error.clear(); });
        }
        LightLock_Lock(&s_lock);
        s_currentKey.clear();
        LightLock_Unlock(&s_lock);
    }
}

void start(bool network) {
    LightLock_Init(&s_lock);
    mkdir(kDir, 0777);
    load();
    s_quit = false;
    if (network) s_thread = threadCreate(threadMain, nullptr, 64 * 1024, 0x31, 0, false);
}

bool stop() {
    if (!s_thread) return true;
    LightLock_Lock(&s_lock);
    s_quit = true;
    s_interrupt = true;
    if (s_net) s_net->abort();
    LightLock_Unlock(&s_lock);
    if (threadJoin(s_thread, 5000000000ULL) != 0) {  // (a timeout isn't a failure to R_FAILED)
        applog::log("quitting: the downloads' thread never ended - left behind");
        return false;
    }
    threadFree(s_thread);
    s_thread = nullptr;
    return true;
}

std::vector<Entry> list() {
    LightLock_Lock(&s_lock);
    std::vector<Entry> v = s_entries;
    LightLock_Unlock(&s_lock);
    std::stable_sort(v.begin(), v.end(), [](const Entry& a, const Entry& b) { return a.added > b.added; });
    return v;
}

int version() { return s_version + (s_paused ? 1 << 30 : 0); }

bool add(Entry e, std::string& msg) {
    LightLock_Lock(&s_lock);
    for (const Entry& x : s_entries)
        if (x.source == e.source && x.videoId == e.videoId && x.sbs == e.sbs) {
            msg = x.state == "done" ? "Already downloaded: it's in Offline." : "Already in Offline (" + x.state + ").";
            LightLock_Unlock(&s_lock);
            return false;
        }
    char k[32];
    snprintf(k, sizeof k, "%llx%04x", (unsigned long long)osGetTime(), (unsigned)(rand() & 0xFFFF));
    e.key = k;
    e.added = (long long)time(nullptr);
    e.file = std::string(kDir) + "/" + e.key + ".video";
    if (!e.viaHelper && youtube::isSource(e.source)) e.audioFile = std::string(kDir) + "/" + e.key + ".audio";
    e.state = "queued";
    e.error.clear();
    s_entries.push_back(e);
    s_version = s_version + 1;
    saveLocked();
    LightLock_Unlock(&s_lock);
    applog::log("offline: queued %s (%s%s)", e.name.c_str(), e.sourceLabel.c_str(), e.viaHelper ? ", through the PC helper" : "");
    msg = "Downloading for offline: see the Offline tab.";
    return true;
}

bool remove(const std::string& key) {
    LightLock_Lock(&s_lock);
    Entry* e = findLocked(key);
    if (!e) {
        LightLock_Unlock(&s_lock);
        return false;
    }
    const Entry copy = *e;
    const bool busy = s_currentKey == key;
    if (busy) {
        s_interrupt = true;
        if (s_net) s_net->abort();
    }
    s_entries.erase(std::remove_if(s_entries.begin(), s_entries.end(), [&](const Entry& x) { return x.key == key; }),
                    s_entries.end());
    if (!copy.helperKey.empty()) s_pcDeletes.push_back(copy.helperKey);
    s_version = s_version + 1;
    saveLocked();
    LightLock_Unlock(&s_lock);
    // the download lets go of its file first (a file open for writing can't be deleted)
    for (int i = 0; i < 50 && busy; ++i) {
        LightLock_Lock(&s_lock);
        bool still = s_currentKey == key;
        LightLock_Unlock(&s_lock);
        if (!still) break;
        svcSleepThread(50000000LL);
    }
    if (!copy.file.empty()) ::remove(copy.file.c_str());
    if (!copy.audioFile.empty()) ::remove(copy.audioFile.c_str());
    applog::log("offline: removed %s (files deleted)", copy.name.c_str());
    return true;
}

void retry(const std::string& key) {
    update(key, [](Entry& e) {
        if (e.state == "failed") e.state = "queued", e.error.clear();
    });
}

void setPaused(bool paused) {
    if (paused == s_paused) return;
    LightLock_Lock(&s_lock);
    s_paused = paused;
    if (paused && !s_currentKey.empty()) {
        s_interrupt = true;
        if (s_net) s_net->abort();
    }
    LightLock_Unlock(&s_lock);
}

std::string audioFor(const std::string& file) {
    LightLock_Lock(&s_lock);
    std::string a;
    for (const Entry& e : s_entries)
        if (e.file == file) a = e.audioFile;
    LightLock_Unlock(&s_lock);
    return a;
}

bool softwareOnly(const std::string& file) {
    LightLock_Lock(&s_lock);
    bool sw = false;
    for (const Entry& e : s_entries)
        if (e.file == file) sw = e.softwareOnly;
    LightLock_Unlock(&s_lock);
    return sw;
}

bool sideBySide(const std::string& file) {
    LightLock_Lock(&s_lock);
    bool sbs = false;
    for (const Entry& e : s_entries)
        if (e.file == file) sbs = e.sbs;
    LightLock_Unlock(&s_lock);
    return sbs;
}

bool isOffline(const std::string& url) { return url.compare(0, 6, "sdmc:/") == 0; }

static std::string mb(long long b) { return std::to_string((b + (1 << 19)) >> 20) + " MB"; }

std::string statusText(const Entry& e) {
    std::string t;
    if (e.state == "done") return "Ready, " + mb(e.got > 0 ? e.got : e.size);
    if (e.state == "failed") return "Failed: " + e.error + " (A: try again)";
    if (e.state == "queued") t = "Waiting to download";
    else if (e.state == "preparing") t = "PC helper is getting it ready" + (e.error.empty() ? std::string() : ": " + e.error);
    else if (e.state == "converting")
        t = "Converting on the PC" + (e.duration > 0 ? ": " + std::to_string((int)std::min(100.0, e.converted * 100 / e.duration)) + "%" : std::string());
    else if (e.state == "downloading")
        t = e.size > 0 ? "Downloading " + std::to_string((int)(e.got * 100 / e.size)) + "% (" + mb(e.got) + " of " + mb(e.size) + ")"
                       : "Downloading (" + mb(e.got) + ")";
    if (!e.error.empty() && e.state != "preparing") t += " - " + e.error;
    if (s_paused) t += " (waits while a video streams)";
    return t;
}

}  // namespace offline
