#include "storage.h"
#include "brand.h"
#include "applog.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <dirent.h>
#include <sys/stat.h>

#include <3ds.h>

#include "json.h"

namespace storage {

const char* kDir = APP_DIR;
static const std::string kSettings = std::string(APP_DIR "/settings.json");
static const std::string kAuth = std::string(APP_DIR "/auth.txt");
static const std::string kHistory = std::string(APP_DIR "/history.json");
static const size_t kMaxHistory = 50;

namespace {
struct QLock { LightLock l; QLock() { LightLock_Init(&l); } };
QLock s_qLockHolder;
LightLock& s_qLock = s_qLockHolder.l;
struct QEvent { LightEvent e; QEvent() { LightEvent_Init(&e, RESET_ONESHOT); } };
QEvent s_qEventHolder;
LightEvent& s_qEvent = s_qEventHolder.e;
struct Pending {
    std::string path;
    std::shared_ptr<const std::string> content;  // (one copy: waiting, being written and read back)
    bool remove = false;
    bool cache = false;  // (can be downloaded again: not written while quitting)
};
std::vector<Pending> s_queue;  // (s_qLock) one per path, oldest first
volatile bool s_qQuit = false;
Thread s_qThread = nullptr;
std::string s_qWriting;  // (s_qLock) the path being written now
std::shared_ptr<const std::string> s_qWritingContent;
bool s_qWritingRemove = false;

bool writeNow(const std::string& path, const std::string& content);

bool takeOne(Pending& out) {
    LightLock_Lock(&s_qLock);
    bool has = !s_queue.empty();
    if (has) {
        out = std::move(s_queue.front());
        s_queue.erase(s_queue.begin());
        s_qWriting = out.path, s_qWritingContent = out.content, s_qWritingRemove = out.remove;
    }
    LightLock_Unlock(&s_qLock);
    return has;
}
void doneOne() {
    LightLock_Lock(&s_qLock);
    s_qWriting.clear(), s_qWritingContent.reset();
    LightLock_Unlock(&s_qLock);
}
void writeOne(const Pending& p) {
    const u64 t0 = osGetTime();
    if (p.remove) {
        remove((p.path + ".tmp").c_str());  // (first: readFile would take it for the file)
        remove(p.path.c_str());
    } else {
        writeNow(p.path, *p.content);
    }
    if (osGetTime() - t0 > 1000) applog::log("storage: %llu ms to write %s (slow card?)", osGetTime() - t0, p.path.c_str());
}
void queueMain(void*) {
    for (;;) {
        LightEvent_Wait(&s_qEvent);
        Pending p;
        while (takeOne(p)) {
            writeOne(p);
            doneOne();
            p.content.reset();
        }
        if (s_qQuit) return;
    }
}
void enqueue(Pending&& p) {
    LightLock_Lock(&s_qLock);
    for (auto it = s_queue.begin(); it != s_queue.end(); ++it)
        if (it->path == p.path) { s_queue.erase(it); break; }
    s_queue.push_back(std::move(p));
    if (!s_qThread && !s_qQuit) s_qThread = threadCreate(queueMain, nullptr, 16 * 1024, 0x3B, -2, false);
    const bool threaded = s_qThread != nullptr;
    LightLock_Unlock(&s_qLock);
    if (threaded) {
        LightEvent_Signal(&s_qEvent);
    } else {  // (no thread: written now)
        Pending q;
        while (takeOne(q)) writeOne(q), doneOne();
    }
}
}  // namespace

bool writeFile(const std::string& path, std::string content) {
    enqueue(Pending{path, std::make_shared<const std::string>(std::move(content)), false});
    return true;
}
void removeFile(const std::string& path) { enqueue(Pending{path, nullptr, true}); }

void flushFiles() {
    LightLock_Lock(&s_qLock);
    s_qQuit = true;
    s_queue.erase(std::remove_if(s_queue.begin(), s_queue.end(), [](const Pending& p) { return p.cache; }), s_queue.end());
    Thread t = s_qThread;
    LightLock_Unlock(&s_qLock);
    if (t) {
        LightEvent_Signal(&s_qEvent);
        threadJoin(t, U64_MAX);
        threadFree(t);
        s_qThread = nullptr;
    }
    Pending p;
    while (takeOne(p)) writeOne(p), doneOne();
    s_qQuit = false;  // (a write after this starts the thread again)
}

static std::string readCard(const std::string& path, bool orNew);
// What waits to be written there, or is being written now (empty: to be removed). False: nothing does.
static bool waiting(const std::string& path, std::string& out) {
    std::shared_ptr<const std::string> c;
    bool found = false;
    LightLock_Lock(&s_qLock);
    for (const Pending& p : s_queue)
        if (p.path == path) c = p.content, found = true;
    if (!found && s_qWriting == path) c = s_qWritingRemove ? nullptr : s_qWritingContent, found = true;
    LightLock_Unlock(&s_qLock);
    if (found) out = c ? *c : "";
    return found;
}
std::string readFile(const std::string& path) {
    std::string s;
    return waiting(path, s) ? s : readCard(path, true);
}

// orNew: its new copy (.tmp) when the file isn't there: writeNow's last step didn't happen. Not for the cache: a name
// that isn't there means searching the whole folder.
static std::string readCard(const std::string& path, bool orNew) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f && orNew) f = fopen((path + ".tmp").c_str(), "rb");
    if (!f) return "";
    std::string out;
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        if (size > 0) out.reserve((size_t)size);
        fseek(f, 0, SEEK_SET);
    }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

