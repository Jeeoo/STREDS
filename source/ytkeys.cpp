#include "ytkeys.h"

#include <3ds.h>
#include <cstdio>

#include "brand.h"
#include "http.h"
#include "json.h"
#include "applog.h"

namespace ytkeys {

namespace {

const char* kFile = APP_DIR "/youtube_keys.json";
const char* kServer = "https://streds.jeeoo.workers.dev/v1/youtube";  // (worker/: the keys are its secrets)

struct Lock {
    LightLock l;
    Lock() { LightLock_Init(&l); }
} s_lock;
bool s_loaded = false;
std::string s_key, s_id, s_secret, s_err;
volatile int s_state = 0;

bool take(const std::string& text) {  // (locked)
    Json j;
    if (!Json::parse(text, j) || j["key"].str().empty()) return false;
    s_key = j["key"].str();
    s_id = j["clientId"].str();
    s_secret = j["clientSecret"].str();
    return true;
}

void loadLocked() {
    if (s_loaded) return;
    s_loaded = true;
    if (FILE* f = fopen(kFile, "rb")) {
        std::string t;
        char buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0 && t.size() < 8192) t.append(buf, n);
        fclose(f);
        if (!take(t)) applog::log("youtube keys: %s unreadable", kFile);
    }
}

std::string get(std::string* which) {
    LightLock_Lock(&s_lock.l);
    loadLocked();
    std::string v = *which;
    LightLock_Unlock(&s_lock.l);
    return v;
}

void downloadMain(void*) {
    http::Response r = http::get(kServer);
    LightLock_Lock(&s_lock.l);
    bool ok = r.ok && take(r.body);
    if (ok) {
        if (FILE* f = fopen(kFile, "wb")) {
            fwrite(r.body.data(), 1, r.body.size(), f);
            fclose(f);
        }
        s_err.clear();
    } else {
        s_err = !r.ok ? (r.error.empty() ? "the server didn't answer" : r.error) : "the server's answer wasn't usable";
    }
    LightLock_Unlock(&s_lock.l);
    applog::log("youtube keys: download %s%s", ok ? "done" : "failed: ", ok ? "" : s_err.c_str());
    s_state = ok ? 2 : 3;
}

}  // namespace

bool ready() { return !get(&s_key).empty(); }
std::string key() { return get(&s_key); }
std::string clientId() { return get(&s_id); }
std::string clientSecret() { return get(&s_secret); }

void downloadStart() {
    if (s_state == 1) return;
    s_state = 1;
    if (!threadCreate(downloadMain, nullptr, 64 * 1024, 0x31, 0, true)) {
        LightLock_Lock(&s_lock.l);
        s_err = "couldn't start the download";
        LightLock_Unlock(&s_lock.l);
        s_state = 3;
    }
}

int downloadState() { return s_state; }

std::string error() { return get(&s_err); }

}  // namespace ytkeys
