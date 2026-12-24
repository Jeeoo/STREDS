// Threads that FFmpeg (and anything else using pthreads) starts: on chosen cores. FFmpeg's frame threading puts one
// H.264 decoding thread on each core it is given; one core managed YouTube's 480p at ~20 pictures a second.
// The New 3DS: of cores 2, 3 (where the system allows it) and 1; core 0 is left to drawing and the picture copies.
// Core 1 is the system's: an app gets the share APT_SetAppCpuTimeLimit allows, up to what its exheader says (MaxCpu
// in cia/app.rsf; a .3dsx has the 89 % of Luma's Homebrew Launcher loader). Which of them decode is measured as each
// video starts (prepareDecoding).
// The linker sends pthread_create / pthread_join / pthread_detach here (-Wl,--wrap=... in the Makefile); a
// pthread_t is then the libctru Thread.
#include "threads.h"

#include <3ds.h>
#include <pthread.h>

#include <algorithm>
#include <cerrno>
#include <new>
#include <string>
#include <vector>

#include "applog.h"

namespace {

struct Start {
    void* (*fn)(void*);
    void* arg;
};

void trampoline(void* a) {
    Start s = *static_cast<Start*>(a);
    delete static_cast<Start*>(a);
    static volatile int logged = 0;
    if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 12) applog::log("threads: a decoding thread runs on core %d", svcGetProcessorID());
    s.fn(s.arg);
}

void nothing(void*) {}

struct Core {
    int id = 0;
    unsigned mhz = 0;  // what a decoding thread gets of it
};
std::vector<Core> s_cores;  // the ones the app may use, filled once at start-up (threads::init)
std::vector<Core> s_use;    // the ones that decode the video that plays (prepareDecoding, before FFmpeg's threads start)
volatile int s_next = 0;
static const int kShare = 30, kPlayShare = 50;  // of core 1, in %: always, and while it decodes
// The Old 3DS has only core 0 besides: at 50 % core 1 added nothing (the pictures go to the threads in turn, two of them
// are as fast as twice the slower one). 80 % is the most the .cia may have (cia/app.rsf); the network keeps the rest.
static const int kOldPlayShare = 80;
bool s_old = false;

// FFmpeg hands the pictures out in turn, so every thread gets through as many as the slowest one: n cores are worth
// n times the slowest of them. (18-30 % of core 1 beside two whole cores made 360p slower than the two alone.) One
// more core has to be worth 5 %: each also takes 826 KB, and core 1 runs the network. twice (the Old 3DS, two
// cores): the faster core may take two of every three pictures. Its core 0 also draws, plays the sound and reads the
// file; what's left of it held the other core back (worked out from simulated pictures: with a third of core 0 left,
// 16 pictures a second with two threads, 21 with three).
std::vector<Core> pickCores(std::vector<Core> c, int most, bool twice = false) {
    if (c.empty()) return c;
    std::stable_sort(c.begin(), c.end(), [](const Core& a, const Core& b) { return a.mhz > b.mhz; });
    size_t best = 1;
    for (size_t n = 2; n <= c.size() && (int)n <= most; ++n)
        if ((u64)c[n - 1].mhz * n * 100 > (u64)c[best - 1].mhz * best * 105) best = n;
    if (twice && c.size() == 2 && most >= 3 &&
        (u64)std::min(c[1].mhz, c[0].mhz / 2) * 3 * 100 > (u64)c[best - 1].mhz * best * 105)
        return {c[0], c[1], c[0]};
    c.resize(best);
    return c;
}

// Core 1's share: what it is after asking (the system refuses more than the app's MaxCpu; that went unseen before).
unsigned askShare(unsigned percent) {
    const Result res = APT_SetAppCpuTimeLimit(percent);
    u32 is = 0;
    if (R_FAILED(APT_GetAppCpuTimeLimit(&is))) is = 0;
    if (R_FAILED(res) || is != percent)
        applog::log("threads: %u %% of core 1 asked for, %u %% given (%08lX)", percent, (unsigned)is, (unsigned long)res);
    return is;
}

struct Gauge {
    int core = 0;
    volatile unsigned mhz = 0;
};
const unsigned kGaugeMs = 40;
void gaugeMain(void* arg) {
    Gauge* g = static_cast<Gauge*>(arg);
    const u64 t0 = svcGetSystemTick(), end = t0 + (u64)kGaugeMs * (SYSCLOCK_ARM11 / 1000);
    unsigned rounds = 0;
    u64 now;
    do {
        u32 r = rounds | 1, n = 500;  // 64 additions that each wait for the last (one a clock), and ~2 for the loop
        __asm__ volatile("1:\n.rept 64\nadd %0, %0, %0\n.endr\nsubs %1, %1, #1\nbne 1b" : "+r"(r), "+r"(n) : : "cc");
        ++rounds;
        now = svcGetSystemTick();
    } while (now < end);
    g->mhz = (unsigned)((u64)rounds * 500 * 66 / ((now - t0) / (SYSCLOCK_ARM11 / 1000000)));
}