namespace {
bool writeNow(const std::string& path, const std::string& content) {
    mkdir("sdmc:/3ds", 0777);
    mkdir(kDir, 0777);
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(content.data(), 1, content.size(), f) == content.size();
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(tmp.c_str()); return false; }
    remove(path.c_str());
    return rename(tmp.c_str(), path.c_str()) == 0;
}
}  // namespace

Settings loadSettings() {
    Settings s;
    Json j;
    if (!Json::parse(readFile(kSettings), j)) return s;
    s.hardwareDecoding = j["hardwareDecoding"].boolean(s.hardwareDecoding);
    s.requireKnownAudio = j["requireKnownAudio"].boolean(s.requireKnownAudio);
    s.subtitleLang = j["subtitleLang"].str(s.subtitleLang);
    s.autoResume = j["autoResume"].boolean(s.autoResume);
    s.onlyPlayable = j["onlyPlayable"].boolean(s.onlyPlayable);
    s.pcHelper = j["pcHelper"].boolean(s.pcHelper);
    s.audioLang = j["audioLang"].str(s.audioLang);
    s.pictureMode = std::max(0, std::min(3, (int)j["pictureMode"].num(s.pictureMode)));
    s.flip = std::max(0, std::min(3, (int)j["flip"].num(s.flip)));
    s.rotate = std::max(0, std::min(3, (int)j["rotate"].num(s.rotate)));
    s.uiTurn = std::max(0, std::min(4, (int)j["uiTurn"].num(s.uiTurn)));
    s.circlePad = std::max(0, std::min(2, (int)j["circlePad"].num(s.circlePad)));
    s.cStick = std::max(0, std::min(2, (int)j["cStick"].num(s.cStick)));
    s.calCircle = j["calCircle"].str(s.calCircle);
    s.cursorSpeed = std::max(1, std::min(10, (int)j["cursorSpeed"].num(s.cursorSpeed)));
    s.ytHeight = std::max(0, std::min(1080, (int)j["ytHeight"].num(s.ytHeight)));
    s.partyColor = (unsigned)j["partyColor"].num(s.partyColor) & 0x1FFFFFFu;
    s.calCstick = j["calCstick"].str(s.calCstick);
    s.bottomInfo = j["bottomInfo"].boolean(s.bottomInfo);
    s.partyName = j["partyName"].str(s.partyName);
    s.partyRooms = j["partyRooms"].str(s.partyRooms);
    s.partyReactions = j["partyReactions"].boolean(s.partyReactions);
    s.partyWait = j["partyWait"].boolean(s.partyWait);
    s.partyShare = j["partyShare"].boolean(s.partyShare);
    s.partyOneFormat = j["partyOneFormat"].boolean(s.partyOneFormat);
    s.bgSound = j["bgSound"].boolean(s.bgSound);
    s.skipIntro = std::max(0, std::min(2, (int)j["skipIntro"].num(s.skipIntro)));
    s.nextEpisode = std::max(0, std::min(2, (int)j["nextEpisode"].num(s.nextEpisode)));
    s.nextWait = std::max(5, std::min(30, (int)j["nextWait"].num(s.nextWait)));
    s.ytAutoplay = j["ytAutoplay"].boolean(s.ytAutoplay);
    s.theme = j["theme"].str(s.theme);
    s.gestures = j["gestures"].boolean(s.gestures);
    s.subSize = std::max(0, std::min(2, (int)j["subSize"].num(s.subSize)));
    s.showInfo = j["showInfo"].boolean(s.showInfo);
    s.uiSounds = j["uiSounds"].boolean(s.uiSounds);
    s.volume = std::max(0.0f, std::min(4.0f, (float)j["volume"].num(s.volume)));
    s.brightness = std::max(0, std::min(10, (int)j["brightness"].num(s.brightness)));
    s.subBackground = j["subBackground"].boolean(s.subBackground);
    if (j["ambientLevel"].num(-1) >= 0) s.ambient = std::max(0, std::min(3, (int)j["ambientLevel"].num()));
    else s.ambient = j["ambient"].boolean(false) ? 3 : 0;  // older settings: on = the strength it had (strong)
    s.autoTrailers = j["autoTrailers"].boolean(s.autoTrailers);
    s.faceTilt = j["faceTilt"].boolean(s.faceTilt);
    s.wide800 = j["wide800"].boolean(s.wide800);
    s.addonSync = j["addonSync"].boolean(s.addonSync);
    s.showAdult = j["showAdult"].boolean(s.showAdult);
    s.loadViaHelper = j["loadViaHelper"].boolean(s.loadViaHelper);
    s.oldVideo = std::max(0, std::min(1, (int)j["oldVideoFormat"].num(0)));
    s.videoKbps = std::max(0, std::min(4000, (int)j["videoKbps"].num(0)));
    s.to3d = j["to3d"].boolean(s.to3d);
    s.to3dVertical = j["to3dVertical"].boolean(s.to3dVertical);
    s.posterSize = std::max(0, std::min(2, (int)j["posterSize"].num(s.posterSize)));
    s.fontSize = std::max(0, std::min(2, (int)j["fontSize"].num(s.fontSize)));
    s.srcSort = std::max(0, std::min(6, (int)j["srcSort"].num(s.srcSort)));
    s.srcMinRes = std::max(0, std::min(4320, (int)j["srcMinRes"].num(s.srcMinRes)));
    s.srcMaxRes = std::max(0, std::min(4320, (int)j["srcMaxRes"].num(s.srcMaxRes)));
    s.srcFormats = (int)j["srcFormats"].num(s.srcFormats) & 0x7F;
    s.srcHideOff = j["srcHideOff"].boolean(s.srcHideOff);
    s.srcNoHelper = j["srcNoHelper"].boolean(s.srcNoHelper);
    s.srcNoTorrents = j["srcNoTorrents"].boolean(s.srcNoTorrents);
    return s;
}

