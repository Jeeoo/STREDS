#include "applog.h"

extern const char kBuildDate[];  // (builddate.cpp)
#include "memwatch.h"
#include "brand.h"
#include "threads.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

extern int __system_argc;
extern char** __system_argv;

namespace applog {

static LightLock s_lock;
static bool s_lockInit = false;
static Thread s_thread = nullptr;
static volatile bool s_quit = false, s_running = false;
static volatile bool s_logQuit = false;  // the log and the watchman: they outlive the server (stopLog)

// Log (newest last).
static std::deque<std::string> s_log;
static unsigned s_logCount = 0;
static std::string s_pending;  // lines not on the SD card yet
static volatile unsigned s_pendingSeq = 0, s_writtenSeq = 0;  // lines logged / lines on the card (flushNow)
static Thread s_writerThread = nullptr;
static void logWriter(void*);
static volatile unsigned s_cardBusyMs = 0;
unsigned cardBusyMs() { return s_cardBusyMs; }

static u64 s_startTime = 0;  // (the log's times count from it)

static void lock() {
    if (!s_lockInit) {
        LightLock_Init(&s_lock);
        s_lockInit = true;
    }
    LightLock_Lock(&s_lock);
}
static void unlock() { LightLock_Unlock(&s_lock); }

std::vector<std::string> recentLog(size_t n) {
    lock();
    size_t first = s_log.size() > n ? s_log.size() - n : 0;
    std::vector<std::string> out(s_log.begin() + first, s_log.end());
    unlock();
    return out;
}

void log(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!s_startTime) s_startTime = osGetTime();  // (from the first line: start-up shows how long it took)
    u64 t = osGetTime() - s_startTime;
    char line[560];
    snprintf(line, sizeof line, "%5u %4llu.%01llu %s", s_logCount, t / 1000, (t / 100) % 10, buf);
    lock();
    ++s_logCount;
    s_log.push_back(line);
    while (s_log.size() > 400) s_log.pop_front();
    // The SD card copy is written by its own thread (logWriter): written here, under the lock, one line took 1.5 to
    // 4.7 s on a slow card while a video played, and every thread that logged (the main loop too) waited for it.
    ++s_pendingSeq;
    if (s_pending.size() < 256 * 1024) s_pending += std::string(line) + "\n";
    if (!s_writerThread && !s_logQuit) s_writerThread = threadCreate(logWriter, nullptr, 16 * 1024, 0x2F, -2, false);
    unlock();
}

// On the SD card too, a few times a second and committed (fsync), so a freeze or HOME > Close keeps it. Above the
// app's priority (it sleeps or waits on the card, so it takes almost no time) so a busy main loop can't hold it up.
static void logWriter(void*) {
    remove(APP_DIR "/log_prev.txt");
    rename(APP_DIR "/log.txt", APP_DIR "/log_prev.txt");
    FILE* f = fopen(APP_DIR "/log.txt", "w");
    {
        FS_ArchiveResource r;
        if (R_SUCCEEDED(FSUSER_GetSdmcArchiveResource(&r)))
            log("sd card: %llu MB free of %llu MB (clusters of %lu KB)", (unsigned long long)r.freeClusters * r.clusterSize >> 20,
                (unsigned long long)r.totalClusters * r.clusterSize >> 20, (unsigned long)(r.clusterSize / 1024));
    }
    int slowNotes = 0;
    for (;;) {
        lock();
        bool quit = s_logQuit;
        std::string out;
        out.swap(s_pending);
        unsigned seq = s_pendingSeq;
        unlock();
        if (!out.empty() && f) {
            u64 t0 = osGetTime();
            fwrite(out.data(), 1, out.size(), f);
            fflush(f);
            fsync(fileno(f));
            u64 ms = osGetTime() - t0;
            s_cardBusyMs += (unsigned)ms;
            if (ms > 1000 && slowNotes < 30) {
                ++slowNotes;
                log("log: %llu ms to put %u bytes on the SD card (slow card?)", ms, (unsigned)out.size());
            }
        }
        s_writtenSeq = seq;
        if (quit) break;
        svcSleepThread(50000000LL);
    }
    if (f) fclose(f);
}

void flushNow() {
    lock();
    unsigned target = s_pendingSeq;
    bool writer = s_writerThread != nullptr;
    unlock();
    for (int i = 0; writer && i < 300 && (int)(s_writtenSeq - target) < 0; ++i) svcSleepThread(10000000LL);
}

// ------------------------------------------------------------- watchman --

static volatile const char* s_step = "start";
static volatile u32 s_frames = 0;
static Thread s_watchThread = nullptr;

void step(const char* name) { s_step = name; }
void frameDone() { ++s_frames; }

static void watchman(void*) {
    u32 last = s_frames;
    u64 since = osGetTime();
    int told = 0;
    std::string stuck;
    while (!s_logQuit) {
        svcSleepThread(250000000LL);
        u32 f = s_frames;
        u64 now = osGetTime();
        if (f != last) {
            if (told) log("FREEZE ended: frames again after %.1f s (was stuck in: %s)", (now - since) / 1000.0, stuck.c_str());
            last = f, since = now, told = 0;
            continue;
        }
        double t = (now - since) / 1000.0;
        if (threads::away()) {  // in the HOME Menu: no frames is normal; a heartbeat to 60 s instead
            if (told < 6 && t >= 10.0 * (told + 1)) {
                log("apt: still away after %.0f s (the app's threads run)", t);
                flushNow();
                ++told;
            }
            continue;
        }
        if ((told == 0 && t >= 3) || (told == 1 && t >= 10)) {
            stuck = (const char*)s_step;
            log("FREEZE: no new frame for %.0f s - stuck in: %s (frame %lu)", t, stuck.c_str(), (unsigned long)f);
            ++told;
        }
    }
}

