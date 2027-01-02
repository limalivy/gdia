#include "platform/log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace gdia {
namespace {

std::atomic<FILE*> g_log{nullptr};
std::atomic<unsigned long> g_logMainTid{0};
std::mutex g_logMutex;

}  // namespace

void logSetMainThreadId(unsigned long tid) {
    g_logMainTid.store(tid, std::memory_order_release);
}

void logInit() {
    wchar_t tmp[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring path(tmp, n);
    path += L"gdib.log";
    // 先清空旧日志，再以追加模式打开：即使重复实例或其他句柄并发追加告警，主实例后续写入也不会覆盖。
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (FILE* old = g_log.exchange(nullptr, std::memory_order_acq_rel)) {
        fclose(old);
    }
    if (FILE* trunc = _wfopen(path.c_str(), L"w")) fclose(trunc);
    g_log.store(_wfopen(path.c_str(), L"a"), std::memory_order_release);
}

void logf(const char* fmt, ...) {
    if (!g_log.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_logMutex);
    FILE* f = g_log.load(std::memory_order_relaxed);
    if (!f) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    const unsigned long mainTid = g_logMainTid.load(std::memory_order_acquire);
    fprintf(f, "[%02d:%02d:%02d.%03d] [main_tid=%lu tid=%lu] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, mainTid, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fflush(f);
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
#if GDIB_DEBUG_TRACE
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
#else
    (void)phase;
    (void)elapsedMs;
    (void)extra;
#endif
}

}  // namespace gdia