namespace {
struct SaveLock { LightLock l; SaveLock() { LightLock_Init(&l); } };
SaveLock s_saveLockHolder;
LightLock& s_saveLock = s_saveLockHolder.l;
struct SaveEvent { LightEvent e; SaveEvent() { LightEvent_Init(&e, RESET_ONESHOT); } };
SaveEvent s_saveEventHolder;
LightEvent& s_saveEvent = s_saveEventHolder.e;
std::string s_savePending;
volatile bool s_saveHas = false, s_saveQuit = false;
Thread s_saveThread = nullptr;

void saveMain(void*) {
    for (;;) {
        LightEvent_Wait(&s_saveEvent);
        for (;;) {
            LightLock_Lock(&s_saveLock);
            std::string out;
            bool has = s_saveHas;
            if (has) out.swap(s_savePending), s_saveHas = false;
            bool quit = s_saveQuit;
            LightLock_Unlock(&s_saveLock);
            if (has) {
                u64 t0 = osGetTime();
                writeNow(kSettings, out);
                if (osGetTime() - t0 > 1000) applog::log("settings: %llu ms to save (slow card?)", osGetTime() - t0);
            }
            if (quit) return;
            if (!has) break;
        }
    }
}
}  // namespace

void saveSettings(const Settings& s) {
    std::string out = "{\"hardwareDecoding\":" + std::string(s.hardwareDecoding ? "true" : "false") +
                      ",\"requireKnownAudio\":" + (s.requireKnownAudio ? "true" : "false") +
                      ",\"subtitleLang\":" + Json::quote(s.subtitleLang) +
                      ",\"autoResume\":" + (s.autoResume ? "true" : "false") +
                      ",\"onlyPlayable\":" + (s.onlyPlayable ? "true" : "false") +
                      ",\"pcHelper\":" + (s.pcHelper ? "true" : "false") +
                      ",\"audioLang\":" + Json::quote(s.audioLang) +
                      ",\"pictureMode\":" + std::to_string(s.pictureMode) +
                      ",\"flip\":" + std::to_string(s.flip) +
                      ",\"rotate\":" + std::to_string(s.rotate) +
                      ",\"uiTurn\":" + std::to_string(s.uiTurn) +
                      ",\"circlePad\":" + std::to_string(s.circlePad) + ",\"cStick\":" + std::to_string(s.cStick) + ",\"cursorSpeed\":" + std::to_string(s.cursorSpeed) + ",\"ytHeight\":" + std::to_string(s.ytHeight) + ",\"partyColor\":" + std::to_string(s.partyColor) +
                      ",\"calCircle\":" + Json::quote(s.calCircle) + ",\"calCstick\":" + Json::quote(s.calCstick) +
                      ",\"bottomInfo\":" + (s.bottomInfo ? "true" : "false") +
                      ",\"partyName\":" + Json::quote(s.partyName) + ",\"partyRooms\":" + Json::quote(s.partyRooms) +
                      ",\"partyReactions\":" + (s.partyReactions ? "true" : "false") + ",\"partyWait\":" + (s.partyWait ? "true" : "false") + ",\"partyShare\":" + (s.partyShare ? "true" : "false") + ",\"partyOneFormat\":" + (s.partyOneFormat ? "true" : "false") + ",\"bgSound\":" + (s.bgSound ? "true" : "false") + ",\"skipIntro\":" + std::to_string(s.skipIntro) +
                      ",\"nextEpisode\":" + std::to_string(s.nextEpisode) + ",\"nextWait\":" + std::to_string(s.nextWait) + ",\"ytAutoplay\":" + (s.ytAutoplay ? "true" : "false") +
                      ",\"theme\":" + Json::quote(s.theme) +
                      ",\"gestures\":" + (s.gestures ? "true" : "false") +
                      ",\"subSize\":" + std::to_string(s.subSize) +
                      ",\"showInfo\":" + (s.showInfo ? "true" : "false") +
                      ",\"volume\":" + std::to_string(s.volume) +
                      ",\"brightness\":" + std::to_string(s.brightness) +
                      ",\"subBackground\":" + (s.subBackground ? "true" : "false") +
                      ",\"ambientLevel\":" + std::to_string(s.ambient) +
                      ",\"autoTrailers\":" + (s.autoTrailers ? "true" : "false") +
                      ",\"fontSize\":" + std::to_string(s.fontSize) +
                      ",\"posterSize\":" + std::to_string(s.posterSize) +
                      ",\"faceTilt\":" + (s.faceTilt ? "true" : "false") +
                      ",\"wide800\":" + (s.wide800 ? "true" : "false") +
                      ",\"addonSync\":" + (s.addonSync ? "true" : "false") +
                      ",\"showAdult\":" + (s.showAdult ? "true" : "false") +
                      ",\"loadViaHelper\":" + (s.loadViaHelper ? "true" : "false") +
                      ",\"oldVideoFormat\":" + std::to_string(s.oldVideo) + ",\"videoKbps\":" + std::to_string(s.videoKbps) +
                      ",\"to3d\":" + (s.to3d ? "true" : "false") +
                      ",\"to3dVertical\":" + (s.to3dVertical ? "true" : "false") +
                      ",\"srcSort\":" + std::to_string(s.srcSort) + ",\"srcMinRes\":" + std::to_string(s.srcMinRes) +
                      ",\"srcMaxRes\":" + std::to_string(s.srcMaxRes) + ",\"srcFormats\":" + std::to_string(s.srcFormats) +
                      ",\"srcHideOff\":" + (s.srcHideOff ? "true" : "false") +
                      ",\"srcNoHelper\":" + (s.srcNoHelper ? "true" : "false") +
                      ",\"srcNoTorrents\":" + (s.srcNoTorrents ? "true" : "false") +
                      ",\"uiSounds\":" + (s.uiSounds ? "true" : "false") + "}\n";
    // Written by a thread of its own: a slow SD card took ~6 s for the file's steps, and the app stood still on
    // every brightness press. The newest settings win; settingsFlush() at quitting writes what waits.
    LightLock_Lock(&s_saveLock);
    s_savePending = out;
    s_saveHas = true;
    if (!s_saveThread && !s_saveQuit)
        s_saveThread = threadCreate(saveMain, nullptr, 16 * 1024, 0x3B, -2, false);
    bool started = s_saveThread != nullptr;
    LightLock_Unlock(&s_saveLock);
    if (started) LightEvent_Signal(&s_saveEvent);
    else settingsFlush();  // (no thread: as before)
}

