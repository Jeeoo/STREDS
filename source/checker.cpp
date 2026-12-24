#include "checker.h"
#include "brand.h"
#include "threads.h"

#include <algorithm>

#include "json.h"
#include "memwatch.h"
#include "storage.h"
#include "torrent.h"

using namespace stremio;

static const u64 kHour = 3600ULL * 1000;
static const u64 kStreamsFreshMs = 6 * kHour;     // reuse a source list for 6 hours
static const u64 kPartFreshMs = 3 * 60 * 1000;    // ... one an addon that usually answers is missing from
static const u64 kPlayableTtl = 72 * kHour;       // "has sources" answers: 3 days
static const u64 kNotPlayableTtl = 24 * kHour;    // "no sources" answers: 1 day
static const u64 kUnsureTtl = 1 * kHour;          // ... with an addon that didn't answer: asked again sooner
static const u64 kRetryMs = 20 * 1000;            // nobody answered: tried again after this (twice, 40 s), then "no sources"
static const int kTries = 3;
static const u64 kSaveEveryMs = 20 * 1000;
static const size_t kMaxSaved = 3000;
// Source lists written with the answers: the newest titles' only, the best few each (torrent links are long). Every
// title of the last 6 hours had its 20 (a file of MBs, written again every 20 s to a card that takes seconds).
static const size_t kSavedLists = 24, kSavedSources = 20;
static const size_t kStreamsKeptNew = 4u << 20, kStreamsKeptOld = 1u << 20;  // source lists in memory, New / Old 3DS
static const char* kCacheFile = APP_DIR "/sources.json";

static std::string signatureOf(const std::vector<Addon>& addons, bool requireKnownAudio, bool helperMode) {
    std::vector<std::string> urls;
    for (const Addon& a : addons) {
        const Json& res = a.manifest["resources"];
        for (size_t i = 0; i < res.size(); ++i)
            if (res[i].str() == "stream" || res[i]["name"].str() == "stream") { urls.push_back(a.baseUrl); break; }
    }
    std::sort(urls.begin(), urls.end());
    // "filter2": bump when the stream rules change, so old answers are dropped.
    std::string sig = std::string("filter5|") + (requireKnownAudio ? "strict" : "loose") + (helperMode ? "|pc" : "");
    for (const std::string& u : urls) sig += "|" + u;
    return sig;
}

static unsigned bytesOf(const StreamResult& r) {
    size_t n = sizeof r + r.accepted.capacity() * sizeof(Stream);
    for (const Stream& s : r.accepted)
        n += s.addonName.capacity() + s.label.capacity() + s.url.capacity() + s.format.capacity() + s.checked.capacity() + 5 * 16;
    for (const std::string& e : r.errors) n += sizeof e + e.capacity() + 16;
    return (unsigned)n;
}

void SourceChecker::setStreams(Entry& e, std::shared_ptr<const StreamResult> r) {
    if (e.streams) streamBytes_ -= e.streamBytes, --streamLists_;
    e.streams = std::move(r);
    e.streamBytes = e.streams ? bytesOf(*e.streams) : 0;
    if (e.streams) streamBytes_ += e.streamBytes, ++streamLists_;
}

std::map<std::string, SourceChecker::Entry>::iterator SourceChecker::drop(std::map<std::string, Entry>::iterator it) {
    if (it == results_.end()) return it;
    setStreams(it->second, nullptr);
    ++workGen_;
    return results_.erase(it);
}

void SourceChecker::letGo(const std::string& keep) {
    while (streamBytes_ > streamBudget_) {
        auto oldest = results_.end();
        for (auto it = results_.begin(); it != results_.end(); ++it)
            if (it->second.streams && it->first != keep && (oldest == results_.end() || it->second.when < oldest->second.when)) oldest = it;
        if (oldest == results_.end()) return;
        setStreams(oldest->second, nullptr);
    }
}

void SourceChecker::kept(int& titles, int& lists, unsigned& kb) {
    LightLock_Lock(&lock_);
    titles = (int)results_.size();
    lists = streamLists_;
    kb = (unsigned)(streamBytes_ / 1024);
    LightLock_Unlock(&lock_);
}

bool SourceChecker::expired(const Entry& e, u64 now) const {
    if (e.state == Playable) return now - e.when > kPlayableTtl;
    if (e.state == NotPlayable) return now - e.when > (e.unsure ? kUnsureTtl : kNotPlayableTtl);
    if (e.state == Unknown) return now - e.when > kRetryMs * (u64)e.tries;
    return false;
}