static std::string argv0() { return (__system_argc > 0 && __system_argv && __system_argv[0]) ? __system_argv[0] : ""; }

// ------------------------------------------------------------------ input --

bool oldConsole() {
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    return !n3ds;
}

static int s_touchTurn = 0;
void setTouchTurn(int rot) { s_touchTurn = rot; }

static bool s_fake = false;
static touchPosition s_fakeAt = {0, 0};
static float s_fakeX = 0, s_fakeY = 0;
void fakeTouch(bool on, float x, float y) {
    s_fake = on;
    s_fakeX = x, s_fakeY = y;
    s_fakeAt.px = (u16)std::max(0.0f, std::min(319.0f, x));
    s_fakeAt.py = (u16)std::max(0.0f, std::min(319.0f, y));
}

void touchExact(float& x, float& y) {
    if (s_fake) {
        x = s_fakeX, y = s_fakeY;
        return;
    }
    touchPosition t;
    readTouch(t);
    x = t.px, y = t.py;
}

void readTouch(touchPosition& t) {
    if (s_fake) {
        t = s_fakeAt;
        return;
    }
    hidTouchRead(&t);
    if (s_touchTurn == 1) {  // the console turned left: the screen's right edge is up
        u16 x = t.py, y = (u16)(t.px > 320 ? 0 : 320 - t.px);
        t.px = x, t.py = y;
    } else if (s_touchTurn == 3) {  // turned right: its left edge is up
        u16 x = (u16)(t.py > 240 ? 0 : 240 - t.py), y = t.px;
        t.px = x, t.py = y;
    } else if (s_touchTurn == 2) {  // upside down
        t.px = (u16)(t.px > 320 ? 0 : 320 - t.px);
        t.py = (u16)(t.py > 240 ? 0 : 240 - t.py);
    }
}

void start(bool enabled) {
    if (!s_startTime) s_startTime = osGetTime();
    lock();
    unlock();
    std::string run = argv0();
    log("started from '%s' (%d args), build %s", run.c_str(), __system_argc, kBuildDate);
    (void)enabled;
    if (s_watchThread) return;
    s_quit = false;
    s32 wprio = 0x30;
    svcGetThreadPriority(&wprio, CUR_THREAD_HANDLE);
    // only the freeze watchman (its notes go to the log on the SD card); no server
    s_watchThread = threadCreate(watchman, nullptr, 16 * 1024, wprio > 0x19 ? wprio - 1 : 0x18, -2, false);
    return;
}

void stop() {
    s_quit = true;
    if (s_thread) {
        threadJoin(s_thread, U64_MAX);
        threadFree(s_thread);
        s_thread = nullptr;
    }
    s_running = false;
}

// The last thing at quitting: what is logged up to here reaches the SD card, a stuck step too.
void stopLog() {
    s_logQuit = true;
    if (s_watchThread) {
        threadJoin(s_watchThread, U64_MAX);
        threadFree(s_watchThread);
        s_watchThread = nullptr;
    }
    if (s_writerThread) {  // (writes what's left, then ends)
        threadJoin(s_writerThread, U64_MAX);
        threadFree(s_writerThread);
        s_writerThread = nullptr;
    }
}

bool running() { return s_running; }

}  // namespace applog

extern "C" void __appExit(void);             // libctru's: closes the SD card, the buttons, APT
extern "C" void (*__system_retAddr)(void);  // (set by aptExit: tells the HOME Menu the app is gone)

static volatile bool s_ending = false;
void applog::parkIfEnding() {
    while (s_ending) svcSleepThread(1000000000LL);
}

// As _exit, without taking the memory away first: the other threads still run.
static void __attribute__((noreturn)) endNow() {
    svcSleepThread(300000000LL);  // (the main loop reaches parkIfEnding)
    __appExit();
    if (!envIsHomebrew() && __system_retAddr) __system_retAddr();
    svcExitProcess();
    for (;;) svcSleepThread(1000000000LL);
}

// abort() (FFmpeg's failed assertions, std::terminate, ...): the app vanished back to the launcher with nothing in
// the log (its writer runs a few times a second). Writes the last log lines straight to crash.txt first.
extern "C" void abort(void) {
    s_ending = true;
    static volatile u32 by = 0;  // the thread in here first
    u32 me = 0;
    svcGetThreadId(&me, CUR_THREAD_HANDLE);
    if (by) {
        if (by != me) svcSleepThread(5000000000LL);  // (another thread is writing the file: it ends the app)
        endNow();
    }
    by = me;
    if (FILE* f = fopen(APP_DIR "/crash.txt", "a")) {
        fprintf(f, "abort() called; last log lines:\n");
        if (LightLock_TryLock(&applog::s_lock) == 0) {
            size_t first = applog::s_log.size() > 30 ? applog::s_log.size() - 30 : 0;
            for (size_t i = first; i < applog::s_log.size(); ++i) fprintf(f, "%s\n", applog::s_log[i].c_str());
            LightLock_Unlock(&applog::s_lock);
        } else {
            fprintf(f, "(log busy)\n");
        }
        fflush(f);  // (the lines are safe before the heap is looked at: it may be what's broken)
        fprintf(f, "%s\n", memwatch::line().c_str());
        fclose(f);
    }
    GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    endNow();
}