void settingsFlush() {
    LightLock_Lock(&s_saveLock);
    s_saveQuit = true;
    Thread t = s_saveThread;
    LightLock_Unlock(&s_saveLock);
    if (t) {
        LightEvent_Signal(&s_saveEvent);
        threadJoin(t, U64_MAX);
        threadFree(t);
        s_saveThread = nullptr;
    }
    LightLock_Lock(&s_saveLock);
    std::string out;
    bool has = s_saveHas;
    if (has) out.swap(s_savePending), s_saveHas = false;
    LightLock_Unlock(&s_saveLock);
    if (has) writeNow(kSettings, out);
    s_saveQuit = false;  // (a save after this one starts the thread again)
}

std::string loadAuthKey() {
    std::string k = readFile(kAuth);
    while (!k.empty() && (k.back() == '\n' || k.back() == '\r' || k.back() == ' ')) k.pop_back();
    return k;
}

void saveAuthKey(const std::string& key) { writeFile(kAuth, key + "\n"); }

void clearAuthKey() { removeFile(kAuth); }

// The history, as last read or written (each saved progress read it from the card again: seconds on a slow card).
static std::vector<HistoryEntry> s_hist;
static bool s_histKnown = false;
static LightLock s_histLock;
static bool s_histLockInit = false;
static void histLock() {
    if (!s_histLockInit) LightLock_Init(&s_histLock), s_histLockInit = true;  // (first use: the main thread)
    LightLock_Lock(&s_histLock);
}
static std::vector<HistoryEntry> readHistory();
std::vector<HistoryEntry> loadHistory() {
    histLock();
    if (!s_histKnown) s_hist = readHistory(), s_histKnown = true;
    std::vector<HistoryEntry> out = s_hist;
    LightLock_Unlock(&s_histLock);
    return out;
}
static std::vector<HistoryEntry> readHistory() {
    std::vector<HistoryEntry> out;
    Json j;
    if (!Json::parse(readFile(kHistory), j)) return out;
    for (size_t i = 0; i < j.size(); ++i) {
        const Json& e = j[i];
        HistoryEntry h;
        h.metaId = e["metaId"].str();
        h.type = e["type"].str();
        h.name = e["name"].str();
        h.videoId = e["videoId"].str();
        h.label = e["label"].str();
        h.position = e["position"].num();
        h.duration = e["duration"].num();
        h.updated = (long long)e["updated"].num();
        if (!h.videoId.empty()) out.push_back(h);
    }
    std::stable_sort(out.begin(), out.end(), [](const HistoryEntry& a, const HistoryEntry& b) { return a.updated > b.updated; });
    return out;
}