// What each core gives a thread like FFmpeg's (the same priority), all measured at once, as they'd decode.
void measure(std::vector<Core>& cores) {
    struct Running {
        Gauge* g;
        Thread t;
    };
    std::vector<Running> run;
    for (Core& c : cores) {
        c.mhz = 0;
        Gauge* g = new (std::nothrow) Gauge;
        if (!g) continue;
        g->core = c.id;
        Thread t = threadCreate(gaugeMain, g, 4096, 0x32, c.id, false);
        if (t) run.push_back({g, t});
        else delete g;
    }
    for (Running& r : run) {
        if (threadJoin(r.t, 400 * 1000000ULL) != 0) {  // (a core that hardly runs it; anything but 0: a timeout)
            threadDetach(r.t);  // (it ends by itself; its Gauge is left to it)
            continue;
        }
        threadFree(r.t);
        for (Core& c : cores)
            if (c.id == r.g->core) c.mhz = r.g->mhz;
        delete r.g;
    }
}

}  // namespace

namespace threads {

void init() {
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    s_old = !n3ds;
    if (!n3ds) {
        // The Old 3DS: core 1 (the system's) too, at the share APT_SetAppCpuTimeLimit gives the app. Its thread
        // first: core 0 also draws and plays the sound.
        s_cores = {Core{0}};
        Thread t = threadCreate(nothing, nullptr, 4096, 0x30, 1, false);
        if (t) {
            threadJoin(t, U64_MAX);
            threadFree(t);
            s_cores = {Core{1}, Core{0}};
        }
        applog::log("threads: Old 3DS, core 1 %s", t ? "available" : "not available");
        return;
    }
    s_cores = {Core{2}, Core{1}};
    Thread t = threadCreate(nothing, nullptr, 4096, 0x30, 3, false);
    if (t) {
        threadJoin(t, U64_MAX);
        threadFree(t);
        s_cores.push_back(Core{3});
    }
    applog::log("threads: New 3DS, core 3 %s", t ? "available" : "not available");
}

int prepareDecoding(int most) {
    if (s_cores.size() < 2 || most < 2) {
        s_use.clear();
        return 1;
    }
    const unsigned share = askShare(s_old ? kOldPlayShare : kPlayShare);
    measure(s_cores);
    std::vector<Core> cores = s_cores;
    if (s_old)
        for (Core& c : cores)
            if (c.id == 0) c.mhz = c.mhz * 4 / 5;  // (not running yet: the sound, ~12 % of it, and reading the file)
    s_use = pickCores(cores, most, s_old);
    if (!s_use[0].mhz) {  // (nothing could be measured)
        s_use = s_cores;
        s_use.resize(std::min((size_t)most, s_cores.size()));
    }
    std::string all, picked;
    bool one = false;
    for (const Core& c : s_cores) all += (all.empty() ? "core " : ", core ") + std::to_string(c.id) + " " + std::to_string(c.mhz) + " MHz";
    for (const Core& c : s_use) picked += (picked.empty() ? "" : " and ") + std::to_string(c.id), one = one || c.id == 1;
    if (!one) askShare(kShare);  // (not used: the system, which runs the network there, keeps it)
    applog::log("threads: %s (core 1's share %u %%): decoding on %s", all.c_str(), share, picked.c_str());
    s_next = 0;
    return (int)s_use.size();
}

void endDecoding() { askShare(kShare); }

static volatile bool s_away = false;
void setAway(bool a) { __atomic_store_n(&s_away, a, __ATOMIC_SEQ_CST); }
bool away() { return __atomic_load_n(&s_away, __ATOMIC_SEQ_CST); }
void parkWhileAway() {
    while (away()) svcSleepThread(100000000LL);
}

}  // namespace threads

extern "C" {

int __wrap_pthread_create(pthread_t* out, const pthread_attr_t*, void* (*fn)(void*), void* arg) {
    Start* s = new (std::nothrow) Start{fn, arg};
    if (!s) return EAGAIN;
    const std::vector<Core>& on = s_use.empty() ? s_cores : s_use;
    int core = on.empty() ? 0 : on[__atomic_fetch_add(&s_next, 1, __ATOMIC_RELAXED) % on.size()].id;
    // a little below the player's own thread (0x31), so the sound keeps being fed
    Thread t = threadCreate(trampoline, s, 256 * 1024, 0x32, core, false);
    if (!t && core != 0) {
        applog::log("threads: couldn't start a thread on core %d", core);
        t = threadCreate(trampoline, s, 256 * 1024, 0x32, 0, false);
    }
    if (!t) {
        delete s;
        return EAGAIN;
    }
    *out = reinterpret_cast<pthread_t>(t);
    return 0;
}

int __wrap_pthread_join(pthread_t t, void** ret) {
    Thread th = reinterpret_cast<Thread>(t);
    threadJoin(th, U64_MAX);
    threadFree(th);
    if (ret) *ret = nullptr;
    return 0;
}

int __wrap_pthread_detach(pthread_t t) {
    threadDetach(reinterpret_cast<Thread>(t));
    return 0;
}

}  // extern "C"
