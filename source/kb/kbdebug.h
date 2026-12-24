#pragma once
/* STREDS: the keyboard's log lines go to the app's log (source/kbglue.cpp). */
#ifdef __cplusplus
extern "C" {
#endif
void dbg_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#ifdef __cplusplus
}
#endif