static void saveHistory(const std::vector<HistoryEntry>& list) {
    histLock();
    s_hist = list, s_histKnown = true;
    LightLock_Unlock(&s_histLock);
    std::string out = "[";
    for (size_t i = 0; i < list.size(); ++i) {
        const HistoryEntry& h = list[i];
        char nums[96];
        snprintf(nums, sizeof nums, ",\"position\":%.1f,\"duration\":%.1f,\"updated\":%lld}", h.position, h.duration, h.updated);
        out += std::string(i ? ",\n" : "\n") + "{\"metaId\":" + Json::quote(h.metaId) + ",\"type\":" + Json::quote(h.type) +
               ",\"name\":" + Json::quote(h.name) + ",\"videoId\":" + Json::quote(h.videoId) +
               ",\"label\":" + Json::quote(h.label) + nums;
    }
    out += "\n]\n";
    writeFile(kHistory, out);
}

void saveProgress(const HistoryEntry& e) {
    std::vector<HistoryEntry> list = loadHistory();
    list.erase(std::remove_if(list.begin(), list.end(), [&](const HistoryEntry& h) { return h.videoId == e.videoId; }),
               list.end());
    HistoryEntry n = e;
    n.updated = (long long)time(nullptr);
    list.insert(list.begin(), n);
    if (list.size() > kMaxHistory) list.resize(kMaxHistory);
    saveHistory(list);
}

