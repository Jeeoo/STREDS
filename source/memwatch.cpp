#include "memwatch.h"

#include <3ds.h>
#include <malloc.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

#include <cstdio>
#include <cstdlib>
#include <new>

#include "brand.h"
#include "applog.h"

// Out of memory used to end the app with nothing said (operator new can't throw here: -fno-exceptions, so it ended
// in abort(); a YouTube video's last 30 s). Now: the spare piece is given up first, and if that isn't enough either,
// crash.txt says how much was asked for and what was left.

extern "C" char *fake_heap_start, *fake_heap_end;
extern "C" u32 __ctru_linear_heap_size;

namespace {

void* s_spare = nullptr;  // (atomic)
size_t s_spareSize = 0;
volatile bool s_spareUsed = false;
volatile size_t s_failed = 0;  // the size a failed request asked for (abort's line)
bool s_short = false;          // (shortGiven)
char s_given[200] = "";        // what the app was started with (logged by start())

bool takeSpare() {
    void* p = __atomic_exchange_n(&s_spare, (void*)nullptr, __ATOMIC_SEQ_CST);
    if (!p) return false;
    free(p);
    s_spareUsed = true;
    return true;
}

const size_t kHead = 0;

void* take(size_t n, void* caller) {
    if (n > 0x7FFFFFFF) return nullptr;
    void* p = malloc((n ? n : 1) + kHead);
    while (!p && takeSpare()) p = malloc((n ? n : 1) + kHead);
    (void)caller;
    return p;
}

void give(void* p) {
    if (!p) return;
    free(p);
}

void* must(size_t n, void* caller) {
    void* p = take(n, caller);
    if (!p) {
        s_failed = n ? n : 1;
        abort();  // (its handler writes crash.txt)
    }
    return p;
}

}  // namespace

void* operator new(size_t n) { return must(n, __builtin_return_address(0)); }
void* operator new[](size_t n) { return must(n, __builtin_return_address(0)); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return take(n, __builtin_return_address(0)); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return take(n, __builtin_return_address(0)); }
void operator delete(void* p) noexcept { give(p); }
void operator delete[](void* p) noexcept { give(p); }
void operator delete(void* p, size_t) noexcept { give(p); }
void operator delete[](void* p, size_t) noexcept { give(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { give(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { give(p); }

namespace memwatch {

bool giveSpare() { return takeSpare(); }
bool shortGiven() { return s_short; }
bool tight() {
    static const bool old = applog::oldConsole();
    return old || s_short;
}

// Luma lowers the memory limit of apps for a 64 MB app on a New 3DS, and raises it again only when that app has gone;
// an app with its own New 3DS mode (this one) starts with whatever the limit is then. libctru sizes the heap by it
// before main, so the only way to the rest is to be started again, when the limit is back.
void checkGiven() {
    static const char* kMark = APP_DIR "/memory_retry.txt";  // when it was started again: never twice in a row
    const unsigned heapKB = (unsigned)(fake_heap_end - fake_heap_start) / 1024;
    s64 limit = 0;
    Handle h = 0;
    if (R_SUCCEEDED(svcGetResourceLimit(&h, CUR_PROCESS_HANDLE))) {
        ResourceLimitType type = RESLIMIT_COMMIT;
        svcGetResourceLimitLimitValues(&limit, h, &type, 1);
        svcCloseHandle(h);
    }
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    s_short = n3ds && heapKB < 48 * 1024;
    unsigned long long at = 0;
    unsigned had = 0;
    if (FILE* f = fopen(kMark, "r")) {
        if (fscanf(f, "%llu %u", &at, &had) != 2) at = 0;
        fclose(f);
        remove(kMark);
    }
    const u64 now = osGetTime();
    const bool again = at && now >= at && now - at < 120000;
    char before[64] = "";
    if (again) snprintf(before, sizeof before, "; started again for it (the heap was %u KB)", had);
    snprintf(s_given, sizeof s_given, "memory given: limit %lu MB (type %lu), heap %u KB, linear %lu KB%s%s",
             (unsigned long)(limit >> 20), (unsigned long)OS_KernelConfig->app_memtype, heapKB,
             (unsigned long)(__ctru_linear_heap_size / 1024), s_short ? " (SHORT)" : "", before);
    // (nothing is logged yet: the log's thread would move the last run's log away, twice)
    if (!s_short || heapKB >= 48 * 1024) return;
    if (again || envIsHomebrew()) return;
    mkdir("sdmc:/3ds", 0777);
    mkdir(APP_DIR, 0777);
    FILE* f = fopen(kMark, "w");
    if (!f) return;  // (no note of it, no second start: it could go on for ever)
    const bool wrote = fprintf(f, "%llu %u\n", (unsigned long long)now, heapKB) > 0;
    if (fclose(f) != 0 || !wrote) return;
    aptSetChainloaderToSelf();
    _exit(0);
}

bool grow(std::string& s, size_t more) {
    const size_t need = s.size() + more;
    if (need <= s.capacity()) return true;
    size_t want = std::max(need, s.capacity() < 256 * 1024 ? s.capacity() * 2 : s.capacity() + s.capacity() / 2);
    for (;; want = need) {
        void* p = malloc(want + 64);
        free(p);
        if (p) break;
        if (want == need) return false;
    }
    std::string bigger;
    bigger.reserve(want);
    bigger.append(s);
    s.swap(bigger);
    return true;
}

void start() {
    if (s_given[0]) applog::log("%s", s_given);
    s_spareSize = applog::oldConsole() ? 512 * 1024 : (s_short ? 1 : 3) * 1024 * 1024;
    if (!s_spare) __atomic_store_n(&s_spare, malloc(s_spareSize), __ATOMIC_SEQ_CST);
}

void figures(unsigned& usedKB, unsigned& leftKB) {
    struct mallinfo mi = mallinfo();
    char* top = (char*)sbrk(0);
    unsigned fresh = top && fake_heap_end > top ? (unsigned)(fake_heap_end - top) : 0;
    usedKB = (unsigned)mi.uordblks / 1024;
    leftKB = ((unsigned)mi.fordblks + fresh) / 1024;
}

std::string line() {
    unsigned used, left;
    figures(used, left);
    char t[160];
    size_t failed = s_failed;
    snprintf(t, sizeof t, "memory: heap %u KB used, %u KB left%s", used, left, s_spareUsed ? ", the spare piece is used" : "");
    std::string out = t;
    if (failed) {
        snprintf(t, sizeof t, "; OUT OF MEMORY: %u bytes asked for", (unsigned)failed);
        out += t;
    }
    return out;
}

bool tick() {
    static u64 next = 0;
    static unsigned toldUsed = 0, toldLeft = 0;
    const u64 now = osGetTime();
    if (now < next) return false;
    next = now + 3000;
    unsigned used, left;
    figures(used, left);
    if (s_spareUsed && left > 4 * s_spareSize / 1024) {
        void* p = malloc(s_spareSize);
        if (p) {
            s_spareUsed = false;
            __atomic_store_n(&s_spare, p, __ATOMIC_SEQ_CST);
            applog::log("memory: the spare piece was used, and is set aside again");
        }
    }
    const unsigned step = tight() ? 2048 : 6144;
    const unsigned low = tight() ? 3072 : 16384;
    const bool changed = used > toldUsed + step || used + step < toldUsed;
    const bool isLow = left < low && (toldLeft >= low || left + 2048 < toldLeft);
    if (!changed && !isLow) return false;
    toldUsed = used, toldLeft = left;
    applog::log("%s%s", line().c_str(), left < low ? " (LOW)" : "");
    return true;
}

}  // namespace memwatch