void SourceChecker::load() {
    Json j;
    if (!Json::parse(storage::readFile(kCacheFile), j)) return;  // (the file's text is gone before anything is made of it)
    signature_ = j["signature"].str();
    u64 now = osGetTime();
    const Json& list = j["entries"];
    for (size_t i = 0; i < list.size(); ++i) {
        const Json& e = list[i];
        Entry en;
        int st = (int)e["s"].num();
        en.state = st == 1 ? Playable : st == 2 ? NotPlayable : Unknown;
        en.when = (u64)e["w"].num();
        if (en.state == Unknown || expired(en, now)) continue;
        std::shared_ptr<StreamResult> kept;
        if (e["streams"].isArray() && now - en.when < kStreamsFreshMs && (size_t)streamLists_ < kSavedLists) {
            kept = std::make_shared<StreamResult>();
            const Json& ss = e["streams"];
            kept->accepted.reserve(ss.size());
            for (size_t k = 0; k < ss.size(); ++k) {
                Stream st2;
                st2.addonName = ss[k]["a"].str();
                st2.label = ss[k]["l"].str();
                st2.url = ss[k]["u"].str();
                st2.format = ss[k]["f"].str();
                st2.resolution = (int)ss[k]["r"].num();
                st2.torrent = torrent::isMagnet(st2.url);
                st2.needsHelper = ss[k]["h"].num() == 1;
                st2.check = ss[k]["c"].num() == 1;
                kept->accepted.push_back(std::move(st2));
            }
            const Json& rj = e["rejected"];
            for (size_t k = 0; k < rj.size() && k < (size_t)StreamVerdict::VerdictCount; ++k) {
                kept->rejected[k] = (int)rj[k].num();
                kept->totalRejected += kept->rejected[k];
            }
        }
        Entry& at = results_[e["k"].str()];
        setStreams(at, nullptr);  // (a key twice in the file)
        at = std::move(en);
        if (kept) setStreams(at, std::move(kept));
    }
}

void SourceChecker::saveIfDue(bool force) {
    LightLock_Lock(&lock_);
    u64 now = osGetTime();
    if (!dirty_ || saving_ || (!force && now - lastSave_ < kSaveEveryMs)) {
        LightLock_Unlock(&lock_);
        return;
    }
    saving_ = true;
    dirty_ = false;
    lastSave_ = now;
    // Newest answers first, capped. (The text is made once the lock is free: the page being drawn waits for it.)
    struct Row {
        u64 when;
        std::string key;
        int state;
        std::shared_ptr<const StreamResult> streams;
    };
    std::vector<Row> order;
    order.reserve(results_.size());
    for (const auto& kv : results_)
        if ((kv.second.state == Playable || (kv.second.state == NotPlayable && !kv.second.unsure)) && !expired(kv.second, now))
            order.push_back({kv.second.when, kv.first, kv.second.state == Playable ? 1 : 2, kv.second.streams});
    const std::string signature = signature_;
    LightLock_Unlock(&lock_);
    std::sort(order.begin(), order.end(), [](const Row& a, const Row& b) { return a.when > b.when; });
    if (order.size() > kMaxSaved) order.resize(kMaxSaved);

    std::string out = "{\"signature\":" + Json::quote(signature) + ",\"entries\":[";
    out.reserve(out.size() + order.size() * 72 + 64 * 1024);
    bool first = true;
    size_t lists = 0;
    for (const Row& o : order) {
        char head[64];
        snprintf(head, sizeof head, ",\"s\":%d,\"w\":%llu", o.state, (unsigned long long)o.when);
        out += first ? "\n" : ",\n";
        out += "{\"k\":" + Json::quote(o.key) + head;
        first = false;
        if (o.streams && o.streams->missing == 0 && now - o.when < kStreamsFreshMs && lists < kSavedLists) {
            ++lists;
            out += ",\"streams\":[";
            for (size_t k = 0; k < o.streams->accepted.size() && k < kSavedSources; ++k) {
                const Stream& s = o.streams->accepted[k];
                out += std::string(k ? "," : "") + "{\"a\":" + Json::quote(s.addonName) + ",\"l\":" + Json::quote(s.label) +
                       ",\"u\":" + Json::quote(s.url) + ",\"f\":" + Json::quote(s.format) +
                       ",\"r\":" + std::to_string(s.resolution) + (s.needsHelper ? ",\"h\":1" : "") + (s.check ? ",\"c\":1}" : "}");
            }
            out += "],\"rejected\":[";
            for (int k = 0; k < (int)StreamVerdict::VerdictCount; ++k) out += std::string(k ? "," : "") + std::to_string(o.streams->rejected[k]);
            out += "]";
        }
        out += "}";
    }
    out += "\n]}\n";
    order.clear();
    storage::writeFile(kCacheFile, std::move(out));

    LightLock_Lock(&lock_);
    saving_ = false;
    LightLock_Unlock(&lock_);
}

