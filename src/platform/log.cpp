#include "gdia.h"

#include <cstdarg>
#include <cstdio>

namespace gdia {
namespace {

FILE* g_log = nullptr;
CRITICAL_SECTION g_logLock;

}  // namespace

void logInit() {
    InitializeCriticalSection(&g_logLock);
    char tmp[MAX_PATH] = {};
    if (!GetTempPathA(MAX_PATH, tmp)) return;
    char path[MAX_PATH] = {};
    snprintf(path, sizeof(path), "%sgdib.log", tmp);
    g_log = fopen(path, "w");
}

void logf(const char* fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_logLock);
    SYSTEMTIME st;
    GetLocalTime(&st);
    const auto mainTid = static_cast<unsigned long>(InterlockedCompareExchange(&g_updateTid, 0, 0));
    fprintf(g_log, "[%02d:%02d:%02d.%03d] [main_tid=%lu tid=%lu] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, mainTid, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_logLock);
}

}  // namespace gdia
