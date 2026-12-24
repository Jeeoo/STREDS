// The keyboard's log lines (dbg_log) go to the app's log.
#include <cstdarg>
#include <cstdio>

#include "kb/kbdebug.h"
#include "applog.h"

extern "C" void dbg_log(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    applog::log("%s", buf);
}