void removeHistory(const std::string& metaId) {
    std::vector<HistoryEntry> list = loadHistory();
    list.erase(std::remove_if(list.begin(), list.end(), [&](const HistoryEntry& h) { return h.metaId == metaId; }),
               list.end());
    saveHistory(list);
}

void clearHistory() { saveHistory({}); }

long long now() { return (long long)time(nullptr); }

static const char* kCacheDir = APP_DIR "/cache";
static LightLock s_cacheLock;
static bool s_cacheLockInit = false;

static void cacheLock() {
    // First use happens on the main thread before any worker starts.
    if (!s_cacheLockInit) {
        LightLock_Init(&s_cacheLock);
        s_cacheLockInit = true;
    }
    LightLock_Lock(&s_cacheLock);
}

static std::string cachePath(const std::string& key) {
    uint64_t h = 1469598103934665603ULL;  // FNV-1a
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char name[40];
    snprintf(name, sizeof name, "/%016llx.json", (unsigned long long)h);
    return std::string(kCacheDir) + name;
}

bool cacheGet(const std::string& key, long long maxAgeSeconds, std::string& body) {
    std::string path = cachePath(key);
    std::string data;
    if (!waiting(path, data)) {
        cacheLock();
        data = readCard(path, false);
        LightLock_Unlock(&s_cacheLock);
    }
    // Format: "<unix time>\n<key>\n<body>"
    size_t nl1 = data.find('\n');
    if (nl1 == std::string::npos) return false;
    size_t nl2 = data.find('\n', nl1 + 1);
    if (nl2 == std::string::npos) return false;
    long long when = atoll(data.substr(0, nl1).c_str());
    if (data.compare(nl1 + 1, nl2 - nl1 - 1, key) != 0) return false;  // hash collision
    if (now() - when > maxAgeSeconds) return false;
    data.erase(0, nl2 + 1);
    body = std::move(data);
    return true;
}

