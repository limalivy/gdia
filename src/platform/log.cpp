#include "gdia.h"

#include <psapi.h>

#include <cstdarg>
#include <cstdio>

namespace gdia {
namespace {

FILE* g_log = nullptr;
CRITICAL_SECTION g_logLock;

}  // namespace

void logInit() {
    InitializeCriticalSection(&g_logLock);
    wchar_t tmp[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring path(tmp, n);
    path += L"gdib.log";
    // 先清空旧日志，再以追加模式打开：即使重复实例或其他句柄并发追加告警，主实例后续写入也不会覆盖。
    if (FILE* trunc = _wfopen(path.c_str(), L"w")) fclose(trunc);
    g_log = _wfopen(path.c_str(), L"a");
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

bool sampleProcessMemory(ProcessMemSample& out) {
    PROCESS_MEMORY_COUNTERS_EX mem{};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                 sizeof(mem))) {
        return false;
    }
    constexpr double kMiB = 1024.0 * 1024.0;
    out.privateMiB = static_cast<double>(mem.PrivateUsage) / kMiB;
    out.workingSetMiB = static_cast<double>(mem.WorkingSetSize) / kMiB;
    out.peakWorkingSetMiB = static_cast<double>(mem.PeakWorkingSetSize) / kMiB;
    return true;
}

void logPerfMem(const char* phase, double elapsedMs, const char* extra) {
    ProcessMemSample mem{};
    const bool ok = sampleProcessMemory(mem);
    if (ok) {
        if (extra && extra[0]) {
            logf("PERF STARTUP [%s] 用时=%.3fms 私有=%.1fMiB 工作集=%.1fMiB 峰值=%.1fMiB %s",
                 phase, elapsedMs, mem.privateMiB, mem.workingSetMiB, mem.peakWorkingSetMiB, extra);
        } else {
            logf("PERF STARTUP [%s] 用时=%.3fms 私有=%.1fMiB 工作集=%.1fMiB 峰值=%.1fMiB",
                 phase, elapsedMs, mem.privateMiB, mem.workingSetMiB, mem.peakWorkingSetMiB);
        }
    } else {
        logf("PERF STARTUP [%s] 用时=%.3fms 内存采样失败%s%s",
             phase, elapsedMs, (extra && extra[0]) ? " " : "", (extra && extra[0]) ? extra : "");
    }
}

}  // namespace gdia