bool SourceChecker::start(int threads) {
    LightLock_Init(&lock_);
    quit_ = false;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    streamBudget_ = n3ds && !memwatch::shortGiven() ? kStreamsKeptNew : kStreamsKeptOld;
    load();
    for (int i = 0; i < threads; ++i) {
        // Below the UI thread's priority so browsing stays smooth.
        Thread t = threadCreate(threadMain, this, 128 * 1024, 0x38, 0, false);
        if (t) threads_.push_back(t);
    }
    return !threads_.empty();
}

void SourceChecker::stop() {
    quit_ = true;
    for (Thread t : threads_) {
        threadJoin(t, U64_MAX);
        threadFree(t);
    }
    threads_.clear();
    saveIfDue(true);
}

void SourceChecker::setAddons(const AddonsPtr& addons, bool requireKnownAudio, bool helperMode) {
    std::string sig = signatureOf(*addons, requireKnownAudio, helperMode);
    LightLock_Lock(&lock_);
    addons_ = addons;
    requireKnownAudio_ = requireKnownAudio;
    helperMode_ = helperMode;
    ++addonsGen_;
    if (sig != signature_) {
        // Different stream addons or audio rule: old answers don't apply.
        signature_ = sig;
        results_.clear();
        streamBytes_ = 0, streamLists_ = 0;
        dirty_ = true;
    } else {
        // Drop answers interrupted mid-check (and what nobody answered).
        for (auto it = results_.begin(); it != results_.end();)
            it = it->second.state == Checking || it->second.state == Unknown ? drop(it) : std::next(it);
    }
    wanted_.clear();
    ++version_, ++workGen_;
    LightLock_Unlock(&lock_);
}

void SourceChecker::forgetStreams(const std::string& type, const std::string& videoId) {
    LightLock_Lock(&lock_);
    auto it = results_.find(videoKey(type, videoId));
    if (it != results_.end()) setStreams(it->second, nullptr);
    LightLock_Unlock(&lock_);
}

void SourceChecker::setWanted(const std::vector<Job>& jobs) {
    LightLock_Lock(&lock_);
    wanted_ = jobs;
    ++workGen_;
    LightLock_Unlock(&lock_);
}

SourceChecker::State SourceChecker::state(const std::string& key) {
    LightLock_Lock(&lock_);
    auto it = results_.find(key);
    State s = Unknown;
    if (it != results_.end()) {
        if (it->second.state == Unknown) {
            // (kept: how often it was tried)
        } else if (expired(it->second, osGetTime())) {  // re-check it
            drop(it);
        } else {
            s = it->second.state;
        }
    }
    LightLock_Unlock(&lock_);
    return s;
}

bool SourceChecker::cachedStreams(const std::string& type, const std::string& videoId, StreamResult& out) {
    std::shared_ptr<const StreamResult> r;
    LightLock_Lock(&lock_);
    auto it = results_.find(videoKey(type, videoId));
    if (it != results_.end() && it->second.streams &&
        osGetTime() - it->second.when < (it->second.streams->missing == 0 ? kStreamsFreshMs : kPartFreshMs))
        r = it->second.streams;
    LightLock_Unlock(&lock_);
    if (r) out = *r;
    return r != nullptr;
}

void SourceChecker::progress(int& total, int& done, int& playable) {
    LightLock_Lock(&lock_);
    total = (int)wanted_.size();
    done = playable = 0;
    for (const Job& j : wanted_) {
        auto it = results_.find(j.key);
        if (it == results_.end() || it->second.state == Checking || it->second.state == Unknown) continue;
        ++done;
        if (it->second.state == Playable) ++playable;
    }
    LightLock_Unlock(&lock_);
}

void SourceChecker::summary(Summary& out) {
    out = Summary();
    LightLock_Lock(&lock_);
    for (const Job& j : wanted_) {
        auto it = results_.find(j.key);
        if (it == results_.end() || !it->second.counted) continue;
        const Entry& e = it->second;
        ++out.titles;
        out.sources += e.found + e.rejectedTotal;
        out.accepted += e.found;
        for (int k = 0; k < (int)StreamVerdict::VerdictCount; ++k) out.rejected[k] += e.rejected[k];
        if (e.failedAddons) ++out.titlesWithErrors;
    }
    LightLock_Unlock(&lock_);
}

unsigned SourceChecker::version() {
    LightLock_Lock(&lock_);
    unsigned v = version_;
    LightLock_Unlock(&lock_);
    return v;
}

void SourceChecker::threadMain(void* arg) { static_cast<SourceChecker*>(arg)->run(); }