void cachePut(const std::string& key, const std::string& body) {
    std::string content = std::to_string(now()) + "\n" + key + "\n" + body;
    cacheLock();
    mkdir("sdmc:/3ds", 0777);
    mkdir(kDir, 0777);
    mkdir(kCacheDir, 0777);
    writeNow(cachePath(key), content);  // (callers are worker threads; not queued: posters would pile up in memory)
    LightLock_Unlock(&s_cacheLock);
}

void cachePutLater(const std::string& key, const std::string& body) {
    static const size_t kMostWaiting = 1536 * 1024;
    size_t waits = body.size();
    LightLock_Lock(&s_qLock);
    for (const Pending& p : s_queue)
        if (p.cache && p.content) waits += p.content->size();
    LightLock_Unlock(&s_qLock);
    if (waits > kMostWaiting) return cachePut(key, body);
    static volatile bool made = false;
    if (!made) mkdir("sdmc:/3ds", 0777), mkdir(kDir, 0777), mkdir(kCacheDir, 0777), made = true;
    std::string content = std::to_string(now()) + "\n" + key + "\n";
    content.reserve(content.size() + body.size());
    content += body;
    enqueue(Pending{cachePath(key), std::make_shared<const std::string>(std::move(content)), false, true});
}

// Removing old cache entries means opening every one (their age is inside): at start-up, on the main thread, that
// took 91 s for 768 files on a slow SD card (opening a file by name searches the whole folder, so it grows with the
// square of the count). So: in the background, at most once a day, and the cache lock only held to remove a file.
static Thread s_pruneThread = nullptr;
static volatile bool s_pruneQuit = false;
static long long s_pruneMaxAge = 0;

static void pruneMain(void*) {
    const std::string stamp = std::string(kDir) + "/cache_cleaned.txt";
    long long last = atoll(readFile(stamp).c_str());
    if (last > 0 && now() >= last && now() - last < 24 * 3600) return;
    writeFile(stamp, std::to_string(now()) + "\n");
    u64 t0 = osGetTime();
    DIR* d = opendir(kCacheDir);
    if (!d) return;
    std::vector<std::string> old;
    int seen = 0;
    while (!s_pruneQuit) {
        struct dirent* e = readdir(d);
        if (!e) break;
        std::string path = std::string(kCacheDir) + "/" + e->d_name;
        if (path.size() < 5 || path.compare(path.size() - 5, 5, ".json") != 0) continue;
        ++seen;
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) continue;
        char buf[24] = {0};
        fgets(buf, sizeof buf, f);
        fclose(f);
        if (now() - atoll(buf) > s_pruneMaxAge) old.push_back(path);
    }
    closedir(d);
    int removed = 0;
    for (const std::string& p : old) {  // (after the listing: removing while reading the folder could skip entries)
        if (s_pruneQuit) break;
        cacheLock();
        if (remove(p.c_str()) == 0) ++removed;
        LightLock_Unlock(&s_cacheLock);
    }
    applog::log("cache: %d files looked at, %d old ones removed, in %llu ms (in the background)", seen, removed,
                osGetTime() - t0);
}

void cachePruneStart(long long maxAgeSeconds) {
    cacheLock();  // (sets the lock up here, on the main thread, before any worker uses it)
    LightLock_Unlock(&s_cacheLock);
    if (s_pruneThread) return;
    s_pruneMaxAge = maxAgeSeconds;
    s_pruneQuit = false;
    s_pruneThread = threadCreate(pruneMain, nullptr, 32 * 1024, 0x3C, -2, false);
}

void cachePruneStop() {
    s_pruneQuit = true;
    if (!s_pruneThread) return;
    threadJoin(s_pruneThread, U64_MAX);
    threadFree(s_pruneThread);
    s_pruneThread = nullptr;
}

double resumePosition(const std::string& videoId) {
    for (const HistoryEntry& h : loadHistory()) {
        if (h.videoId != videoId) continue;
        // Finished (or nearly): start over.
        if (h.duration > 0 && h.position > h.duration - 60) return 0;
        return h.position > 15 ? h.position : 0;
    }
    return 0;
}

}  // namespace storage