void SourceChecker::run() {
    AddonsPtr addons = std::make_shared<const std::vector<Addon>>();
    unsigned gen = ~0u;
    bool requireKnownAudio = false, helperMode = false;
    unsigned idleGen = 0;  // nothing was left to check as of this workGen_: not gone through again until it changes
    u64 idleUntil = 0;     // (or an answer may have grown old)

    while (!quit_) {
        threads::parkWhileAway();  // (the HOME Menu has the console)
        if (paused_) {
            svcSleepThread(100000000LL);
            continue;
        }
        LightLock_Lock(&lock_);
        if (gen != addonsGen_) {
            addons = addons_;
            gen = addonsGen_;
            requireKnownAudio = requireKnownAudio_;
            helperMode = helperMode_;
        }
        Job job;
        bool found = false;
        u64 now = osGetTime();
        const bool idle = idleUntil > now && idleGen == workGen_;
        for (const Job& j : wanted_) {
            if (idle) break;
            auto it = results_.find(j.key);
            if (it != results_.end() && !expired(it->second, now)) continue;
            job = j;
            found = true;
            results_[j.key].state = Checking;
            break;
        }
        if (!found && !idle) idleGen = workGen_, idleUntil = now + 5000;
        LightLock_Unlock(&lock_);
        if (!found) {
            saveIfDue(false);
            svcSleepThread(50000000LL);
            continue;
        }

        // Series: look at the first regular episode.
        std::string videoId = job.id;
        std::string seriesErr;
        if (job.series) {
            MetaItem item;
            item.id = job.id;
            item.type = job.type;
            std::vector<Episode> eps;
            videoId.clear();
            if (fetchEpisodes(*addons, item, eps, seriesErr)) {
                for (const Episode& e : eps)
                    if (e.season > 0) { videoId = e.id; break; }
                if (videoId.empty()) videoId = eps.front().id;
            }
        }

        StreamResult res;
        bool ok = !videoId.empty();
        // Stopped between addons once it's no longer wanted (checks for the Board went on asking every addon, 10-20
        // s each when one is slow, minutes after the Board was left; YouTube and Shorts timed out meanwhile). A
        // stopped check is no answer: asked again when wanted.
        bool stopped = false;
        auto stop = [this, &job, &stopped] {
            if (quit_ || paused_) return stopped = true;
            LightLock_Lock(&lock_);
            bool still = false;
            for (const Job& j : wanted_) still = still || j.key == job.key;
            LightLock_Unlock(&lock_);
            return stopped = !still;
        };
        if (ok) res = fetchStreams(*addons, job.type, videoId, requireKnownAudio, stop);
        if (stopped) {
            LightLock_Lock(&lock_);
            drop(results_.find(job.key));
            LightLock_Unlock(&lock_);
            continue;
        }

        LightLock_Lock(&lock_);
        if (gen == addonsGen_) {
            // (sources only the PC helper plays count while one is around)
            bool playable = false;
            for (const Stream& st : res.accepted) playable = playable || helperMode || !st.needsHelper;
            playable = playable && ok;
            // Every addon failing (network), or no episode list: not an answer, tried again later. After a few times
            // it is one (an addon that says 404 for every title it doesn't know). Tried again at once and for good
            // before, and a series whose episodes didn't load had "no sources" for a day.
            const bool failed = !ok || (res.accepted.empty() && res.totalRejected == 0 && res.asked > 0 && res.missing >= res.asked);
            Entry& e = results_[job.key];
            e.when = osGetTime();
            if (failed && ++e.tries < kTries) {
                e.state = Unknown;
                ++workGen_;
            } else {
                e.state = playable ? Playable : NotPlayable;
                e.unsure = !playable && (failed || res.missing > 0);
                e.tries = 0;
                e.found = (int)res.accepted.size();
                e.rejectedTotal = res.totalRejected;
                for (int k = 0; k < (int)StreamVerdict::VerdictCount; ++k) e.rejected[k] = res.rejected[k];
                e.failedAddons = (int)res.errors.size();
                e.counted = true;
                if (ok) {
                    const std::string vkey = videoKey(job.type, videoId);
                    Entry& v = results_[vkey];
                    v.state = e.state;
                    v.when = e.when;
                    v.unsure = e.unsure;
                    v.tries = 0;
                    res.accepted.shrink_to_fit();
                    setStreams(v, std::make_shared<const StreamResult>(std::move(res)));
                    letGo(vkey);
                }
            }
            ++version_;
            dirty_ = true;
        }
        LightLock_Unlock(&lock_);
        saveIfDue(false);
        if (!ok && !quit_) svcSleepThread(10000000LL);
    }
}
